# 代码规范：命名约定（匈牙利命名法）

本仓库统一使用匈牙利命名法：标识符前缀声明其类型或种类。规范适用于 C++ 主服务、
Python SDK 与运维工具；SQL 标识符沿用 snake_case（数据库对象名不参与本约定）。

## 前缀表

| 前缀 | 含义 | 示例 |
| --- | --- | --- |
| `b` | bool | `bKeepAlive` |
| `c` | char（单字符） | `cDigit` |
| `by` | unsigned char / 字节 | `byValue` |
| `n` | int / int32_t / 计数 / 索引 / 元素个数 | `nRows`、`nPartNumber` |
| `u` | unsigned int | `uFlags` |
| `u64` | uint64_t / 无符号 64 位 | `u64Size` |
| `i64` | int64_t | `i64Delta` |
| `d` | double | `dFreeRatio` |
| `f` | float | `fRatio` |
| `sz` | `const char*` / C 字符串 | `szName` |
| `str` | `std::string` | `strDsn` |
| `path` | `std::filesystem::path` | `pathRoot` |
| `v` | `std::vector` / 顺序容器 | `vSegments` |
| `map` | `std::map` / `std::multimap` / 关联容器 | `mapParams` |
| `set` | `std::set` | `setApplied` |
| `opt` | `std::optional` | `optValue` |
| `p` | 裸指针 | `pResult` |
| `pp` | 二级指针 | `ppOut` |
| `fn` | `std::function` / 可调用对象 | `fnHandler` |
|  `h` | 句柄（fd、socket、`SSL*`、`FILE*`） | `hListenFd` |
| `e` | 枚举值 | `eLevel` |
| `tp` | 时间点 / 时间值 | `tpDeadline` |
| `js` | JSON 值（nlohmann） | `jsManifest` |
| `ctx` | 上下文对象 | `ctxRequest` |
| `sp` | `std::shared_ptr` | `spFile` |
| `up` | `std::unique_ptr` | `upTransport` |
| `arr` | 定长数组 | `arrChunk` |
| `mtx` | 互斥量 | `mtxPool` |
| `cv` | 条件变量 | `cvIdle` |
| `lk` | 锁对象（lock_guard / unique_lock） | `lkGuard` |
| `res` | 数据库结果或类似的结果对象 | `resQuery` |
| `iter` | 迭代器 | `iterEntry` |

## 复合前缀

- 成员变量：`m_` + 类型前缀 + 名称，例如 `m_strDsn`、`m_nPoolSize`、`m_bStopping`、`m_upTls`。
- 静态成员 / 文件级静态量：`s_` + 类型前缀，例如 `s_bInitialized`。
- 全局量：`g_` + 类型前缀，例如 `g_mtxLog`。
- 常量：`k` + PascalCase（本规范对常量的固定写法），例如 `kMaxHeadBytes`。
- 枚举成员：`k` + PascalCase，例如 `BodyMode::kBuffered`。
- 类型名（class / struct / enum / using）：PascalCase，不加类型前缀。
- 函数与方法：lowerCamelCase，动词开头，不加类型前缀；参数与返回值命名照常使用前缀。

## Python 与 SQL

- Python 变量、参数、成员使用相同前缀，后接 snake_case：`str_url`、`n_retries`、`b_verify`、
  `v_parts`、`opt_cursor`、`m_str_token`（实例属性）。
- Python 类名 PascalCase，函数与方法 snake_case，与 C++ 保持一致的可读性。
- Python/TypeScript 的函数内部局部变量允许使用语义清楚的普通名称；模块级变量、
  导出数据、参数与实例属性仍使用前缀。本规则不要求批量重命名既有标识符，C++ 约定不变。
- SQL 表、列、索引沿用 snake_case（`package_entries`、`blob_id`），不添加类型前缀。

## 其他约定

- 不改变已有类型名、函数名与接口形状，只让变量、参数、成员遵循前缀约定。
- 代码注释说明约束与原因，不描述实现步骤；格式与语气见 `docs/comment-style.md`
  （Doxygen / PEP 257 / JSDoc，生产代码适用）。
- 编译器警告视为缺陷：`-Wall -Wextra -Wpedantic -Wshadow -Wconversion` 下保持无警告。

## 变更记录

- 2026-10-21：放宽 Python/TypeScript 函数内局部变量前缀；新增源码注释不得加入
  历史评审编号，CI 按 diff 检查。历史注释只随对应主题就地清理。
