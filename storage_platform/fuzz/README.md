# fuzz / 畸形输入 harness（后端 P0）

后端解析面的 fuzz/畸形输入测试程序。**生产源码一行不改**：每个目标只调用
`src/common/`、`src/http/request.cpp` 已有的公开函数。

本机只有 `g++ 13.3`（没有 clang/libFuzzer），所以交付分两层，同一份目标代码：

1. **默认、可真实运行**：`sp-fuzz-harness` —— 确定性 corpus + 变异驱动，自带
   `-fsanitize=address,undefined`（`SP_FUZZ_SANITIZE=ON`，默认开）。
2. **面向未来**：`fuzz/fuzz_targets.cpp` 保留
   `extern "C" int LLVMFuzzerTestOneInput(const uint8_t *, size_t)`；
   有 clang 时链接 `fuzz/fuzz_targets.cpp + fuzz/fuzz_refs.cpp`（**不含**
   `fuzz_driver.cpp`，它提供 `main`）即可直接接 libFuzzer：

   ```bash
   clang++ -std=c++20 -g -O1 -fsanitize=fuzzer,address,undefined \
     -I src -I third_party \
     fuzz/fuzz_targets.cpp fuzz/fuzz_refs.cpp \
     src/common/error.cpp src/common/crypto.cpp src/common/textutil.cpp \
     src/common/pathcheck.cpp src/common/jsonutil.cpp src/common/annotation.cpp \
     src/common/range.cpp src/http/request.cpp \
     -lssl -lcrypto -licuuc -o sp-fuzz-libfuzzer
   SP_FUZZ_TARGET=http_head ./sp-fuzz-libfuzzer fuzz/corpus/http_head
   ```

## 构建与运行

```bash
export PKG_CONFIG_PATH=$HOME/opt/rocksdb-8.9/lib/pkgconfig
cmake -S . -B build-fuzz -DSP_ENABLE_FUZZ_HARNESS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSP_ARGON2_LIBRARY=$HOME/opt/argon2/lib/libargon2.a \
  -DSP_ARGON2_HEADER=$HOME/opt/argon2/include/argon2.h
cmake --build build-fuzz --target sp-fuzz-harness -j4      # 只构建 harness（秒级）
python3 scripts/run_fuzz_harness.py --binary build-fuzz/sp-fuzz-harness --seconds 20
# 或者：cmake --build build-fuzz --target fuzz-run
```

`SP_ENABLE_FUZZ_HARNESS` 默认 **OFF**：不配置就不产生任何目标，默认构建与 ctest
完全不变；harness 也**不注册** ctest 用例（fuzz 不属于默认测试集合）。

`SP_FUZZ_SANITIZE=OFF` 可关掉自带的 ASan/UBSan（与 `SP_ENABLE_TSAN=ON` 互斥）。
`build-fuzz` 已被 `.gitignore` 的 `build-*/` 覆盖。

## 覆盖目标

| 目标 | 生产接缝 | 检查内容 |
|---|---|---|
| `http_head` | `http/request.h`: `parseRequestHead` / `decodeApiPath` / `percentDecode` / `queryParams` / `queryValue` / `cookieValue` / `cookieCount` / `joinedHeader` | 请求行/版本/方法 token、路径解码（`%2F`/`%5C`/`.`/`..`）、头名 token 与小写化、头值控制字符、`Transfer-Encoding` 必拒、重复冲突 `Content-Length` 必拒、`Content-Length` 与 `m_bHasBody`/`m_u64ContentLength`、查询串逐项比对、Cookie 切分 |
| `http_range` | `common/range.h`: `parseRange` / `planBlobResponse` / `etagMatches` | `bytes=start-end/start-/-suffix`、多区间/零字节/溢出/反向区间必拒、416 与 `Content-Range: bytes */size`、部分范围不越界、`planBlobResponse` 与 `parseRange` 接受性一致、304 优先级、If-Range 弱校验 |
| `manifest_path` | `common/pathcheck.h`: `validateManifestPath` / `validateManifestPathSet` / `validateId` / `validateHash` / `validateIdempotencyKey` / `isValidRequestId` / `isHttpSpillFileName` / `validateText` / `parseUint64` / `parsePositiveUint64` / `isValidUtf8` | 路径穿越/绝对路径/空段/反斜杠/冒号/控制字符/非法 UTF-8/超长、集合重复与前缀冲突、定长十六进制 ID/哈希、十进制溢出边界、两套 UTF-8 实现互相核对、`utf8ScalarCount` 与字节结构一致 |
| `manifest_json` | `common/jsonutil.h` + `common/annotation.h` | 严格解析（重复键/非法 UTF-8/尾部垃圾）、`dump`/`canonical` 幂等、`jsonDigest` 形状、`checkFields`/`requireString`/`requireUint64` 白名单与类型、entry `path`/`blob_id` 校验、`detectLeRobotV3DatasetRoot` 自洽、`rawMappingDigest` 确定性、`annotationRequiredEntryCount` 公式 |
| `annotation_json` | `common/annotation.h` | JSONL 解析与序列化往返（首行 episode、事件数、二次序列化字节一致）、`validateAnnotationEvents`（kind/时间窗/ID 唯一/attrs 白名单/note 上限）、`validateAnnotationEpisode`、`validateAnnotationReview`（服务端字段必拒、ADJUST 必须带 adjust_basis）、`validateAnnotationLabels`、`annotationJsonlPath` / `annotationPathPrefixV2` / `isAnnotationFailureReason` |

判定口径：坏输入只允许以 `sp::Error`（HTTP 语义错误）或 `nlohmann::json` 的
解析/类型异常结束；**其它异常类型、越界、UB、单条输入超过 2 秒**都记违约。
`nlohmann` 异常的次数会单独打印为 `NOTE`（它是类型不符时的库异常，不是内存安全
问题；报告里给出首例，作为“校验层可以更严格”的线索）。

2026-10-26 修复后，parseAnnotationJsonl、detectLeRobotV3DatasetRoot、rawMappingDigest、
annotationRequiredEntryCount 的调用启用严格异常边界：nlohmann 异常直接判定 FAIL，
不能再只打印 NOTE。合法 JSON 但非对象的 JSONL 行、role/path/blob_id 非字符串条目均有
固定 corpus；manifest_json 的主判定仍为“合法 JSON”，业务形状拒绝由子调用检查。

## corpus 约定

- `fuzz/corpus/<目标名>/` 下每个文件是一条输入，按文件名排序加载。
- 文件名前缀表达**主判定期望**（防止 harness 空转）：
  - `ok__*` —— 目标主判定必须**接受**（合法 seed 被拒 = 回归）；
  - `bad__*` —— 目标主判定必须**拒绝**（畸形 seed 被接受 = 校验失效）；
  - 其它（如 `ev__*`）—— 只要求不崩/不违约，不做接受性断言。
- 主判定：`http_head` = 头部完整且非 400；`http_range` = `parseRange` 接受；
  `manifest_path` = 第一行通过 `validateManifestPath`；`manifest_json` =
  `parseJsonStrict` 接受；`annotation_json` = `parseAnnotationJsonl` 接受。
- 多参数目标用 `0x1F`（Unit Separator）分帧：
  `http_range` = `size ␟ Range ␟ If-None-Match ␟ If-Range ␟ ETag ␟ ignoreRange`；
  `annotation_json` = `duration_us ␟ JSON(ctx) ␟ limits_seed`，其中 `JSON(ctx)` 可以是
  事件数组，或 `{"events":…,"episode":…,"review":…,"labels":…}`。

## 确定性驱动

`sp-fuzz-harness` 先用固定 corpus 跑一遍，再做**确定性**变异（`std::mt19937_64` +
固定 seed，16 类变异：位翻转/字节改写/插入有趣 token/删段/复制段/截断/拼接其它
seed/控制字节/高位字节/超长重复/分帧符/换行/大小写/清零）。同一 `--seed` 在同一
平台上得到同一变异序列，失败会打印 `mutation #N (seed=…, base=文件名)` 便于复现。

```bash
build-fuzz/sp-fuzz-harness --list-targets
build-fuzz/sp-fuzz-harness --target http_head --iterations 50000
build-fuzz/sp-fuzz-harness --all --seconds 20 --iterations 20000
build-fuzz/sp-fuzz-harness --all --seeds-only --verbose    # 只跑固定 corpus
```

退出码：`0` 通过、`1` 违约、`2` 用法错误、`3` corpus 缺失。

## 新增目标

1. 在 `fuzz/fuzz_targets.cpp` 写 `void RunXxx(std::string_view, RunResult &)`，
   用 `TryRun` / `TryCallError` / `TryCallValue` / `MustReject` 调用生产接缝；
2. 在 `TargetTable()` 里注册（名字即 corpus 子目录名）；
3. 需要“独立第二次实现”的语义放到 `fuzz/fuzz_refs.cpp`，做双向核对；
4. 在 `fuzz/corpus/<名字>/` 放 `ok__*` / `bad__*` / 其它 seed。
