cmake_minimum_required(VERSION 3.20)
project(storage_platform VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "构建类型" FORCE)
endif()

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

# Argon2id：密码哈希（docs/ui-username-password-auth-design.md §3.3）。找到则
# 启用账号登录（SP_HAVE_ARGON2）；缺失时不允许降级为弱算法——相关接口在
# 运行期拒绝启用账号登录，直到安装 libargon2 后重新构建。
find_library(SP_ARGON2_LIBRARY NAMES argon2)
find_file(SP_ARGON2_HEADER NAMES argon2.h)
if(SP_ARGON2_LIBRARY)
  message(STATUS "Argon2: ${SP_ARGON2_LIBRARY}")
else()
  message(STATUS "Argon2: 未找到（账号登录将被禁用，请安装 libargon2）")
endif()

# ICU：用户名 NFC 规范化与 Unicode case-fold（§3.2）。**必需**——用户名唯一性
# 依赖一致的规范化语义；缺 ICU 时退化为 ASCII 折叠会与 sp_admin/Python 的
# 完整 Unicode 规范化不一致，导致同一账号在两处判定不同（改密/登录失败）。
# 与 libargon2 同理：宁可拒绝构建，也不静默降级。
find_package(ICU REQUIRED COMPONENTS uc)
message(STATUS "ICU: ${ICU_VERSION}")

# 日志框架：third_party/log4cplus（3.0.0）。日志格式契约（每行一个 JSON 对象）由
# src/common/log.cpp 生成，log4cplus 只提供 Logger 层级、级别过滤与 Appender 生命周期；
# 因此这里只需要静态库本身：关闭它自带的单测、logging server 与共享库构建。
# EXCLUDE_FROM_ALL：log4cplus 自带的 install() 规则不进入本仓库的 install 目标；
# 它的构建依赖由 sp_core 的 target_link_libraries 保证。
set(BUILD_SHARED_LIBS OFF CACHE BOOL "第三方依赖一律静态构建" FORCE)
# WITH_UNIT_TESTS 是 log4cplus 的通用名开关：打开会把 catch 塞进库里（本项目不构建它的
# 单测，也没有 vendored catch 子模块），必须显式关闭。
set(WITH_UNIT_TESTS OFF CACHE BOOL "log4cplus 自带单测" FORCE)
set(LOG4CPLUS_BUILD_TESTING OFF CACHE BOOL "log4cplus 自带测试" FORCE)
set(LOG4CPLUS_BUILD_LOGGINGSERVER OFF CACHE BOOL "log4cplus 日志服务器" FORCE)
# log4cplus 只按窄字符（tchar=char）使用：JSON 行是 UTF-8 字节，宽字符构建的 tstring 与
# 本文件的字符串处理对不上。目录作用域普通变量：CMP0077 下 option() 不会覆盖它。
set(UNICODE OFF)
add_subdirectory(third_party/log4cplus ${CMAKE_BINARY_DIR}/third-party/log4cplus
                 EXCLUDE_FROM_ALL)

# RocksDB：元数据状态机与 Raft 日志（docs/store-architecture.md §2）。
find_package(PkgConfig QUIET)
option(SP_USE_BUNDLED_ROCKSDB "从 third_party/rocksdb 构建 RocksDB" OFF)
if(SP_USE_BUNDLED_ROCKSDB)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rocksdb/CMakeLists.txt")
    message(FATAL_ERROR "缺少 third_party/rocksdb 源码")
  endif()
  set(WITH_TESTS OFF CACHE BOOL "构建 RocksDB 测试" FORCE)
  set(WITH_BENCHMARK_TOOLS OFF CACHE BOOL "构建 RocksDB 基准工具" FORCE)
  set(WITH_TOOLS OFF CACHE BOOL "构建 RocksDB 工具" FORCE)
  set(WITH_CORE_TOOLS OFF CACHE BOOL "构建 RocksDB 核心工具" FORCE)
  set(WITH_TRACE_TOOLS OFF CACHE BOOL "构建 RocksDB 跟踪工具" FORCE)
  set(WITH_GFLAGS OFF CACHE BOOL "启用 RocksDB gflags" FORCE)
  set(ROCKSDB_BUILD_SHARED OFF CACHE BOOL "构建 RocksDB 共享库" FORCE)
  add_subdirectory(third_party/rocksdb ${CMAKE_BINARY_DIR}/third-party/rocksdb)
elseif(PkgConfig_FOUND)
  pkg_check_modules(ROCKSDB REQUIRED rocksdb)
else()
  message(FATAL_ERROR "系统 RocksDB 检测需要 pkg-config，或设置 SP_USE_BUNDLED_ROCKSDB=ON")
endif()

# 节点间 RPC（docs/store-design.md §5）：gRPC + Protobuf 可选依赖。
# 找到则编译多节点复制路径（SP_HAVE_NODE_RPC）；否则引擎退化单节点运行。
option(SP_ENABLE_NODE_RPC "构建节点间 gRPC RPC（多节点复制）" ON)
set(SP_HAVE_NODE_RPC OFF)
if(SP_ENABLE_NODE_RPC)
  find_package(Protobuf QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(GRPCPP QUIET grpc++)
  endif()
  find_program(SP_PROTOC protoc)
  find_program(SP_GRPC_CPP_PLUGIN grpc_cpp_plugin)
  if(Protobuf_FOUND AND GRPCPP_FOUND AND SP_PROTOC AND SP_GRPC_CPP_PLUGIN)
    set(SP_HAVE_NODE_RPC ON)
    message(STATUS "节点 RPC: 启用（grpc++ ${GRPCPP_VERSION}）")
  else()
    message(STATUS "节点 RPC: 关闭（缺少 gRPC/Protobuf，引擎按单节点构建）")
  endif()
endif()

# AI 模型目录查询：可选 libcurl（>=7.85 才提供 CURLOPT_PROTOCOLS_STR 与
# CURLOPT_REDIR_PROTOCOLS_STR）。缺失或过旧时照常构建，接口在运行期返回 501，
# 不在发布构建里引入 ad-hoc shell/curl 或把密钥放进 argv/env。
set(SP_HAVE_LIBCURL OFF)
if(PkgConfig_FOUND)
  pkg_check_modules(LIBCURL QUIET "libcurl>=7.85.0")
endif()
if(LIBCURL_FOUND)
  set(SP_HAVE_LIBCURL ON)
  message(STATUS "libcurl: 启用（${LIBCURL_VERSION}）")
else()
  message(STATUS "libcurl: 未找到 >=7.85（模型目录接口返回 501）")
endif()

set(SP_CORE_SOURCES
  src/common/error.cpp
  src/common/crypto.cpp
  src/common/fsutil.cpp
  src/common/pathcheck.cpp
  src/common/netaddr.cpp
  src/common/range.cpp
  src/common/annotation.cpp
  src/common/blobstore.cpp
  src/common/writebudget.cpp
  src/common/timeutil.cpp
  src/common/config.cpp
  src/common/log.cpp
  src/common/metrics.cpp
  src/common/jsonutil.cpp
  src/common/ai_openai_catalog.cpp
  src/common/workers.cpp
  src/common/ratelimit.cpp
  src/common/textutil.cpp
  src/http/request.cpp
  src/http/response.cpp
  src/http/router.cpp
  src/http/tls.cpp
  src/http/server.cpp
  src/engine/types.cpp
  src/engine/active_learning_selection.cpp
  src/engine/active_learning_feedback.cpp
  src/engine/engine_active_learning.cpp
  src/engine/engine_active_learning_evidence.cpp
  src/engine/recollection_evidence.cpp
  src/engine/recollection_rules.cpp
  src/engine/recollection_commitment.cpp
  src/engine/engine_collection_tasks.cpp
  src/engine/collection_attribution_store.cpp
  src/engine/ai_task_store.cpp
  src/engine/ai_task_input.cpp
  src/engine/ai_result_validate.cpp
  src/engine/ai_annotation_provenance.cpp
  src/engine/ai_worker_credential.cpp
  src/engine/qc_worker_readiness_store.cpp
  src/engine/engine_qc_worker_readiness.cpp
  src/engine/ai_project_activation.cpp
  src/engine/engine_ai_project_activation.cpp
  src/engine/engine_ai_config.cpp
  src/engine/engine_ai_tasks.cpp
  src/engine/keycodec.cpp
  src/engine/chunkgctask.cpp
  src/engine/chunkretire.cpp
  src/engine/inspect.cpp
  src/engine/chunkstore.cpp
  src/engine/placement.cpp
  src/engine/placement_auto.cpp
  src/engine/engine_placement_auto.cpp
  src/engine/metastate.cpp
  src/engine/metastate_kv.cpp
  src/engine/metastate_snapshot.cpp
  src/engine/rebuildsnapshot.cpp
  src/engine/repairsnapshot.cpp
  src/engine/manifestaudit.cpp
  src/engine/snapshotfile.cpp
  src/engine/snapshotchunk.cpp
  src/engine/raftlog.cpp
  src/engine/raftnode.cpp
  src/engine/raftnode_replication.cpp
  src/engine/raftnode_runtime.cpp
  src/engine/command.cpp
  src/engine/workflow.cpp
  src/engine/lineage.cpp
  src/engine/lineage_query.cpp
  src/engine/lineage_import.cpp
  src/engine/lineage_external.cpp
  src/engine/lineage_adapters.cpp
  src/engine/lineage_store.cpp
  src/engine/lineage_projection.cpp
  src/engine/lineage_report_stage.cpp
  src/engine/lineage_report_publish.cpp
  src/engine/lineage_report_blob.cpp
  src/engine/lineage_report_retire.cpp
  src/engine/lineage_report_adoption.cpp
  src/engine/lineage_report_blob_replica.cpp
  src/engine/engine_workflow.cpp
  src/engine/engine_lineage.cpp
  src/engine/engine_lineage_projection.cpp
  src/engine/engine_training.cpp
  src/engine/webrecord.cpp
  src/engine/annotationrec.cpp
  src/engine/distributed_engine.cpp
  src/engine/engine_rpc_backend.cpp
  src/engine/engine_annotation.cpp
  src/engine/engine_annotation_api.cpp
  src/engine/engine_package.cpp
  src/engine/engine_blob.cpp
  src/engine/engine_topology.cpp
  src/engine/engine_repair_transfer.cpp
  src/engine/engine_apply.cpp
  src/engine/engine_adminqueue.cpp
  src/engine/engine_maintenance.cpp
  src/engine/engine_gc.cpp
  src/engine/engine_gc_upload.cpp
  src/engine/engine_gc_chunk.cpp
  src/engine/engine_admin.cpp
  src/engine/engine_admin_http.cpp
  src/engine/engine_factory.cpp
  src/engine/bootstrap.cpp
  src/engine/adminqueue.cpp
  src/engine/rpc.cpp
  src/api/auth_handlers.cpp
  src/api/gateway.cpp
  src/api/handlers.cpp
  src/api/service.cpp
)

add_library(sp_core STATIC ${SP_CORE_SOURCES})
# 公共头文件统一放在与 src/ 平级的 include/ 下，按模块分子目录；源文件里保持
# `#include "engine/xxx.h"` 形式，因此只需把 include/ 加入搜索路径。
target_include_directories(sp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
                                          src third_party)
target_link_libraries(sp_core PUBLIC OpenSSL::Crypto OpenSSL::SSL Threads::Threads)
if(SP_ARGON2_LIBRARY)
  target_link_libraries(sp_core PUBLIC ${SP_ARGON2_LIBRARY})
  target_compile_definitions(sp_core PUBLIC SP_HAVE_ARGON2)
endif()
target_link_libraries(sp_core PUBLIC ICU::uc)
target_compile_definitions(sp_core PUBLIC SP_HAVE_ICU)
if(SP_HAVE_LIBCURL)
  # 只给目录模块加定义与头路径：避免给整个 sp_core 换编译命令行而触发无关重编。
  set_source_files_properties(src/common/ai_openai_catalog.cpp PROPERTIES
    COMPILE_DEFINITIONS "SP_HAVE_LIBCURL"
    INCLUDE_DIRECTORIES "${LIBCURL_INCLUDE_DIRS}")
  target_link_directories(sp_core PRIVATE ${LIBCURL_LIBRARY_DIRS})
  target_link_libraries(sp_core PRIVATE ${LIBCURL_LIBRARIES})
endif()
# 日志框架只在 src/common/log.cpp 里使用：PRIVATE 链接即可（静态库的 PRIVATE 依赖仍会
# 以 LINK_ONLY 形式传给最终可执行目标），log4cplus 头不出现在任何公开头文件里。
target_link_libraries(sp_core PRIVATE log4cplus::log4cplus)
if(SP_USE_BUNDLED_ROCKSDB)
  # RocksDB headers are third-party code; keep our strict warnings on project sources.
  target_include_directories(sp_core SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rocksdb/include")
  target_link_libraries(sp_core PUBLIC rocksdb)
elseif(ROCKSDB_FOUND)
  target_include_directories(sp_core SYSTEM PUBLIC ${ROCKSDB_INCLUDE_DIRS})
  target_link_directories(sp_core PUBLIC ${ROCKSDB_LIBRARY_DIRS})
  target_link_libraries(sp_core PUBLIC ${ROCKSDB_LIBRARIES})
endif()
# 节点间 RPC：构建期用 protoc 生成到二进制目录（源码树不留生成物）。
if(SP_HAVE_NODE_RPC)
  set(SP_PROTO_GEN_DIR ${CMAKE_BINARY_DIR}/proto-gen)
  file(MAKE_DIRECTORY ${SP_PROTO_GEN_DIR})
  set(SP_PROTO_SRC ${SP_PROTO_GEN_DIR}/engine.pb.cc ${SP_PROTO_GEN_DIR}/engine.grpc.pb.cc)
  add_custom_command(
    OUTPUT ${SP_PROTO_SRC} ${SP_PROTO_GEN_DIR}/engine.pb.h ${SP_PROTO_GEN_DIR}/engine.grpc.pb.h
    COMMAND ${SP_PROTOC} --proto_path=${CMAKE_SOURCE_DIR}/proto
            --cpp_out=${SP_PROTO_GEN_DIR} --grpc_out=${SP_PROTO_GEN_DIR}
            --plugin=protoc-gen-grpc=${SP_GRPC_CPP_PLUGIN}
            ${CMAKE_SOURCE_DIR}/proto/engine.proto
    DEPENDS ${CMAKE_SOURCE_DIR}/proto/engine.proto
    COMMENT "生成节点 RPC Protobuf/gRPC 代码")
  target_sources(sp_core PRIVATE ${SP_PROTO_SRC})
  target_include_directories(sp_core PUBLIC ${SP_PROTO_GEN_DIR})
  target_compile_definitions(sp_core PUBLIC SP_HAVE_NODE_RPC)
  target_link_libraries(sp_core PUBLIC ${GRPCPP_LIBRARIES} ${Protobuf_LIBRARIES})
  target_link_directories(sp_core PUBLIC ${GRPCPP_LIBRARY_DIRS})
  # 第三方头（gRPC/absl/protobuf）必须作为 **SYSTEM** 头引入：否则本项目的
  # -Wpedantic/-Wconversion/-Wshadow 会把它们内部的 __int128、隐式转换等报成我们的
  # 告警（启用节点 RPC 时实测 146 条，全部来自第三方头），而本仓库的口径是
  # "警告视为缺陷"——开着 RPC 就没法干净构建。SYSTEM 只抑制其内部告警，不改可见性。
  target_include_directories(sp_core SYSTEM PUBLIC ${GRPCPP_INCLUDE_DIRS}
                                                  ${Protobuf_INCLUDE_DIRS})
  # 生成代码不参与本项目的严格告警（第三方产物）。
  set_source_files_properties(${SP_PROTO_SRC} PROPERTIES COMPILE_OPTIONS "-w")
endif()
target_compile_options(sp_core PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror)

# 故障注入开关：默认 OFF（生产安全默认值）。
# 已接线的注入点（命中 STORAGE_FAILPOINT=<点名> 即 _exit(86)，用于精确砸在持久化边界）：
#   chunk_durable_before_put_chunk        块已 durable（含代际标记）、元数据未提交
#   raft_apply_before_last_applied        状态机已施加、lastApplied 未持久化
#   raft_snapshot_after_export            快照已从状态机导出、未落盘
#   snapshot_install_after_raft_record_before_restore  安装记录已落盘、MetaState 未恢复
#   snapshot_install_after_restore_before_complete     MetaState 已恢复、完成标记未清除
#   snapshot_install_complete_persist_failed           安装收尾落盘失败（不崩溃，返回失败）
#   membership_after_append_before_commit              配置条目已追加（durable）、未提交
#   membership_after_commit_before_stepdown            移除自身的配置已提交、未退位
#   membership_install_conf_before_restore             安装快照时快照携带的 conf 已落盘、MetaState 未恢复
#   placement_after_advance_commit                     迁移批次及扫描游标已提交
#   placement_retire_after_delete_before_ack           旧副本已退休、确认尚未提交
#   quality_apply_before_commit[:operation]            质检流转命令提交前（只命中指定 operation）
#   quality_write_before_commit[:operation]            质检 submit/claim/complete 提交前（仅新版 QC 任务）
#（旧点 snapshot_install_before_last_applied 已随安装协议改造退役；前三点仅多节点可达）
# 用例见 python/tests/test_failpoints.py（需 SP_FAILPOINT_TEST=1 + SP_TEST_SERVER_BIN 指向
# 本开关构建出的二进制）。生产构建必须保持 OFF：开启会把 /metrics 的
# sp_failpoints_enabled 从 0 翻成 1，而集成测试断言生产构建该指标为 0。
option(SP_ENABLE_FAILPOINTS "启用崩溃/故障恢复测试用的故障注入点；生产构建必须保持 OFF" OFF)
option(SP_ENABLE_ASAN "启用 AddressSanitizer（与 TSan 互斥）" OFF)
option(SP_ENABLE_TSAN "启用 ThreadSanitizer（与 ASan 互斥）" OFF)
option(SP_ENABLE_UBSAN "启用 UndefinedBehaviorSanitizer" OFF)
option(SP_ENABLE_COVERAGE "启用 gcov 覆盖率插桩（度量用，不设阈值）" OFF)
option(SP_ENABLE_CLANG_TIDY "使用 clang-tidy 做静态分析" OFF)
if(SP_ENABLE_CLANG_TIDY)
  find_program(SP_CLANG_TIDY clang-tidy REQUIRED)
  set(CMAKE_CXX_CLANG_TIDY "${SP_CLANG_TIDY}")
  # sp_core 在本选项声明之前已创建；显式写入 target property，确保核心库也进入
  # clang-tidy，而不是只有之后创建的 server/unit 目标被分析。
  set_property(TARGET sp_core PROPERTY CXX_CLANG_TIDY "${SP_CLANG_TIDY}")
endif()
if(SP_ENABLE_ASAN AND SP_ENABLE_TSAN)
  message(FATAL_ERROR "SP_ENABLE_ASAN 与 SP_ENABLE_TSAN 不能同时启用")
endif()
set(SP_SANITIZER_FLAGS "")
if(SP_ENABLE_ASAN)
  set(SP_SANITIZER_FLAGS "-fsanitize=address -fno-omit-frame-pointer")
elseif(SP_ENABLE_TSAN)
  set(SP_SANITIZER_FLAGS "-fsanitize=thread -fno-omit-frame-pointer")
endif()
if(SP_ENABLE_UBSAN)
  string(APPEND SP_SANITIZER_FLAGS " -fsanitize=undefined")
endif()
if(SP_SANITIZER_FLAGS)
  separate_arguments(SP_SANITIZER_FLAGS)
  # 这些选项在 sp_core 创建之后才由配置开关决定，显式写入每个目标，避免仅对
  # 后续目标生效而让核心库漏掉 sanitizer。静态库本身不链接，但 PUBLIC link
  # options 会传递给所有使用 sp_core 的可执行目标，保证运行时也带上插桩。
  target_compile_options(sp_core PRIVATE ${SP_SANITIZER_FLAGS})
  target_link_options(sp_core PUBLIC ${SP_SANITIZER_FLAGS})
endif()
if(SP_ENABLE_FAILPOINTS)
  target_compile_definitions(sp_core PRIVATE SP_ENABLE_FAILPOINTS)
endif()
if(SP_ENABLE_COVERAGE)
  # 覆盖率是度量而不是门禁：首轮只产出报告与基线，阈值待基线稳定后再定。
  set(SP_COVERAGE_FLAGS "--coverage -fno-omit-frame-pointer")
  separate_arguments(SP_COVERAGE_FLAGS)
  target_compile_options(sp_core PRIVATE ${SP_COVERAGE_FLAGS})
  target_link_options(sp_core PUBLIC ${SP_COVERAGE_FLAGS})
endif()

# 覆盖率度量（P3-5）：默认 OFF。开启后给 sp_core 插桩 gcov（--coverage），链接选项
# PUBLIC 传递给所有使用者。**只度量、不设通过阈值**——首轮先发布基线（数值与口径见
# docs/release-acceptance.md「覆盖率基线（首轮与第二轮）」），阈值待基线稳定后另行评审。
# 用法：
#   cmake -S . -B build-cov -DSP_ENABLE_COVERAGE=ON && cmake --build build-cov -j
#   ctest --test-dir build-cov --output-on-failure        # 只跑 C++ 单测
#   cmake --build build-cov --target coverage            # → coverage.xml / coverage-html/
option(SP_ENABLE_COVERAGE "启用 gcov 覆盖率插桩（度量用，不设通过阈值）" OFF)
if(SP_ENABLE_COVERAGE)
  set(SP_COVERAGE_FLAGS --coverage)
  target_compile_options(sp_core PRIVATE ${SP_COVERAGE_FLAGS})
  target_link_options(sp_core PUBLIC ${SP_COVERAGE_FLAGS})
endif()

# ---- fuzz / 畸形输入 harness（P0）：默认 OFF，不进入默认构建产物集合之外的任何流程 ----
#
# 覆盖后端 P0 的解析面：HTTP 请求行/头/Content-Length、Range/条件请求、manifest
# 路径与 JSON 校验、annotation 事件 JSON。只编译被测解析器所在的翻译单元（common/
# 与 http/request.cpp），**不链接 sp_core**：跑 fuzz 不需要 RocksDB/Raft/gRPC，
# 构建时间从十分钟级降到秒级，也不触碰任何生产源码。
#
# 同一个可执行目标 sp-fuzz-harness 提供两层能力：
#   1. 本机 g++ + ASan/UBSan 的确定性 corpus/变异驱动（默认，见 fuzz/README.md）；
#   2. fuzz/fuzz_targets.cpp 里的 LLVMFuzzerTestOneInput：将来有 clang 时链接
#      fuzz/fuzz_refs.cpp + fuzz/fuzz_targets.cpp（不含 fuzz_driver.cpp）即可接 libFuzzer。
#
# 不注册 ctest：fuzz 不属于默认测试集合，按需运行
#   scripts/run_fuzz_harness.py --binary build-fuzz/sp-fuzz-harness
# 或 cmake --build build-fuzz --target fuzz-run。
option(SP_ENABLE_FUZZ_HARNESS "构建后端解析器 fuzz/畸形输入 harness（g++ + ASan/UBSan）" OFF)
option(SP_FUZZ_SANITIZE "fuzz harness 自带 -fsanitize=address,undefined" ON)
if(SP_ENABLE_FUZZ_HARNESS)
  if(SP_ENABLE_TSAN AND SP_FUZZ_SANITIZE)
    message(FATAL_ERROR "SP_FUZZ_SANITIZE 与 SP_ENABLE_TSAN 不能同时启用")
  endif()
  set(SP_FUZZ_PARSER_SOURCES
    src/common/error.cpp
    src/common/crypto.cpp
    src/common/textutil.cpp
    src/common/pathcheck.cpp
    src/common/jsonutil.cpp
    src/common/annotation.cpp
    src/common/range.cpp
    src/http/request.cpp)
  add_library(sp-fuzz-parsers STATIC ${SP_FUZZ_PARSER_SOURCES})
  target_include_directories(sp-fuzz-parsers PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
                                                   ${CMAKE_CURRENT_SOURCE_DIR}/src
                                                   ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
  target_link_libraries(sp-fuzz-parsers PUBLIC OpenSSL::Crypto ICU::uc Threads::Threads)
  target_compile_options(sp-fuzz-parsers PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                 -Wconversion -Werror)

  add_executable(sp-fuzz-harness fuzz/fuzz_refs.cpp fuzz/fuzz_targets.cpp fuzz/fuzz_driver.cpp)
  target_link_libraries(sp-fuzz-harness PRIVATE sp-fuzz-parsers)
  target_compile_options(sp-fuzz-harness PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                -Wconversion -Werror)
  # corpus 根目录写进二进制，便于从任意工作目录直接运行；--corpus 可覆盖。
  target_compile_definitions(sp-fuzz-harness PRIVATE
    SP_FUZZ_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus")

  if(SP_FUZZ_SANITIZE)
    set(SP_FUZZ_SANITIZER_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer
        -fno-sanitize-recover=all -g)
    target_compile_options(sp-fuzz-parsers PRIVATE ${SP_FUZZ_SANITIZER_FLAGS})
    target_compile_options(sp-fuzz-harness PRIVATE ${SP_FUZZ_SANITIZER_FLAGS})
    target_link_options(sp-fuzz-harness PRIVATE ${SP_FUZZ_SANITIZER_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(sp-fuzz-parsers PRIVATE ${SP_SANITIZER_FLAGS})
    target_compile_options(sp-fuzz-harness PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(sp-fuzz-harness PRIVATE ${SP_SANITIZER_FLAGS})
  endif()

  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_custom_target(fuzz-run
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_fuzz_harness.py
              --binary $<TARGET_FILE:sp-fuzz-harness> --seconds 20
      DEPENDS sp-fuzz-harness
      COMMENT "运行 fuzz harness（固定 corpus + 20 秒变异）")
  endif()
  message(STATUS "fuzz harness: 启用（sp-fuzz-harness，ASan/UBSan=${SP_FUZZ_SANITIZE}）")
endif()

add_executable(storage-server src/main.cpp)
target_link_libraries(storage-server PRIVATE sp_core)
# `storage-server --version` 是停机记录的一部分（docs/backup-restore-procedure.md）；
# 版本来自项目定义，避免源码里再维护一份会漂移的常量。
target_compile_definitions(storage-server PRIVATE SP_SERVER_VERSION="${PROJECT_VERSION}")
target_compile_options(storage-server PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror)
if(SP_ENABLE_COVERAGE)
  target_compile_options(storage-server PRIVATE ${SP_COVERAGE_FLAGS})
  target_link_options(storage-server PRIVATE ${SP_COVERAGE_FLAGS})
endif()
if(SP_SANITIZER_FLAGS)
  target_compile_options(storage-server PRIVATE ${SP_SANITIZER_FLAGS})
  target_link_options(storage-server PRIVATE ${SP_SANITIZER_FLAGS})
endif()

install(TARGETS storage-server RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
  # 引擎单测的进程级入口（ticker fail-stop 子进程模式 + python 集成用例的 SP_TEST_SEED_*
  # 现场预置）。这些入口在独立静态库里只编译一次，storage-unit 与各引擎域目标共用；
  # storage-unit 仍是 python 集成用例的现场预置器，调用方式不变。
  add_library(engine-unit-support STATIC tests/support/engine_unit_entrypoints.cpp)
  target_link_libraries(engine-unit-support PRIVATE sp_core)
  target_compile_options(engine-unit-support PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                   -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(engine-unit-support PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(engine-unit-support PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(engine-unit-support PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(engine-unit-support PRIVATE ${SP_SANITIZER_FLAGS})
  endif()

  # CV47 acceptance 停机取证 helper（只读 MetaState / 现有 RaftLog 队列；不改生产 API）。
  add_executable(cv47_accept_helper tests/cv47_accept_helper.cpp)
  target_link_libraries(cv47_accept_helper PRIVATE sp_core)
  target_compile_options(cv47_accept_helper PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                    -Wconversion -Werror)

  # storage-unit 只保留纯逻辑（unit.cpp）与 HTTP 接入层钩子单测（http_server_unit.cpp）；
  # 分布式引擎单测已按域拆到下面的 engine-<域>-unit 目标（P0-6 结构重构，纯机械搬移）。
  add_executable(storage-unit tests/unit.cpp tests/http_server_unit.cpp)
  target_link_libraries(storage-unit PRIVATE sp_core engine-unit-support)
  target_compile_options(storage-unit PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(storage-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(storage-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(storage-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(storage-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME storage-unit COMMAND storage-unit)
  # 引擎测试根默认隔离到构建目录，避免同机多个 worktree 共用 /tmp/sp-engine-unit；
  # 可用 -DSP_TEST_ENGINE_UNIT_ROOT=<dir> 在配置期覆盖。TIMEOUT 防止死锁吃满 CI。
  set(SP_TEST_ENGINE_UNIT_ROOT "${CMAKE_BINARY_DIR}/engine-unit" CACHE PATH
      "storage-unit 引擎测试根目录")
  set_tests_properties(storage-unit PROPERTIES
    TIMEOUT 1800
    ENVIRONMENT "SP_ENGINE_UNIT_ROOT=${SP_TEST_ENGINE_UNIT_ROOT}")

  # P0-6：引擎单测按域拆成多个 ctest 目标（每个域一个可执行）。每个目标使用**独立的**
  # 测试根目录：同机（含并行 ctest）多个目标/多个 worktree 同时跑时，trash 保留期与读
  # 隔离等用例会互相污染，根目录必须隔离。编译选项与 storage-unit 完全一致。
  set(SP_ENGINE_UNIT_DOMAINS
    core chunk_gc chunk_gc_v2 chunk_meta chunk_replica chunkref
    raft_core raft_snapshot raft_membership
    snapshot snapshot_chunked blob_gc
    admin admin_retention admin_bootstrap admin_queue
    annotation annotation_auth index credential conversion
    command_version assembly service repair inspect workflow lineage
    lineage_query lineage_import lineage_external lineage_adapters lineage_cv46_integration
    active_learning
    ai_config ai_tasks ai_task_input ai_result_validate ai_worker_scope
    ai_worker_credential ai_annotation_provenance ai_project_activation
    lineage_report_blob)
  set(SP_ENGINE_UNIT_TARGETS "")
  foreach(domain ${SP_ENGINE_UNIT_DOMAINS})
    set(engine_unit_target "engine-${domain}-unit")
    add_executable(${engine_unit_target} tests/engine_${domain}_unit.cpp)
    target_link_libraries(${engine_unit_target} PRIVATE sp_core engine-unit-support)
    target_compile_options(${engine_unit_target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                       -Wconversion -Werror)
    if(SP_ENABLE_COVERAGE)
      target_compile_options(${engine_unit_target} PRIVATE ${SP_COVERAGE_FLAGS})
      target_link_options(${engine_unit_target} PRIVATE ${SP_COVERAGE_FLAGS})
    endif()
    if(SP_SANITIZER_FLAGS)
      target_compile_options(${engine_unit_target} PRIVATE ${SP_SANITIZER_FLAGS})
      target_link_options(${engine_unit_target} PRIVATE ${SP_SANITIZER_FLAGS})
    endif()
    add_test(NAME ${engine_unit_target} COMMAND ${engine_unit_target})
    set_tests_properties(${engine_unit_target} PROPERTIES
      TIMEOUT 1800
      ENVIRONMENT "SP_ENGINE_UNIT_ROOT=${CMAKE_BINARY_DIR}/engine-unit-${domain}")
    list(APPEND SP_ENGINE_UNIT_TARGETS ${engine_unit_target})
  endforeach()

  # 血缘核心单测读取 docs/examples/lineage-v1 的规范向量；仓库根在配置期固定。
  target_compile_definitions(engine-lineage-unit PRIVATE SP_REPO_ROOT="${CMAKE_SOURCE_DIR}")
  # 配置契约的跨语言摘要夹具由 C++ 与 Python 共用；仓库根在配置期固定。
  target_compile_definitions(engine-workflow-unit PRIVATE SP_REPO_ROOT="${CMAKE_SOURCE_DIR}")

  # HTTP 接入层边界单测（P3-4 补测）：**黑盒**驱动真实环回 TCP 与自签证书，只经
  # Server::start/run/stop 公开接口，覆盖 storage-unit 里那份钩子版没有的四条边界——
  # 头部超时、响应截止、单 IP 并发上限、TLS 握手失败。两条路径互为独立验证：
  # 钩子版验证行为细节，本目标验证生产路径在真实 socket 上的可观测结果。
  add_executable(http-server-bounds-unit tests/http_server_bounds_unit.cpp)
  target_link_libraries(http-server-bounds-unit PRIVATE sp_core)
  target_compile_options(http-server-bounds-unit PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                  -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(http-server-bounds-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(http-server-bounds-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  add_test(NAME http-server-bounds-unit COMMAND http-server-bounds-unit)
  # 用例含 1 s 级超时预算与慢读客户端，留足余量但仍防止挂死。
  set_tests_properties(http-server-bounds-unit PROPERTIES TIMEOUT 300)

  # API 协议翻译层单测（P0-C）：用 Fake 引擎驱动 EngineGateway 的纯翻译逻辑，覆盖
  # EngineResult -> HTTP 状态码/正文映射、鉴权、二进制正文契约、Range/ETag 头转发、
  # 分页与游标、路径解析。不启动真实引擎、不依赖 RocksDB/Raft/网络/磁盘，快且确定。
  add_executable(api-gateway-unit tests/api_gateway_unit.cpp)
  target_link_libraries(api-gateway-unit PRIVATE sp_core)
  target_compile_options(api-gateway-unit PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                  -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(api-gateway-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(api-gateway-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(api-gateway-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(api-gateway-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME api-gateway-unit COMMAND api-gateway-unit)
  set_tests_properties(api-gateway-unit PROPERTIES TIMEOUT 300)

  # AI 模型目录：URL/响应编解码、密钥回显过滤、路由登记与流式 4 KiB 上限。
  # 不启动引擎、不发起任何外部请求（libcurl 路径不在本用例中执行）。
  add_executable(ai-openai-catalog-unit tests/ai_openai_catalog_unit.cpp)
  target_link_libraries(ai-openai-catalog-unit PRIVATE sp_core)
  target_compile_options(ai-openai-catalog-unit PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                         -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(ai-openai-catalog-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(ai-openai-catalog-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(ai-openai-catalog-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(ai-openai-catalog-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME ai-openai-catalog-unit COMMAND ai-openai-catalog-unit)
  set_tests_properties(ai-openai-catalog-unit PROPERTIES TIMEOUT 120)

  # 专用 AI Worker 凭据的真实 HTTP 认证入口：真实引擎 + 回环 Server，验证仅 Bearer、
  # 封闭路由、Cookie/混合/覆盖拒绝、识别键失败不回退，以及普通会话不变。
  add_executable(api-http-auth-unit tests/api_http_auth_unit.cpp)
  target_link_libraries(api-http-auth-unit PRIVATE sp_core engine-unit-support)
  target_compile_options(api-http-auth-unit PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                     -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(api-http-auth-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(api-http-auth-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(api-http-auth-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(api-http-auth-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME api-http-auth-unit COMMAND api-http-auth-unit)
  set_tests_properties(api-http-auth-unit PROPERTIES
    TIMEOUT 600
    ENVIRONMENT "SP_ENGINE_UNIT_ROOT=${CMAKE_BINARY_DIR}/engine-unit-api_http_auth")

  # 主动学习固定库存选择策略单测：只构造内存中的可信输入，覆盖批次轮转、稳定
  # 排序、同源/隔离/预留、使用 unknown、复用建议与范围不完整；不启动引擎。
  add_executable(active-learning-selection-unit tests/active_learning_selection_unit.cpp)
  target_link_libraries(active-learning-selection-unit PRIVATE sp_core)
  target_compile_options(active-learning-selection-unit PRIVATE -Wall -Wextra -Wpedantic
                                                               -Wshadow -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(active-learning-selection-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(active-learning-selection-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(active-learning-selection-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(active-learning-selection-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME active-learning-selection-unit COMMAND active-learning-selection-unit)
  set_tests_properties(active-learning-selection-unit PROPERTIES TIMEOUT 300)

  # 主动学习反馈纯内存观察器：严格有界 JSON、状态分类、浮点/空值保留与输出投影。
  # 不启动引擎、不读 RocksDB、不访问网络。
  add_executable(active-learning-feedback-unit tests/active_learning_feedback_unit.cpp)
  target_link_libraries(active-learning-feedback-unit PRIVATE sp_core)
  target_compile_options(active-learning-feedback-unit PRIVATE -Wall -Wextra -Wpedantic
                                                              -Wshadow -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(active-learning-feedback-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(active-learning-feedback-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(active-learning-feedback-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(active-learning-feedback-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME active-learning-feedback-unit COMMAND active-learning-feedback-unit)
  set_tests_properties(active-learning-feedback-unit PROPERTIES TIMEOUT 300)

  # 固定证据归一化：以真实摘要夹具验证候选身份、使用闭包、隔离和确认守卫。
  add_executable(active-learning-evidence-unit tests/active_learning_evidence_unit.cpp)
  target_link_libraries(active-learning-evidence-unit PRIVATE sp_core)
  target_compile_options(active-learning-evidence-unit PRIVATE -Wall -Wextra -Wpedantic
                                                               -Wshadow -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(active-learning-evidence-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(active-learning-evidence-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(active-learning-evidence-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(active-learning-evidence-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME active-learning-evidence-unit COMMAND active-learning-evidence-unit)
  set_tests_properties(active-learning-evidence-unit PROPERTIES TIMEOUT 300)

  # 规则和存储原语单测自带夹具，不依赖 engine-unit-support。
  set(SP_PRIMITIVE_UNIT_TARGETS "")
  foreach(primitive_test IN ITEMS
      recollection_rules recollection_evidence recollection_settlement
      engine_lineage_projection engine_lineage_projection_planner
      engine_lineage_report_ownership
      engine_lineage_report_stage engine_lineage_report_publish
      lineage_report_adoption_retire_wiring
      engine_lineage_report_blob_replica
      qc_worker_readiness qc_worker_readiness_store qc_worker_heartbeat_fence)
    string(REPLACE "_" "-" primitive_target "${primitive_test}-unit")
    add_executable(${primitive_target} tests/${primitive_test}_unit.cpp)
    target_link_libraries(${primitive_target} PRIVATE sp_core)
    target_compile_options(${primitive_target} PRIVATE -Wall -Wextra -Wpedantic
                                                       -Wshadow -Wconversion -Werror)
    if(SP_ENABLE_COVERAGE)
      target_compile_options(${primitive_target} PRIVATE ${SP_COVERAGE_FLAGS})
      target_link_options(${primitive_target} PRIVATE ${SP_COVERAGE_FLAGS})
    endif()
    if(SP_SANITIZER_FLAGS)
      target_compile_options(${primitive_target} PRIVATE ${SP_SANITIZER_FLAGS})
      target_link_options(${primitive_target} PRIVATE ${SP_SANITIZER_FLAGS})
    endif()
    add_test(NAME ${primitive_target} COMMAND ${primitive_target})
    list(APPEND SP_PRIMITIVE_UNIT_TARGETS ${primitive_target})
  endforeach()

  # 采集任务归属纯规则/staged store 与执行单报告声明：不启动引擎、不读 Blob，
  # 验证事件身份、predecessor、有界 listing/水位，以及 report-only 的数量与覆盖规则。
  foreach(attribution_test IN ITEMS collection_attribution collection_attribution_store
                                  collection_order_report)
    add_executable(${attribution_test}-unit tests/${attribution_test}_unit.cpp)
    target_link_libraries(${attribution_test}-unit PRIVATE sp_core)
    target_compile_options(${attribution_test}-unit PRIVATE -Wall -Wextra -Wpedantic
                                                           -Wshadow -Wconversion -Werror)
    if(SP_ENABLE_COVERAGE)
      target_compile_options(${attribution_test}-unit PRIVATE ${SP_COVERAGE_FLAGS})
      target_link_options(${attribution_test}-unit PRIVATE ${SP_COVERAGE_FLAGS})
    endif()
    if(SP_SANITIZER_FLAGS)
      target_compile_options(${attribution_test}-unit PRIVATE ${SP_SANITIZER_FLAGS})
      target_link_options(${attribution_test}-unit PRIVATE ${SP_SANITIZER_FLAGS})
    endif()
    add_test(NAME ${attribution_test}-unit COMMAND ${attribution_test}-unit)
    set_tests_properties(${attribution_test}-unit PROPERTIES TIMEOUT 300
      ENVIRONMENT "SP_ENGINE_UNIT_ROOT=${CMAKE_BINARY_DIR}/engine-unit-${attribution_test}")
  endforeach()

  # AI 辅助审核/标注的单次调用持久化原语（Pass-1）：只驱动内存存储缝，不启动引擎、
  # 不读 RocksDB/网络/时钟。覆盖原子创建、单次调用预算、旧 attempt/过期 lease 拒绝与
  # 终态历史/pin 语义。
  add_executable(engine-ai-task-unit tests/engine_ai_task_unit.cpp)
  target_link_libraries(engine-ai-task-unit PRIVATE sp_core)
  target_compile_options(engine-ai-task-unit PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                                       -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(engine-ai-task-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(engine-ai-task-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(engine-ai-task-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(engine-ai-task-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME engine-ai-task-unit COMMAND engine-ai-task-unit)
  set_tests_properties(engine-ai-task-unit PROPERTIES TIMEOUT 300)

  # cv33 生产 AI 激活/专用凭据最小真实烟测：单节点临时引擎，无网络/模型/真实凭据。
  add_executable(engine-ai-production-smoke-unit tests/engine_ai_production_smoke_unit.cpp)
  target_link_libraries(engine-ai-production-smoke-unit PRIVATE sp_core engine-unit-support)
  target_compile_options(engine-ai-production-smoke-unit PRIVATE -Wall -Wextra -Wpedantic
                                                                 -Wshadow -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(engine-ai-production-smoke-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(engine-ai-production-smoke-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(engine-ai-production-smoke-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(engine-ai-production-smoke-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME engine-ai-production-smoke-unit COMMAND engine-ai-production-smoke-unit)
  set_tests_properties(engine-ai-production-smoke-unit PROPERTIES TIMEOUT 300)

  # 日志框架（log4cplus）接线回归：JSON 行字段与级别名、敏感字段脱敏、级别过滤、
  # 审计分流、追加打开与重配置。logConfigure 是进程级全局状态，故单独一个可执行目标
  # 运行，避免与其它单测在同一进程里互相改道日志。
  add_executable(log-unit tests/log_unit.cpp)
  target_link_libraries(log-unit PRIVATE sp_core)
  target_compile_options(log-unit PRIVATE -Wall -Wextra -Wpedantic -Wshadow
                                          -Wconversion -Werror)
  if(SP_ENABLE_COVERAGE)
    target_compile_options(log-unit PRIVATE ${SP_COVERAGE_FLAGS})
    target_link_options(log-unit PRIVATE ${SP_COVERAGE_FLAGS})
  endif()
  if(SP_SANITIZER_FLAGS)
    target_compile_options(log-unit PRIVATE ${SP_SANITIZER_FLAGS})
    target_link_options(log-unit PRIVATE ${SP_SANITIZER_FLAGS})
  endif()
  add_test(NAME log-unit COMMAND log-unit)
  set_tests_properties(log-unit PROPERTIES TIMEOUT 120)

  # 覆盖率报告（仅在 SP_ENABLE_COVERAGE=ON 时有意义）：先跑 ctest 攒出 .gcda，
  # 再生成 XML/HTML/文本三份报告。口径固定为「只统计 src/ 与 include/ 下被插桩的
  # 翻译单元，排除 third_party/ 与构建期生成代码（proto-gen/）」——与
  # docs/release-acceptance.md 的「覆盖率基线（首轮与第二轮）」一节一致。首轮只发布
  # 基线，不设阈值。
  find_program(SP_GCOVR_EXECUTABLE gcovr)
  if(SP_ENABLE_COVERAGE)
    if(SP_GCOVR_EXECUTABLE)
      add_custom_target(coverage
        # --html-details 不会自建输出目录：先建好 coverage-html/，再写 index.html。
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/coverage-html
        # gcc 13 的 gcov 在极少数分支上会输出负命中数（gcc bug 68080），会让 gcovr
        # 直接中止；按 gcovr 建议忽略该解析错误并保留告警，其余解析错误仍然失败。
        COMMAND ${SP_GCOVR_EXECUTABLE}
                --gcov-ignore-parse-errors negative_hits.warn_once_per_file
                --root ${CMAKE_SOURCE_DIR}
                --filter "${CMAKE_SOURCE_DIR}/(src|include)/"
                --exclude "${CMAKE_SOURCE_DIR}/third_party/"
                --exclude "${CMAKE_BINARY_DIR}/proto-gen/"
                --xml ${CMAKE_BINARY_DIR}/coverage.xml
                --html-details ${CMAKE_BINARY_DIR}/coverage-html/index.html
                --txt ${CMAKE_BINARY_DIR}/coverage.txt
                ${CMAKE_BINARY_DIR}
        DEPENDS storage-unit http-server-bounds-unit api-gateway-unit
                active-learning-selection-unit active-learning-feedback-unit active-learning-evidence-unit
                ${SP_PRIMITIVE_UNIT_TARGETS} ${SP_ENGINE_UNIT_TARGETS}
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        COMMENT "生成覆盖率报告（行/分支；仅 src/，排除 third_party 与生成的 proto）")
    else()
      message(STATUS "覆盖率：未找到 gcovr，coverage 目标不可用（pip install gcovr）")
    endif()
  endif()
endif()
