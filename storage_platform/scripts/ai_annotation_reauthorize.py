"""本机部署切换辅助：用更大的授权代际重新签发项目 AI 标注授权。

用途：把标注窗口放宽到整段视频（上限 60 秒）、单次输出预算提到 4096 之后，
用严格更大的 authorization_generation 重新签发，并写出新的操作员批准声明文件。
必须在**新后端与固定 Worker 运行时都已部署**之后运行，否则 60 秒窗口会被旧校验拒绝。

默认值是当前本机部署的标识；移植到其它部署必须用环境变量覆盖：
  SP_API_BASE、SP_ADMIN_USER、ADMIN_PW（必填）、SP_PROJECT_ID、SP_RUN_DIR、
  SP_ANNOTATION_LABEL_ID、SP_AI_WORKER_REGISTRATION_ID、SP_CAMERA、
  SP_NEW_WINDOW_US（默认 60000000）、SP_NEW_MAX_OUTPUT_TOKENS（默认 4096）。

SP_REAUTH_DRY_RUN=1 时只做全部读取与校验、打印将要写入的范围，不写批准声明文件、
不发送 PUT，用于切换前的只读预检。

只做管理面写操作，不发起任何模型调用。
"""
import hashlib
import json
import os
import sys
import time
import urllib.error
import urllib.request
import uuid

BASE = os.environ.get("SP_API_BASE", "http://127.0.0.1:8080")
PROJECT = os.environ.get("SP_PROJECT_ID", "3cbe43889e4823eefe6aa89a6588b61b")
RUN_DIR = os.environ.get("SP_RUN_DIR", "/home/user/deploy/storage_platform/run")
LABEL_ID = os.environ.get("SP_ANNOTATION_LABEL_ID", "dc65ab9c8b1fd32c00a2c706908c3bd5")
WORKER_REG = os.environ.get("SP_AI_WORKER_REGISTRATION_ID",
                            "d6893700c10686ef0b218ab4fbdcd07d")
NEW_WINDOW_US = int(os.environ.get("SP_NEW_WINDOW_US", "60000000"))
NEW_MAX_OUTPUT_TOKENS = int(os.environ.get("SP_NEW_MAX_OUTPUT_TOKENS", "4096"))
CAMERA = os.environ.get("SP_CAMERA", "base_0_rgb")
NO_LABELS = os.environ.get("SP_ANNOTATION_NO_LABELS", "") == "1"
LABEL_KINDS = [k.strip() for k in
               os.environ.get("SP_ANNOTATION_LABEL_KINDS", "point").split(",")
               if k.strip()]
if NO_LABELS:
    # Pass 3：标注不再需要预设标签，模型只输出自由文本 note。
    LABEL_KINDS = []
elif not LABEL_KINDS or any(k not in ("point", "interval") for k in LABEL_KINDS):
    print("STOP: SP_ANNOTATION_LABEL_KINDS 只能包含 point / interval",
          LABEL_KINDS)
    sys.exit(1)
DRY_RUN = os.environ.get("SP_REAUTH_DRY_RUN", "") == "1"
QC_KEYS = ("revision", "authorization_generation", "enabled", "effective",
           "camera", "window", "policy_digest")


def call(method, path, body=None, token=None, idem=None):
    data = json.dumps(body).encode("utf-8") if body is not None else None
    headers = {"content-type": "application/json"} if data else {}
    if token:
        headers["authorization"] = "Bearer " + token
    if idem:
        headers["idempotency-key"] = idem
    req = urllib.request.Request(BASE + path, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=30) as resp:
            raw = resp.read()
            return resp.status, (json.loads(raw) if raw else None)
    except urllib.error.HTTPError as exc:
        raw = exc.read()
        try:
            return exc.code, json.loads(raw)
        except Exception:
            return exc.code, {"raw": raw[:300].decode("utf-8", "replace")}
    except Exception as exc:  # 连接失败/超时：必须变成明确失败，不能当成功继续。
        return 0, {"transport_error": type(exc).__name__, "detail": str(exc)[:200]}


def die(msg, status=None, js=None):
    print("STOP:", msg, status, json.dumps(js, ensure_ascii=False)[:400] if js else "")
    sys.exit(1)


def qc_snapshot(token):
    status, js = call("GET", f"/v1/admin/projects/{PROJECT}/ai-qc-activation", token=token)
    if status != 200:
        die("read qc activation", status, js)
    return {k: js.get(k) for k in QC_KEYS}


status, js = call("POST", "/v1/auth/login",
                  {"username": os.environ.get("SP_ADMIN_USER", "admin"),
                   "password": os.environ["ADMIN_PW"], "client": "program"})
if status != 200:
    die("admin login", status, js)
token = js["session_token"]
admin_user_id = js["user"]["id"]
if js.get("current_project_id") is not None:
    die("admin session must be projectless")

status, cfg = call("GET", "/v1/admin/ai/openai-config", token=token)
if status != 200:
    die("get config", status, cfg)
if cfg["protocol"] != "chat_completions":
    die("model config is not chat_completions", None, cfg)
CONFIG_REV, CONFIG_SHA = cfg["revision"], cfg["activation_sha256"]

status, reg = call("GET", f"/v1/admin/ai-workers/{WORKER_REG}", token=token)
if status != 200 or not reg.get("enabled"):
    die("worker registration", status, reg)
REG_REV = reg["revision"]
CRED_GEN = str(REG_REV)

status, cur = call("GET", f"/v1/admin/projects/{PROJECT}/ai-activation", token=token)
if status != 200:
    die("get annotation activation", status, cur)
CUR_REV = cur.get("revision", 0)
CUR_GEN = str(cur.get("authorization_generation", "0"))
NEW_GEN = str(int(CUR_GEN) + 1)
print(f"current: revision={CUR_REV} generation={CUR_GEN} → new generation={NEW_GEN}")

# 写入前必须先固定 QC 状态，写入后逐字段比对；只打印"未变"不算验证。
qc_before = qc_snapshot(token)
print("qc before:", json.dumps(qc_before, ensure_ascii=False))

now_ms = int(time.time() * 1000)
attested_at = now_ms - 1000
expires_at = now_ms + 7 * 24 * 3600 * 1000

declaration = {
    "schema": "sp_ai_operator_declaration_v1",
    "purpose": "annotation",
    "project_id": PROJECT,
    "operator_user_id": admin_user_id,
    "operator_username": os.environ.get("SP_ADMIN_USER", "admin"),
    "attested_at_ms": attested_at,
    "expires_at_ms": expires_at,
    "authorization_generation": NEW_GEN,
    "reason": "标注窗口由 5 秒放宽到整段视频（上限 60 秒），单次输出预算由 256 提到 4096；"
              "外发范围扩大，需新的授权代际。",
    "model_config": {
        "revision": CONFIG_REV, "sha256": CONFIG_SHA,
        "base_url": cfg["base_url"], "protocol": cfg["protocol"],
        "model": cfg["model"], "expected_response_model": cfg["expected_response_model"],
        "output_mode": cfg["output_mode"], "chat_token_field": cfg["chat_token_field"],
    },
    "worker": {"registration_id": WORKER_REG, "registration_revision": REG_REV,
               "credential_generation": CRED_GEN},
    "camera": CAMERA,
    "labels": [{"label_id": LABEL_ID, "kind": k} for k in LABEL_KINDS],
    "window": {"window_us": NEW_WINDOW_US, "input_mode": "image",
               "max_calls_per_attempt": 1, "max_output_tokens": NEW_MAX_OUTPUT_TOKENS},
    "statement": "启用后本项目选定相机的采样帧与必要文本会发送到 R4 第三方网关，画面会离开本部署；"
                 "不发送原始视频。单次任务最多一次模型调用；窗口覆盖整段视频（至多 60 秒）。",
}
body = json.dumps(declaration, ensure_ascii=False, indent=2, sort_keys=True) + "\n"
artifact_sha = hashlib.sha256(body.encode("utf-8")).hexdigest()

config_block = {
    "revision": CONFIG_REV, "sha256": CONFIG_SHA, "base_url": cfg["base_url"],
    "protocol": cfg["protocol"], "model": cfg["model"],
    "expected_response_model": cfg["expected_response_model"],
    "output_mode": cfg["output_mode"], "chat_token_field": cfg["chat_token_field"],
}
put_body = {
    "expected_revision": CUR_REV,
    "authorization_generation": NEW_GEN,
    "profile": {"id": "annotation", "kind": "annotation"},
    "config": config_block,
    "worker": {"registration_id": WORKER_REG, "registration_revision": REG_REV,
               "credential_generation": CRED_GEN},
    "camera": CAMERA,
    "labels": [{"label_id": LABEL_ID, "kind": k} for k in LABEL_KINDS],
    "window": {"window_us": NEW_WINDOW_US, "input_mode": "image",
               "max_calls_per_attempt": 1, "max_output_tokens": NEW_MAX_OUTPUT_TOKENS},
    "evidence": {
        "source": "local_admin_provisioned", "kind": "operator_declaration",
        "artifact_sha256": artifact_sha, "attested_by": admin_user_id,
        "attested_at_ms": attested_at, "expires_at_ms": expires_at,
        "base_url": cfg["base_url"], "model": cfg["model"],
        "config_sha256": CONFIG_SHA, "credential_generation": CRED_GEN,
    },
}

if DRY_RUN:
    print("DRY RUN: no declaration file written, no PUT sent")
    print("would write: generation", NEW_GEN, "window_us", NEW_WINDOW_US,
          "max_output_tokens", NEW_MAX_OUTPUT_TOKENS, "label_kinds", LABEL_KINDS,
          "artifact_sha256", artifact_sha)
    print("DRY RUN: PASS (reads and QC snapshot ok)")
    sys.exit(0)

artifact_path = os.path.join(RUN_DIR, f"ai-approval-annotation-{artifact_sha[:16]}.json")
tmp = artifact_path + ".tmp"
fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as fh:
    fh.write(body)
    fh.flush()
    os.fsync(fh.fileno())
os.replace(tmp, artifact_path)
os.chmod(artifact_path, 0o600)
print("artifact:", artifact_path, artifact_sha)

status, js = call("PUT", f"/v1/admin/projects/{PROJECT}/ai-activation", put_body,
                  token=token, idem="ann-reauth-" + uuid.uuid4().hex)
print("PUT ai-activation:", status, json.dumps(js, ensure_ascii=False)[:300])
if status not in (200, 201):
    die("put annotation activation", status, js)

status, after = call("GET", f"/v1/admin/projects/{PROJECT}/ai-activation", token=token)
if status != 200:
    die("re-get annotation activation", status, after)
print("after: revision", after.get("revision"), "generation",
      after.get("authorization_generation"), "enabled", after.get("enabled"),
      "effective", after.get("effective"), "blocker",
      json.dumps(after.get("execution_blocker"), ensure_ascii=False))
print("window:", json.dumps(after.get("window"), ensure_ascii=False))
if not after.get("effective") or after.get("window", {}).get("window_us") != NEW_WINDOW_US:
    die("activation not effective or window mismatch")

qc_after = qc_snapshot(token)
print("qc after: ", json.dumps(qc_after, ensure_ascii=False))
if qc_after != qc_before:
    die("QC activation changed during annotation re-authorization", None,
        {"before": qc_before, "after": qc_after})
print("qc unchanged: verified")

status, js = call("POST", "/v1/auth/login",
                  {"username": os.environ.get("SP_ADMIN_USER", "admin"),
                   "password": os.environ["ADMIN_PW"], "client": "program"})
if status != 200:
    die("second login for capability", status, js)
t2 = js["session_token"]
status, js = call("POST", "/v1/auth/project", {"project_id": PROJECT}, token=t2)
if status != 200:
    die("select project for capability", status, js)
status, cap = call("GET", "/v1/ai/capability", token=t2)
print("capability:", status, json.dumps({k: cap.get(k) for k in
      ("annotation_enabled", "max_window_us", "camera_key", "execution_supported",
       "execution_blocker", "activation_generation")}, ensure_ascii=False))
if status != 200 or cap.get("max_window_us") != NEW_WINDOW_US:
    die("capability does not project the new window")
print("REAUTH: PASS")
