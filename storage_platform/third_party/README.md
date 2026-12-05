# 第三方依赖

## 版本清单与 CI 校验（整改条目 P1-3）

log4cplus、nlohmann/json、Protobuf、RocksDB 与 gRPC gitlink 的版本、上游来源、
用途与引用状态登记在同目录的 [`VERSION`](VERSION)。在 `storage_platform/` 中运行
`python3 scripts/check_third_party_versions.py` 可离线校验这五项依赖。

- 更新清单中的依赖时，应同步检查 `VERSION` 与脚本中的版本提取器。
- `third_party/log4cplus/` 当前 `referenced = yes`：运行期日志框架（`src/common/log.cpp`），
  静态构建并关闭其自带测试与 logging server；校验脚本检查它在构建路径中有引用。
- `third_party/protobuf/`（7.37.0）与 `third_party/grpc/` 仅作参照、不参与构建，因此
  `referenced = no`；`third_party/rocksdb/`（11.12.0）只在
  `SP_USE_BUNDLED_ROCKSDB=ON` 时参与构建，故 `referenced = yes`。
- gRPC 是 Git gitlink（子模块），版本锁定为 Git HEAD 记录的 commit。脚本只读
  `git ls-files` / `git ls-tree`，**不会初始化或修改** vendor checkout。
- 脚本从 `storage_platform/` 向上解析 Git 根，因此本仓库（Git 根在上一级）也能读取
  真实索引，而不是误走无索引分支。`git archive` 产物没有 Git 索引、也不含 gitlink：
  源码树仍逐项校验，gRPC pin 会显式显示 `[SKIP]`，不会报告成“全部一致”。

## nlohmann/json 3.12.0

- 来源：PyPI `nlohmann-json` 3.12.0 wheel 中的 `nlohmann_json/include/nlohmann/` 目录树（等价于上游 v3.12.0 发布物）。
- 许可：MIT（见 `nlohmann/json.hpp` 文件头 SPDX 标识）。
- 用途：HTTP 层的 JSON 解析与生成、Manifest 校验、幂等指纹计算。
- 只使用头文件形式；构建时通过 `third_party/` 加入包含路径，不做修改。

## log4cplus 3.0.0

- 来源：`https://github.com/log4cplus/log4cplus` **master 快照**（`ChangeLog` 与
  `include/log4cplus/version.h` 均为 3.0.0；上游没有 `REL_3_0_0` 发布 tag，入库提交
  132c8b3，原出处当时未记录）。2026-10-24 与上游 master 逐字节核对通过（仅上游
  `.github/` 未入库），溯源风险由此消除。
- **补齐 `threadpool/` 子模块**：上游该目录是 git submodule
  （`https://github.com/log4cplus/ThreadPool.git`，pin `3abd50f`）。入库副本曾整体缺失
  这个子模块（`src/global-init.cxx` 无条件 `#include "ThreadPool.h"`），导致树内副本根本
  无法编译。现补入 `threadpool/ThreadPool.h` 与许可文件，内容取自上游同一 pin。
- 未入库：`catch` 子模块（只被 log4cplus 自带单测使用）。本项目按
  `WITH_UNIT_TESTS=OFF` + `LOG4CPLUS_BUILD_TESTING=OFF` 构建，不需要它；若要跑其自带
  单测，须先补 `catch/`。
- 许可：Apache-2.0（`LICENSE`）；`threadpool/` 为 zlib 许可（`threadpool/COPYING`）。
- 用途：运行期日志框架。`src/common/log.cpp` 只用 Logger/Appender 与自定义 JSON Layout，
  对外格式与环境变量（`LOG_PATH` / `AUDIT_LOG_PATH` / `LOG_LEVEL`）保持不变。
- 构建方式：`CMakeLists.txt` 以 `add_subdirectory(... EXCLUDE_FROM_ALL)` 静态构建，
  因此 log4cplus 自带的 `install()` 规则不进入本仓库的安装目标。

## RocksDB 源码

服务当前使用 RocksDB 8.9.1。安装该版本后，CMake 默认通过 pkg-config 找到它。
如果库装在自定义前缀（例如 `$HOME/opt/rocksdb-8.9`），可以这样配置：

```bash
export PKG_CONFIG_PATH="$HOME/opt/rocksdb-8.9/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
cmake -S . -B build
cmake --build build -j 4
```

仓库中保留的 RocksDB 11.12.0 源码已移除服务所用的旧版数据库打开接口。目前不要使用
`-DSP_USE_BUNDLED_ROCKSDB=ON` 构建此副本。

## gRPC / Protobuf 源码

仓库中的 `grpc/` 子模块与 `protobuf/` 源码不会自动启用节点 RPC。
当前主项目检测已安装的 gRPC/Protobuf、`protoc` 与 `grpc_cpp_plugin`。

**顶层 `third_party/protobuf/` 与 `third_party/grpc/` 源码仅供参照，不参与构建。**
构建使用 gRPC 自带的 Protobuf（7.35.1），经已安装（prefix）的 gRPC 提供；顶层
`protobuf/`（7.37.0）与 gRPC 自带版本不一致，**不得混用**，也不得将其纳入编译。

### 现状（2026-10-10 实测）

如需从 `grpc/` 源码构建，请在仓库根目录先运行
`git submodule update --init --recursive storage_platform/third_party/grpc`，
然后返回 `storage_platform/` 执行下面的命令。顶层 `protobuf/` 是 7.37.0，而 gRPC 自带 7.35.1——
**构建 gRPC 请用自带的 7.35.1**（`-DgRPC_PROTOBUF_PROVIDER=module`），不要混用两份版本。

已实测可用、约 80 分钟 / 12 核的配方（前缀 `$HOME/opt/sp-grpc`）：

```bash
cmake -S third_party/grpc -B /tmp/grpc-build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=$HOME/opt/sp-grpc -DBUILD_SHARED_LIBS=ON \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DgRPC_INSTALL=ON -DgRPC_BUILD_TESTS=OFF \
  -DgRPC_DOWNLOAD_ARCHIVES=OFF -DgRPC_ABSL_PROVIDER=module \
  -DgRPC_PROTOBUF_PROVIDER=module -DgRPC_CARES_PROVIDER=module \
  -DgRPC_RE2_PROVIDER=module -DgRPC_ZLIB_PROVIDER=module -DgRPC_SSL_PROVIDER=package \
  -Dprotobuf_INSTALL=ON -Dprotobuf_BUILD_TESTS=OFF -DgRPC_BUILD_GRPC_CPP_PLUGIN=ON
cmake --build /tmp/grpc-build -j8 && cmake --install /tmp/grpc-build
```

`BUILD_SHARED_LIBS=ON` 不是偏好：静态配置下 `grpc++.pc` 的 `Libs:` 只给 `-lgrpc++`，
链接会缺 Abseil 符号；`gRPC_SSL_PROVIDER=package` 复用系统 OpenSSL（与本仓库的
`OpenSSL::SSL` 一致），不引入 BoringSSL。

**必须补一个 `re2.pc`，否则会静默失败**：RE2 不安装 `.pc`，而 `grpc.pc` 的
`Requires.private` 里有 `re2`，于是 `pkg-config --exists grpc++` 失败——主项目**不报错**，
只打印“节点 RPC: 关闭”，表现为“装了 gRPC 却仍是单节点”。装完 gRPC 后手工写
`$HOME/opt/sp-grpc/lib/pkgconfig/re2.pc`：

```
includedir=$HOME/opt/sp-grpc/include
libdir=$HOME/opt/sp-grpc/lib

Name: re2
Description: RE2 is a fast, safe, thread-friendly regular expression engine.
Version: 0.0.0
Cflags: -pthread -I${includedir}
Libs: -pthread -L${libdir} -lre2
```

主项目的配置与运行（三点都是实测踩出来的）：

```bash
export PKG_CONFIG_PATH=$HOME/opt/sp-grpc/lib/pkgconfig:$HOME/opt/rocksdb-8.9/lib/pkgconfig
export LD_LIBRARY_PATH=$HOME/opt/sp-grpc/lib        # 运行时：RUNPATH 不含 libgrpc++ 的传递依赖（absl）
cmake -S . -B build-grpc -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_PREFIX_PATH=$HOME/opt/sp-grpc -Dprotobuf_MODULE_COMPATIBLE=ON
```

- `-Dprotobuf_MODULE_COMPATIBLE=ON`：否则 `Protobuf_LIBRARIES` 为空、链接缺 `libprotobuf.so`。
- `LD_LIBRARY_PATH` 只在**运行**时必要（构建期的 RUNPATH 只覆盖直接依赖）。
- gRPC 头必须按 `-isystem` 引入（`CMakeLists.txt` 已如此处理）：否则 rpc.cpp 一个 TU 会
  带出 146 条第三方头告警（absl `__int128` 的 `-Wpedantic` 等），与本仓库“警告视为缺陷”
  的口径冲突。

OpenSSL、ICU 与 Argon2 仍通过系统或本地安装提供。
