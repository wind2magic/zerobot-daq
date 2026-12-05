# sp_client Python SDK

分布式存储平台的 Python 客户端。公开能力、路径与状态码以 [docs/api.md](../../docs/api.md)
与服务端一致；本文件记录调用方必须知道的语义边界与本地状态安全约束。

## 认证

- `login(username, password)` 取得程序会话并写入内存令牌；密码只用于本次请求，不落盘。
- `login`/`logout` **不做通用重试**：连接失败、429、503 都只发一次，避免凭据请求被退避
  放大成多次认证。
- `logout()` 无论服务端结果如何都清除本地凭据与 transport Token：401（会话已失效）视为
  登出完成而不抛错；网络/5xx 仍向调用方传播，但本地同样已清除。
- 登录失败不保存新会话，也不在本地状态或重试配置里留下口令。

## 上传与续传

- `upload_file(path, b_resume=True)` 复用本地恢复记录（服务地址、项目、令牌指纹、文件
  size/mtime/sha256 全一致才复用）；记录不含明文令牌。
- `upload_files(paths, opt_idempotency_key=...)` 按**文件序号**派生各文件的幂等键；输入
  列表的顺序与内容即批次身份，重放同一批次必须保持相同顺序与内容，改变列表要用新的 base。
  派生键超过 128 字符时改为固定长度 `sp-upload-<sha256>`（不截断）；未超限时保持
  `base-index` 旧格式以保留既有重放。
- `resume_upload(opt_upload_id=..., opt_path=...)`：显式 `opt_upload_id` 优先，按 path 命中
  的旧记录若指向别的会话会被丢弃且不写回。
- 会话被服务端回收（`410 upload_expired` **或** `404 not_found`）时**默认向调用方传播，
  不隐式新建**；只有显式 `b_restart_on_expired=True` 才重建：重建前核验本地文件与恢复记录
  一致（不一致即失败，不跨文件/项目重建），重建使用**新的随机幂等键**。
- 真实服务的现场边界（`python/tests/test_sp_client_resume_live.py` 实测）：**到期回收返回
  410 `upload_expired`**——后台扫描只把会话置 `EXPIRED`、不删除会话记录，因此同一个
  `upload_id` 反复查询恒为 410；`404 not_found` 只表示"该键从未存在 / 不属于本项目键空间"
  （随机 ID 或另一个项目的会话）。墙钟上 `expires_at` 已过但扫描尚未跑到时，服务端仍返回
  200 并接受分片与完成——**到期拒绝来自扫描，不是客户端按 `expires_at` 自行判定**。
- 重建**不复用**已回收会话用过的幂等键：显式传入的 `opt_idempotency_key` 若恰好等于本地
  恢复记录里那个键，也会被换成新随机键（否则命中旧会话的创建缓存、回放已 `EXPIRED` 的
  `upload_id`，分片得到 409 `invalid_state`，opt-in 形同无效）。重建后的新键在后续续传里
  被复用，重复调用不会产生第二个新键。

## 错误分类与重试（含装配进行中）

- 允许自动重试的**状态**只有网络错误与 429/502/503/504（指数退避 + 抖动，优先遵守
  `Retry-After`）。
- **状态可重试区间里的终态例外是 503 `node_not_member`**（映射为
  `SpNodeNotMemberError`）：本节点已被移出集群成员，不再接受该请求（docs/api.md
  「被移除节点」）。被移除的节点不会自愈，重试恒得到同一答复，所以它**不可重试**、
  **不消耗重试预算**（同一请求只发一次），必须由运维把节点重新加入集群或下线摘流量。
  该码优先于状态选型：即使服务端用别的状态返回同一业务码，也按此终态处理；其它 503
  （`database_unavailable` 等）仍照常重试。
- **唯一允许自动重试的 409 是 `assembly_in_progress`**（映射为
  `SpAssemblyInProgressError`）：装配由服务端另一代装配者持有有效租约时，稍后会收尾或
  被接管，客户端退避重试是正确做法。但它**带截止时间**（默认 30 秒）：累计耗时达到截止
  时间后仍不成功就按原异常上抛，由调用方决定继续等待还是重新读取会话状态，避免在一个
  永远收不尾的会话上无限重试。
- 其它 409（`part_conflict` / `version_conflict` / `idempotency_conflict` /
  `invalid_state` / `assembly_epoch_mismatch` / `assembly_lease_expired`）是业务冲突，
  **不重试**：必须先读取服务端当前状态再决定动作。
- `401` 交给会话刷新（R04 的 token provider / refresher），不在重试层做认证重放。
- `410 upload_expired` 是**终态**：同一个 `upload_id` 反复查询恒为 410，不得重试；需要
  继续上传时按上面的重建规则新建会话。
- 整文件校验失败（`422 checksum_mismatch`）后服务端会结束该会话（后续为 410），因此
  重试同一 `upload_id` 不会"再算一遍"：应重建会话并重新上传。

## 下载

- `download_blob` 先写 `<dest>.partial`，用 Range + If-Range 续传；服务端返回 200 时重置
  临时文件，绝不追加旧内容。续传前以**实际 partial 长度**重算本地 SHA，不依赖状态文件里
  的乐观长度。
- 流式读取中途断连/超时包装为可重试的 `SpTransportError`（保留 `__cause__`），已写前缀是
  合法断点；响应在 context 中关闭。本地写失败或最终校验失败是 `SpLocalChecksumError`，
  不伪装成网络错误；校验失败丢弃断点，不留坏数据。
- 目标已存在且内容不同默认报错，覆盖需显式 `b_overwrite=True`。

## 并发与会话

- 未注入自定义 `requests.Session` 时，**每个线程持有自己的 Session**（独立连接池与 cookie
  jar），并发上传彼此隔离、不被另一线程关闭；线程内顺序复用连接，常规上传仍并行。
- 注入自定义 Session 时保持该 Session 可用，但本客户端的网络调用被**串行化**（不复制未知
  adapter），流式响应持锁到关闭。

## 本地状态安全（Linux）

- 状态目录与 `.sp_client/tmp` 断点目录逐层以 `O_DIRECTORY|O_NOFOLLOW` 打开，所有读、写、
  replace、unlink 都相对**受管目录句柄**完成；父目录或叶文件被预置为符号链接时抛
  `SpLocalPathError`，不沿链接覆盖目录外文件。
- 状态目录创建为 `0700`，并核验属当前账号且无其他账号写权限；不安全共享目录拒绝使用。
- JSON 恢复文件随机名 `O_CREAT|O_EXCL|O_NOFOLLOW`、**创建时即 0600**，写入/fsync 后相对
  同一句柄 replace 并 fsync 父目录，未提交的临时名在 `finally` 删除。
- 断点文件拒绝符号链接与多链接（hardlink）。
- **平台边界**：不支持 `O_DIRECTORY`/`O_NOFOLLOW` 的平台无法提供同等 race 防护，恢复状态
  写入会抛 `SpLocalPathError`；普通可信目录下仍可使用下载能力，但 SDK 不宣称这些平台上
  有相同的原子防护，也不因此自动关闭安全校验。
- 默认状态目录为 `~/.cache/sp_client`（可用 `SP_CLIENT_STATE_DIR` 覆盖）。
