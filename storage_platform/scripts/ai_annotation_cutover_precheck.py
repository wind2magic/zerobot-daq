"""本机部署切换辅助：停机前的 AI 任务排空检查（只读，不发起任何模型调用）。

用途：在升级服务端 / Web / 固定 Worker 运行时之前，确认没有在途（未终态）的 AI 任务，
避免打断已经发出的模型调用；并列出 spool 里尚未领取的票据供操作者知情。

默认值是当前本机部署的标识；移植到其它部署必须用环境变量覆盖：
  SP_API_BASE（默认 http://127.0.0.1:8080）、SP_ADMIN_USER（默认 admin）、
  ADMIN_PW（必填）、SP_PROJECT_ID、SP_EPISODE_PACKAGE_ID、SP_SPOOL_DIR。

退出码：0 表示可以继续；1 表示存在在途任务、任务状态无法确定或读取失败。
"""
import json
import os
import pathlib
import sys
import urllib.error
import urllib.request

BASE = os.environ.get("SP_API_BASE", "http://127.0.0.1:8080")
PROJECT = os.environ.get("SP_PROJECT_ID", "3cbe43889e4823eefe6aa89a6588b61b")
PKG = os.environ.get("SP_EPISODE_PACKAGE_ID", "7ad22d027f80c7cc3e8fcb2e812e73a8")
TERMINAL = {"SUCCEEDED", "FAILED", "CANCELED", "EXPIRED", "COMPLETED", "REPORTED"}


def call(method, path, body=None, token=None):
    data = json.dumps(body).encode("utf-8") if body is not None else None
    headers = {"content-type": "application/json"} if data else {}
    if token:
        headers["authorization"] = "Bearer " + token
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
    print("DRAIN: FAIL", msg, status,
          json.dumps(js, ensure_ascii=False)[:300] if js else "")
    sys.exit(1)


status, js = call("POST", "/v1/auth/login",
                  {"username": os.environ.get("SP_ADMIN_USER", "admin"),
                   "password": os.environ["ADMIN_PW"], "client": "program"})
if status != 200:
    die("admin login", status, js)
token = js["session_token"]

# 选项目必须成功：否则后续读取的任务状态没有项目上下文，结论不可信。
status, js = call("POST", "/v1/auth/project", {"project_id": PROJECT}, token=token)
if status != 200 or js.get("current_project_id") != PROJECT:
    die("select project", status, js)

status, ep = call("GET", f"/v1/packages/{PKG}/versions/1/annotation/episodes/0", token=token)
if status != 200:
    die("read episode annotation", status, ep)
task_ids = sorted({src.get("task_id") for src in ep.get("ai_sources", []) if src.get("task_id")})
print("known task ids:", task_ids)

inflight = []
for tid in task_ids:
    status, js = call("GET", f"/v1/ai-tasks/{tid}", token=token)
    if status != 200:
        # 任务状态读不出来就不能声称"没有在途任务"。
        die(f"task state unknown for {tid}", status, js)
    state = js.get("state")
    print(f"  {tid}: state={state} window_state={js.get('window_state')} "
          f"start={js.get('start_us')} end={js.get('end_us')}")
    if state not in TERMINAL:
        inflight.append((tid, state))

spool = pathlib.Path(os.environ.get(
    "SP_SPOOL_DIR", "/home/user/deploy/storage_platform/run/ai-dispatch"))
pending = sorted(p.name for p in spool.glob("*.json")) if spool.is_dir() else []
print("unclaimed spool tickets:", pending or "none")

if inflight:
    print("DRAIN: FAIL in-flight tasks:", inflight)
    sys.exit(1)
if pending:
    # 未领取票据不会在停机后自动补跑；不阻断切换，但必须让操作者看见。
    print("DRAIN: PASS (no in-flight AI task; unclaimed tickets will NOT be re-run)")
    sys.exit(0)
print("DRAIN: PASS (no in-flight AI task)")
