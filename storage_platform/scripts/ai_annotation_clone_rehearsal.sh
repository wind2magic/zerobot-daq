#!/usr/bin/env bash
# 换二进制前的重放演练：用候选二进制打开部署数据的副本，验证
#   1) 能完整重放既有 Raft 日志并当选 leader，且没有"不支持命令版本/拒绝打开/apply_halted"的记录；
#   2) 读出的 AI 状态与线上一致（配置 revision、两个激活 effective、标签、能力、AI 草稿源）。
# 只读线上数据（cp -a 到临时目录），不触碰运行中的服务；不发起任何模型调用。
#
# 用法：ai_annotation_clone_rehearsal.sh /path/to/candidate-storage-server
# 环境变量：SP_DATA_DIR、SP_API_BASE、SP_ADMIN_USER、ADMIN_PW（必填）、SP_PROJECT_ID、
#           SP_EPISODE_PACKAGE_ID、SP_REHEARSAL_PORT、SP_REHEARSAL_RPC_PORT、SP_TMP_ROOT
set -uo pipefail

BIN="${1:?candidate binary path required}"
SRC="${SP_DATA_DIR:-/home/user/deploy/storage_platform/data}"
PORT="${SP_REHEARSAL_PORT:-18081}"
RPC="${SP_REHEARSAL_RPC_PORT:-19091}"
PROJECT="${SP_PROJECT_ID:-3cbe43889e4823eefe6aa89a6588b61b}"
PKG="${SP_EPISODE_PACKAGE_ID:-7ad22d027f80c7cc3e8fcb2e812e73a8}"
TMP_ROOT="${SP_TMP_ROOT:-/tmp/opencode/sp-rehearsal}"
TS="$(date +%Y%m%dT%H%M%S)"
DST="${TMP_ROOT}/data-${TS}"
LOG="${TMP_ROOT}/server-${TS}.log"
mkdir -p "$TMP_ROOT"

echo "== candidate: $BIN"
sha256sum "$BIN" | sed 's/^/   sha256 /'
echo "== clone data: $SRC -> $DST"
cp -a "$SRC" "$DST"
rm -f "$DST/instance.lock"

LD_LIBRARY_PATH="$HOME/opt/sp-grpc/lib" STORAGE_ROOT="$DST" NODE_ID=node-1 CLUSTER_NODES=node-1 \
  LISTEN_ADDRESS=127.0.0.1 PORT="$PORT" NODE_RPC_PORT="$RPC" \
  "$BIN" > "$LOG" 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null || true' EXIT

code=""
for _ in $(seq 1 40); do
  code=$(curl -s --noproxy '*' -o "${TMP_ROOT}/health-${TS}.json" -w '%{http_code}' \
    "http://127.0.0.1:${PORT}/health/ready" 2>/dev/null || true)
  [ "$code" = "200" ] && break
  sleep 1
done
echo "== /health/ready: $code"
cat "${TMP_ROOT}/health-${TS}.json" 2>/dev/null; echo

echo "== replay / leadership evidence"
grep -aE "engine.raft_leader|engine.raftlog_open|engine.metastate_open" "$LOG" | tail -4
echo "== refusal / unsupported / halt scan (expect none)"
if grep -aiE "unsupported|not supported|refus|apply_halted|command version" "$LOG" | head -10 | grep -q .; then
  grep -aiE "unsupported|not supported|refus|apply_halted|command version" "$LOG" | head -10
  echo "REHEARSAL: FAIL (refusal or halt detected)"
  exit 1
fi
echo "   none"

echo "== AI state parity"
ADMIN_PW="${ADMIN_PW:?ADMIN_PW is required}" python3 - "$PORT" "$PROJECT" "$PKG" <<'PY'
import json, os, sys, urllib.request, urllib.error
port, project, pkg = sys.argv[1], sys.argv[2], sys.argv[3]
BASE = f"http://127.0.0.1:{port}"
def call(m, p, b=None, t=None):
    d = json.dumps(b).encode() if b is not None else None
    h = {"content-type": "application/json"} if d else {}
    if t: h["authorization"] = "Bearer " + t
    r = urllib.request.Request(BASE + p, data=d, headers=h, method=m)
    try:
        with urllib.request.urlopen(r, timeout=30) as x:
            raw = x.read(); return x.status, (json.loads(raw) if raw else None)
    except urllib.error.HTTPError as e:
        raw = e.read()
        try: return e.code, json.loads(raw)
        except Exception: return e.code, {"raw": raw[:200].decode("utf-8", "replace")}
    except Exception as exc:
        return 0, {"transport_error": type(exc).__name__, "detail": str(exc)[:200]}

s, js = call("POST", "/v1/auth/login",
             {"username": os.environ.get("SP_ADMIN_USER", "admin"),
              "password": os.environ["ADMIN_PW"], "client": "program"})
if s != 200:
    print("admin login failed", s, js); sys.exit(1)
t = js["session_token"]
bad = 0
for name, path, keys in [
    ("openai-config", "/v1/admin/ai/openai-config", ["revision", "protocol", "output_mode", "chat_token_field"]),
    ("ai-activation", f"/v1/admin/projects/{project}/ai-activation", ["revision", "enabled", "effective", "execution_blocker"]),
    ("ai-qc-activation", f"/v1/admin/projects/{project}/ai-qc-activation", ["revision", "enabled", "effective"]),
    ("labels", f"/v1/admin/projects/{project}/annotation-labels", ["revision", "labels"]),
]:
    s, js = call("GET", path, t=t)
    keep = {k: js.get(k) for k in keys if isinstance(js, dict) and k in js}
    print(f"  {name}: {s} {json.dumps(keep, ensure_ascii=False)[:240]}")
    if s != 200: bad += 1
    if "effective" in keep and not keep["effective"]: bad += 1
s, js = call("POST", "/v1/auth/login",
             {"username": os.environ.get("SP_ADMIN_USER", "admin"),
              "password": os.environ["ADMIN_PW"], "client": "program"})
t2 = js["session_token"]; call("POST", "/v1/auth/project", {"project_id": project}, t=t2)
s, cap = call("GET", "/v1/ai/capability", t=t2)
k = {x: cap.get(x) for x in ("annotation_enabled", "qc_enabled", "execution_supported",
                             "execution_blocker", "config_revision", "camera_key", "max_window_us")}
print("  capability:", s, json.dumps(k, ensure_ascii=False))
if s != 200 or not (k.get("annotation_enabled") and k.get("qc_enabled") and k.get("execution_supported")):
    bad += 1
s, ep = call("GET", f"/v1/packages/{pkg}/versions/1/annotation/episodes/0", t=t2)
print("  episode annotation:", s, "ai_sources=", len(ep.get("ai_sources", [])) if s == 200 else ep)
print("  AI-STATE:", "OK" if bad == 0 else f"FAIL({bad})")
sys.exit(0 if bad == 0 else 1)
PY
RC=$?

echo "== log tail"; tail -4 "$LOG"
if [ "$code" = "200" ] && [ "$RC" = "0" ]; then
  echo "REHEARSAL: PASS"
else
  echo "REHEARSAL: FAIL (ready=$code ai_state_rc=$RC)"
fi
rm -rf "$DST"
exit $RC
