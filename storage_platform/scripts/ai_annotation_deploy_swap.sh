#!/usr/bin/env bash
# 协同切换：把候选 storage-server、新 Web 产物与固定下来的 Worker 运行时装到部署目录。
#
# 顺序：预检 → 围栏派发并停机（确认全部真的停了）→ 快照 → 安装 → 先启后端+Web（派发仍围栏）
#       → 精确核对状态 → 克隆金丝雀 → 解围栏、重启 Web、启 Worker → 全量复验。
# 任一步失败即中止；回滚必须同时恢复 二进制 / Web 产物 / Worker 运行时 / 单元 / 数据快照。
#
# 用法：ai_annotation_deploy_swap.sh /path/to/candidate-storage-server /path/to/built-web-dir
# 环境变量：DEPLOY_TS、SP_DEP_DIR、SP_REPO_DIR、SP_PROJECT_ID、SP_EPISODE_PACKAGE_ID、
#           SP_ANNOTATION_LABEL_ID、SP_EXPECT_CONFIG_REVISION、SP_EXPECT_ANNOTATION_REVISION、
#           SP_EXPECT_QC_REVISION、SP_EXPECT_MAX_WINDOW_US、SP_ADMIN_USER、ADMIN_PW（必填）
# 本脚本不发起任何模型调用；不修改仓库；重开写入之后的快照回滚会丢失已接受的写入。
set -uo pipefail

BIN_SRC="${1:?candidate binary required}"
WEB_SRC="${2:?built web dir required}"
DEP="${SP_DEP_DIR:-/home/user/deploy/storage_platform}"
REPO="${SP_REPO_DIR:-/home/user/github/daq/storage_platform}"
TS="${DEPLOY_TS:-$(date +%Y%m%dT%H%M%S)}"
PROJECT="${SP_PROJECT_ID:-3cbe43889e4823eefe6aa89a6588b61b}"
PKG="${SP_EPISODE_PACKAGE_ID:-7ad22d027f80c7cc3e8fcb2e812e73a8}"
LABEL_ID="${SP_ANNOTATION_LABEL_ID:-dc65ab9c8b1fd32c00a2c706908c3bd5}"
EXP_CFG="${SP_EXPECT_CONFIG_REVISION:-6}"
EXP_ANN="${SP_EXPECT_ANNOTATION_REVISION:-3}"
EXP_QC="${SP_EXPECT_QC_REVISION:-2}"
EXP_WIN="${SP_EXPECT_MAX_WINDOW_US:-60000000}"
ADMIN_USER="${SP_ADMIN_USER:-admin}"
RUNTIME="$DEP/runtime-${TS}"
WEB_DROPIN="$HOME/.config/systemd/user/storage-platform-web.service.d"
FENCE="$WEB_DROPIN/10-storage-platform-dispatch.conf"
UNITS=(storage-platform.service storage-platform-web.service sp-worker.service \
       sp-worker-ai-qc.service sp-worker-ai-annotation.service)

say() { printf '\n== %s\n' "$*"; }
fail() { printf 'DEPLOY: FAIL %s\n' "$*"; exit 1; }
need() { [ -e "$1" ] || fail "missing required path: $1"; }

say "preflight"
[ -x "$BIN_SRC" ] || fail "candidate binary not executable: $BIN_SRC"
[ -f "$WEB_SRC/index.html" ] || fail "web build missing index.html: $WEB_SRC"
need "$REPO/worker/sp_worker/ai_dispatch.py"
need "$DEP/bin/storage-server"
if systemctl --user is-active storage-platform.service >/dev/null \
   || systemctl --user is-active storage-platform-web.service >/dev/null; then
  echo "   stack running: normal cutover"
else
  echo "   stack already stopped: resuming a previous run"
  ls "$FENCE".fenced-* >/dev/null 2>&1 \
    || fail "stack stopped but dispatch is not fenced; investigate before resuming"
fi
# 单元目录必须在围栏之前备份（已存在则复用）；回滚要恢复成"派发未围栏、无 runtime-pin"。
[ -e "$DEP/systemd-user.bak-${TS}" ] \
  || cp -a "$HOME/.config/systemd/user" "$DEP/systemd-user.bak-${TS}" \
  || fail "unit backup failed"
sha256sum "$BIN_SRC" | sed 's/^/   candidate sha256 /'
sha256sum "$DEP/bin/storage-server" | sed 's/^/   current   sha256 /'

say "fence dispatch and stop everything"
[ -f "$FENCE" ] && mv "$FENCE" "$FENCE.fenced-${TS}"
systemctl --user stop storage-platform.target "${UNITS[@]}" sp-workers.target
for _ in $(seq 1 30); do
  systemctl --user is-active "${UNITS[@]}" >/dev/null 2>&1 || break
  sleep 1
done
for u in "${UNITS[@]}"; do
  systemctl --user is-active "$u" >/dev/null 2>&1 && fail "$u still active after stop"
done
for p in 8080 8081; do
  curl -s --noproxy '*' -o /dev/null --max-time 2 "http://127.0.0.1:${p}/" \
    && fail "port $p still answering after stop"
done
echo "   all units stopped; dispatch fenced"

say "snapshot (data / binary / web / worker runtime)"
[ -e "$DEP/data.bak-${TS}" ] || cp -a "$DEP/data" "$DEP/data.bak-${TS}" || fail "data snapshot failed"
[ -e "$DEP/bin/storage-server.bak-${TS}" ] \
  || cp -a "$DEP/bin/storage-server" "$DEP/bin/storage-server.bak-${TS}" || fail "binary backup failed"
[ -e "$DEP/web.bak-${TS}" ] || cp -a "$DEP/web" "$DEP/web.bak-${TS}" || fail "web backup failed"
mkdir -p "$RUNTIME" || fail "runtime dir failed"
[ -e "$RUNTIME/worker" ] || cp -a "$REPO/worker" "$RUNTIME/worker" || fail "worker runtime snapshot failed"
[ -e "$RUNTIME/python" ] || cp -a "$REPO/python" "$RUNTIME/python" || fail "python runtime snapshot failed"
echo "   data.bak-${TS} bin/storage-server.bak-${TS} web.bak-${TS} runtime-${TS} systemd-user.bak-${TS}"

say "install candidate binary, web assets and pinned worker runtime"
install -m 0755 "$BIN_SRC" "$DEP/bin/storage-server" || fail "binary install failed"
rm -rf "$DEP/web.new" && cp -a "$WEB_SRC" "$DEP/web.new" || fail "web staging failed"
rm -rf "$DEP/web.old" && mv "$DEP/web" "$DEP/web.old" && mv "$DEP/web.new" "$DEP/web" || fail "web swap failed"
for u in sp-worker.service sp-worker-ai-qc.service sp-worker-ai-annotation.service; do
  d="$HOME/.config/systemd/user/$u.d"; mkdir -p "$d"
  cat > "$d/20-runtime-pin.conf" <<EOF
# 部署固定的 Worker 运行时（${TS}）：不再跟随仓库工作区，便于与二进制一起回滚。
[Service]
WorkingDirectory=${RUNTIME}/worker
Environment=PYTHONPATH=${RUNTIME}/python:${RUNTIME}/worker
EOF
done
systemctl --user daemon-reload || fail "daemon-reload failed"
echo "   installed $(sha256sum "$DEP/bin/storage-server" | cut -c1-16)… ; worker pinned to $RUNTIME"

say "start backend and Web only (dispatch still fenced, workers down)"
START_EPOCH=$(date +%s)
systemctl --user start storage-platform.service storage-platform-web.service || fail "start failed"
code=""
for _ in $(seq 1 60); do
  code=$(curl -s --noproxy '*' -o /dev/null -w '%{http_code}' "http://127.0.0.1:8080/health/ready" || true)
  [ "$code" = "200" ] && break; sleep 1
done
[ "$code" = "200" ] || fail "backend not ready (ready=$code); roll back"
w=$(curl -s --noproxy '*' -o /dev/null -w '%{http_code}' "http://127.0.0.1:8081/" || true)
[ "$w" = "200" ] || fail "web not serving (index=$w); roll back"
# 后端应用日志写到 logs/server.log（不在 journal 里）；只看最近一次启动之后的行。
LOG="$DEP/logs/server.log"
[ -f "$LOG" ] || fail "backend log not found: $LOG"
SLICE=$(tac "$LOG" | awk '/"event":"server.starting"/{exit} {print}' | tac)
printf '%s\n' "$SLICE" | grep -aE '"event":"engine.raft_leader"' | tail -1 | grep -q . \
  || fail "no leadership evidence for this start; roll back"
if printf '%s\n' "$SLICE" | grep -aiE "unsupported|apply_halted|refus" | head -5 | grep -q .; then
  printf '%s\n' "$SLICE" | grep -aiE "unsupported|apply_halted|refus" | head -5
  fail "refusal or halt in this start's log; roll back"
fi
journalctl --user -u storage-platform-web.service --since "@${START_EPOCH}" --no-pager \
  | grep -aq "ai-dispatch: enabled" && fail "dispatch publisher is enabled while fenced; roll back"
echo "   backend ready=200 web=$w leader ok, no refusal, dispatch fenced"

say "exact state check (revisions, label id, capability, draft)"
ADMIN_PW="${ADMIN_PW:?ADMIN_PW is required}" python3 - "$PROJECT" "$PKG" "$LABEL_ID" \
  "$EXP_CFG" "$EXP_ANN" "$EXP_QC" "$EXP_WIN" "$ADMIN_USER" <<'PY' || fail "state check failed; roll back"
import json, os, sys, urllib.request, urllib.error
project, pkg, label_id = sys.argv[1], sys.argv[2], sys.argv[3]
exp_cfg, exp_ann, exp_qc, exp_win = (int(sys.argv[4]), int(sys.argv[5]),
                                     int(sys.argv[6]), int(sys.argv[7]))
admin_user = sys.argv[8]
BASE = "http://127.0.0.1:8080"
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
             {"username": admin_user, "password": os.environ["ADMIN_PW"], "client": "program"})
assert s == 200, ("login", s, js)
t = js["session_token"]
bad = 0
s, cfg = call("GET", "/v1/admin/ai/openai-config", t=t)
print("   openai-config:", s, cfg.get("revision"), cfg.get("protocol"), cfg.get("output_mode"),
      cfg.get("chat_token_field"))
if s != 200 or cfg.get("protocol") != "chat_completions" or cfg.get("revision") != exp_cfg: bad += 1
s, ann = call("GET", f"/v1/admin/projects/{project}/ai-activation", t=t)
print("   ai-activation:", s, "rev", ann.get("revision"), "effective", ann.get("effective"),
      "blocker", ann.get("execution_blocker"))
if s != 200 or ann.get("revision") != exp_ann or not ann.get("effective"): bad += 1
s, qc = call("GET", f"/v1/admin/projects/{project}/ai-qc-activation", t=t)
print("   ai-qc-activation:", s, "rev", qc.get("revision"), "effective", qc.get("effective"))
if s != 200 or qc.get("revision") != exp_qc or not qc.get("effective"): bad += 1
s, lab = call("GET", f"/v1/admin/projects/{project}/annotation-labels", t=t)
ids = [x.get("label_id") for x in (lab.get("labels") or [])]
print("   labels:", s, ids)
if s != 200 or (label_id and label_id not in ids): bad += 1
s, js = call("POST", "/v1/auth/login",
             {"username": admin_user, "password": os.environ["ADMIN_PW"], "client": "program"})
t2 = js["session_token"]; call("POST", "/v1/auth/project", {"project_id": project}, t=t2)
s, cap = call("GET", "/v1/ai/capability", t=t2)
print("   capability:", s, cap.get("annotation_enabled"), cap.get("qc_enabled"),
      cap.get("execution_supported"), cap.get("execution_blocker"), cap.get("max_window_us"))
if s != 200 or not (cap.get("annotation_enabled") and cap.get("qc_enabled")
                    and cap.get("execution_supported")): bad += 1
if cap.get("max_window_us") != exp_win: bad += 1
s, ep = call("GET", f"/v1/packages/{pkg}/versions/1/annotation/episodes/0", t=t2)
print("   episode annotation:", s, "ai_sources=",
      len(ep.get("ai_sources", [])) if s == 200 else ep)
if s != 200: bad += 1
print("   STATE:", "OK" if bad == 0 else f"FAIL({bad})")
sys.exit(0 if bad == 0 else 1)
PY

say "clone canary (reload + provenance) must pass before reopening writes"
CANARY="${SP_TMP_ROOT:-/tmp/opencode/sp-rehearsal}/canary-${TS}"
mkdir -p "$(dirname "$CANARY")"
rm -rf "$CANARY"; cp -a "$DEP/data" "$CANARY"; rm -f "$CANARY/instance.lock"
LD_LIBRARY_PATH="$HOME/opt/sp-grpc/lib" STORAGE_ROOT="$CANARY" NODE_ID=node-1 CLUSTER_NODES=node-1 \
  LISTEN_ADDRESS=127.0.0.1 PORT=18083 NODE_RPC_PORT=19093 \
  "$DEP/bin/storage-server" > "${CANARY}.log" 2>&1 &
CANARY_PID=$!
cc=""
for _ in $(seq 1 40); do
  cc=$(curl -s --noproxy '*' -o /dev/null -w '%{http_code}' "http://127.0.0.1:18083/health/ready" || true)
  [ "$cc" = "200" ] && break; sleep 1
done
[ "$cc" = "200" ] || { kill "$CANARY_PID" 2>/dev/null; fail "canary backend not ready; roll back"; }
ADMIN_PW="$ADMIN_PW" python3 - "$PROJECT" "$PKG" "$ADMIN_USER" <<'PY'
import json, os, sys, urllib.request, urllib.error
project, pkg, admin_user = sys.argv[1], sys.argv[2], sys.argv[3]
BASE = "http://127.0.0.1:18083"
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
             {"username": admin_user, "password": os.environ["ADMIN_PW"], "client": "program"})
assert s == 200, ("login", s, js)
t = js["session_token"]; call("POST", "/v1/auth/project", {"project_id": project}, t=t)
s, ep = call("GET", f"/v1/packages/{pkg}/versions/1/annotation/episodes/0", t=t)
print("   canary reload:", s, "ai_sources=", len(ep.get("ai_sources", [])) if s == 200 else ep)
assert s == 200, "canary reload failed"
if ep.get("ai_sources"):
    src = ep["ai_sources"][0]
    print("   canary provenance:", src.get("state"), src.get("import_action"),
          "digest", str(src.get("source_event_digest"))[:16], "…")
PY
CANARY_RC=$?
kill "$CANARY_PID" 2>/dev/null
rm -rf "$CANARY"
[ "$CANARY_RC" = "0" ] || fail "canary failed; roll back"
echo "   canary ok (reload + provenance)"

say "unfence dispatch, restart Web and start workers"
for f in "$FENCE".fenced-*; do
  [ -e "$f" ] && mv "$f" "$FENCE"
done
[ -f "$FENCE" ] || fail "dispatch drop-in was not restored; investigate"
systemctl --user daemon-reload
# 解围栏后必须重启 Web：运行中的进程不会自动拿到恢复的派发环境变量。
systemctl --user restart storage-platform-web.service || fail "web restart failed; roll back"
systemctl --user start sp-workers.target || fail "workers failed to start; roll back"
sleep 6
for u in sp-worker.service sp-worker-ai-qc.service sp-worker-ai-annotation.service; do
  systemctl --user is-active "$u" >/dev/null || fail "$u not active; roll back"
done
journalctl --user -u sp-worker-ai-qc.service -u sp-worker-ai-annotation.service \
  --since "@${START_EPOCH}" --no-pager | grep -aE "dispatch: ready" | tail -2 | grep -q . \
  || fail "dispatchers did not report ready in this start; roll back"
journalctl --user -u storage-platform-web.service --since "@${START_EPOCH}" --no-pager \
  | grep -aq "ai-dispatch: enabled" || fail "dispatch publisher did not come back; roll back"
echo "   workers ready; dispatch publisher enabled again"

say "DEPLOY: PASS"
cat <<EOF

Rollback (must restore ALL of these together):
  systemctl --user stop storage-platform.target ${UNITS[*]} sp-workers.target
  cp -a $DEP/bin/storage-server.bak-${TS} $DEP/bin/storage-server
  rm -rf $DEP/web && mv $DEP/web.old $DEP/web
  rm -rf $DEP/data && cp -a $DEP/data.bak-${TS} $DEP/data
  rm -rf $HOME/.config/systemd/user && cp -a $DEP/systemd-user.bak-${TS} $HOME/.config/systemd/user
  systemctl --user daemon-reload && systemctl --user start storage-platform.service storage-platform-web.service sp-workers.target

注意：重开写入之后再用 data.bak-${TS} 回滚，会丢失这之后已接受的写入。
EOF
