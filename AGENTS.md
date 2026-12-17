# zerobot-daq 仓库指南

## 工作目录

主工程位于 [storage_platform/](storage_platform/)。进入该目录后，先读 [子目录指南](storage_platform/AGENTS.md) 和 [构建与测试说明](storage_platform/README.md#构建与测试)。子目录指南中的构建命令以 `storage_platform/` 为工作目录。下文路径也相对于该目录。

开始前检查 `git status --short --branch`，保留已有修改和未跟踪文件。评审任务默认只读，注明评审的是提交还是工作区，按严重性列出文件行号、触发条件、影响和验证结果。

## 按改动选择入口

- C++20 服务的实现和头文件分别在 `src/`、`include/`。HTTP 网关通过 `StorageEngine` 访问存储。涉及 Raft 和 RocksDB 时，结合 `docs/store-architecture.md` 核对重放、快照和故障恢复语义。
- 修改 HTTP 接口时同步检查 `docs/api.md`、`python/sp_client/` 和 `web/src/api/`。节点 RPC 契约在 `proto/engine.proto`。
- 统一命令 `sp` 和管理命令 `sp-admin` 分别位于 `python/sp_cli/` 和 `python/sp_admin/`，使用说明见 `docs/cli.md`。转换和质检逻辑位于 `worker/sp_worker/` 和 `worker/qc/`。
- React、TypeScript 和 Vite 前端位于 `web/`。保持现有中文界面和交互约定。构建产物 `web/dist/` 和中间产物 `build*/`、`tmp/` 仅保留在本地，部署时从源码构建。

## 常用验证

从 Git 仓库根目录执行一次 `cd storage_platform`。按任务选择下面的命令。后端使用 CMake 3.20+ 和系统安装的 RocksDB 8.9.1，保持 `SP_USE_BUNDLED_ROCKSDB=OFF`。多节点测试需要 gRPC 和 Protobuf，账号登录需要 Argon2。

```bash
cmake -S . -B build
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

在 Python 3.10+ 虚拟环境中安装 SDK 和 Worker。需要服务端的用例显式指定本次构建的二进制，避免缺少服务时跳过。

```bash
python3 -m pip install -e '.[dev]' -e ./worker
SP_TEST_SERVER_BIN="$PWD/build/storage-server" SP_REQUIRE_SERVER_BIN=1 \
  python3 -m pytest python/tests/ worker/tests/ -q -rs
```

Web 使用 Node.js 20+。首次安装或锁文件变化时执行 `(cd web && npm ci)`。用 `(cd web && npm test && npm run build)` 检查契约和构建。涉及交互时另选 `web/package.json` 中对应的 Playwright 冒烟测试。

故障注入使用独立的 `build-fp/` 和 `-DSP_ENABLE_FAILPOINTS=ON`，按 `scripts/ci_local.sh` 的故障注入步骤设置 `SP_FAILPOINT_TEST=1` 和测试二进制路径。测试使用隔离的临时数据目录，避免污染已有存储、凭据或采集样本。

## 交付

按 `docs/coding-style.md` 编写代码，为行为变化补充回归测试。分别报告已执行、失败、跳过和未验证的检查。发布验收参照 `docs/release-acceptance.md`，注明使用的构建、样本来源及单机或多节点环境。
