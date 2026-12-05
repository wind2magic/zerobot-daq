# 采集数据存储平台 Web UI

React + TypeScript 浏览器客户端，独立于 C++ 后端构建。提供数据包检索、不可变版本、
浏览器上传下载、转换中心、标注、QC 与人工审核。浏览器传输的项目绑定与边界见
[Web 会话设计 §4.5/§6.4](../docs/ui-username-password-auth-design.md)。

## 运行与构建

```bash
cd web
npm ci
npm run dev        # Vite 代理 /v1、/health，SP_API_ORIGIN 指定后端地址
npm run build      # tsc 严格检查 + Vite，产物 dist/ 不入库
npm test           # 契约测试：并行运行器（scripts/run_web_tests.mjs），聚合退出码与失败清单
npm run test:transfers:browser  # 真实 Chromium、WASM Worker 与磁盘句柄，API 使用契约桩
npm run test:annotation:browser # 真实 Chromium：页面守卫、导航事务、盲审“未确定”、审核幂等键
npm run test:conversions:browser # 真实 Chromium：新任务立即显示、跨页状态刷新、成功文件与失败详情
npm run test:batch5:a11y        # 真实 Chromium：键盘/焦点/抽屉、三页 h1、登录错误 role=alert、侧栏入口
npm run test:reduced-motion     # 真实 Chromium：reduced-motion 下关键元素的**计算样式**（含 no-preference 对照页）
npm run test:timeline:browser   # 真实 Chromium：EventTimeline 拖拽的 transform 定位与按帧合并（夹具页，无需后端）
npm run test:bundle             # bundle 体积预算：入口 chunk ≤300KB 未压缩字节（需先 npm run build）
npm run test:longtask:browser   # P0-4 长任务基线：9 路相机播放 10s，超 5 个 longtask 非零退出
                                # （无头基线波动大时可加 --record-only 只记录；CI 现以 --record-only 记录）
npm run test:large-lists:browser # 万集队列/万条清单：首屏 <1s、审核台 DOM <2000；行为失败仍非零退出
npm run test:real-backend:browser # 真实 storage-server + Vite + Chromium，无业务 API 桩
npm run test:folder-resume:browser # 逐文件完成持久化、批次失败仅重试失败文件、不匹配拒绝
npm run test:network-faults:browser # 401/403/503/离线/abort/双击写计数
npm run test:a11y-audit           # 自动可访问性审计（无 axe 依赖，--self-test 自检）
npm run test:visual-layout        # 4 页 × 4 宽度的 JSON 布局基线（--update 重录）
npm run test:cross-browser        # Chromium/Firefox+移动实跑；WebKit 缺失明确 SKIP
npm run test:components:browser   # CreatePackage/Transfers/Users/PackageDetail 真实 DOM
npm run test:perf-memory:browser  # 首屏/DOM/heap 门禁（--record-only 只记录）
npm run test:real-annotation:browser # 真实标注闭环：claim→draft→submit→review→刷新读回
npm run test:visual-pixels        # 亮/暗主题 × 4 宽度像素基线（--update 重录）
npm run test:real-conversions:browser # 真实 Worker 转换：浏览器创建→Worker 完成→产物下载
npm run test:schema-contract      # docs/api.md ↔ handlers.cpp 路由/字段/错误码契约
npm run test:upgrade-matrix       # 升级矩阵编排器单测（真实组合需 --release-dir）
npm run test:gap                  # 串行跑完上述新增前后端测试
```

浏览器测试首次运行前安装 `node node_modules/playwright-core/cli.js install chromium-headless-shell`。
跨浏览器测试需要时可加装 `firefox`；WebKit 还依赖 GTK4/GStreamer 系统库，
`smoke_cross_browser.mjs` 会明确报告缺失，`--require` 可把缺失变成失败。本轮三种浏览器
已在安装依赖后实跑；验收证据保存在历史工作区，不属于当前仓库。
新增缺口的覆盖矩阵、实测结果与未覆盖边界见 [缺口补强程序](../docs/backend-regression-tests.md#缺口补强程序)。
生产部署将 `dist/` 放到 Web 服务器，并同源反代 `/v1`、`/health`。配置样例见
`deploy/nginx-storage.conf.sample`。目录和保存文件选择器要求 HTTPS 或 localhost；
Windows Chrome/Edge 为完整传输能力的使用基线。

### 构建产物与代码分割

`vite.config.ts` 的 `manualChunks` 把 `react`/`react-dom`/`scheduler` 单独成 `vendor-react`
chunk；标注工作台、审核队列、抽检报表与传输页在 `src/App.tsx` 里走 `React.lazy` +
`Suspense`，各自成 chunk，只在路由命中时拉取（传输页带文件夹作业恢复与上传编排，
必须留在入口之外）。首屏入口只剩应用外壳与列表/详情页，
`node test_code_splitting.mjs`（已并入 `npm test`）断言：三条重页面路由是动态 import、不存在同名
静态 import、`manualChunks` 真正接在 `build.rollupOptions.output` 上；`dist/` 存在时再断言
入口 ≤120 KiB（未压缩）且产物 JS chunk ≥4。`npm run test:bundle` 的 300 KiB 是硬上限，
120 KiB 是 P1-10 的首屏目标。

时间轴（`src/annotation/EventTimeline.tsx`）的事件块、拖拽预览带、刻度与网格竖线只由
`transform: translateX(...)` 定位（`left` 固定 0），pointermove 经 `requestAnimationFrame`
按帧合并——同一帧内多次移动只执行最后一条，`pointerup` 前冲刷、卸载时取消；指针捕获挂在
轨道容器而不是事件块（拖动中事件块会被 React 重排，挂在事件块上会丢捕获、手势卡住）。静态形状由
`test_timeline_transform.mjs`（并入 `npm test`）钉住；运行时的计算样式、帧内提交数与
"拖拽期间不读 `getBoundingClientRect`" 由 `smoke_timeline_transform.mjs` 在真实 Chromium
里断言（夹具页 `test_fixtures/timeline_harness.html`，只挂载组件、不需要后端桩）。

审核队列在宽屏按固定行高虚拟化，最多挂载 24 行；≤640px 时补充信息会换行，
改为展示服务端当前页（最多 200 集），保证末项可滚动访问。切换断点会重置滚动位置。
审核操作列为按钮预留宽度；时间轴卡片与轨道容器在工作台高度预算内收缩，保持
最小 96px 轨道区域，24 条重叠轨道下最后一项可通过键盘聚焦并完整显示。

布局基线的局部 `--update --scenario/--width` 只合并所选状态，完整重录才替换全部状态。
结构断言失败时禁止写入基线；当前验收覆盖 16 个布局状态与 32 个双主题像素状态。

### 契约测试运行器与覆盖率（P2-12）

`npm test` 由 [`scripts/run_web_tests.mjs`](../scripts/run_web_tests.mjs) 执行：自动发现
`web/test_*.mjs`，按文件并发（默认 `min(CPU, 6)` 个 worker），聚合退出码——任一文件
失败/超时/无法启动即非零退出并列出失败清单；默认只回放失败文件的输出，`--verbose`
回放全部。测试文件仍是普通 ESM 脚本（`node test_client.mjs` 可单独运行），换运行器
没有改动任何既有契约脚本的断言。

契约测试直接调用项目安装的 TypeScript 编译器，不通过 `npx` 解析或下载工具。
Linux/macOS 上每个文件使用独立进程组；超时向整组发送 SIGKILL，并关闭继承的输出管道，
即使子进程仍等待内核回收也会按失败结算。真实后端与标注浏览器 smoke 的超时、
SIGINT/SIGTERM 和异步清理同样保留非零退出码，只有完整业务检查成功才退出 0。

```bash
npm test                                    # 并行，聚合结果与失败清单
node ../scripts/run_web_tests.mjs --jobs 1  # 串行（排查并发相关问题时）
node ../scripts/run_web_tests.mjs --watch   # 源码/测试变化后重跑（Linux 用 mtime 轮询）
node ../scripts/run_web_tests.mjs --list    # 列出将运行的文件
```

本机口径（2026-10-21，12 CPU，20 个文件）：同一运行器 `--jobs 1` 串行 16.2s → 默认 6 个
worker 7.6s（冷缓存时 11.1s）。wall time 的下界是最长单文件
（`test_batch5_annotation_behavior.mjs` 6.8s），再加 worker 不会更快。

**覆盖率：本轮未做（评估结论如实登记，不输出伪造数字）**。三个备选方案的成本：

1. `node --test --experimental-test-coverage`（Node ≥20）：只统计 `node:test` 用例。
   20 个既有脚本是普通 ESM 程序，迁移要改每个文件的骨架；且它们多数是**读取源码文本**
   做静态断言、根本不执行 `src/`，覆盖率会接近 0 并产生误导。
2. vitest + `@vitest/coverage-v8` + jsdom + `@testing-library/react`：需新增约 4 个
   devDependency；本环境离线、`npm install` 不可用，且要把静态契约改写为渲染断言，
   估 1–2 周，超出本轮范围。
3. `NODE_V8_COVERAGE` 原始 JSON：能覆盖 `test_transfers.mjs` 等真正 import 打包产物的
   用例，但需要 esbuild `--sourcemap` + `--enable-source-maps` + 自写 offset→行映射
   （约 150–250 行），对静态断言类用例仍是 0——只覆盖一个子集，容易把"没被执行"误读成
   "无需覆盖"。

结论：本轮不做。要让覆盖率有意义，需要先引入浏览器级测试环境、把行为断言从"读源码"
迁到"渲染 + 交互"，再设置阈值进 CI。运行器每次在聚合结果后打印这一结论（而不是数字）。

## 文件传输

上传记录来自服务端 `GET /v1/uploads`（见「新建数据包」一节），传输页不再把已完成作业
留在浏览器内存；`npm run build` 与真实 Chromium 已覆盖“上传 → 刷新 → 记录仍在”。

传输页只接受**文件夹**（单击选择，或一次拖入多个文件夹），不接受散文件上传。
文件按 20 个一批分窗入队（避开 100 个活动作业上限），全部上传完成后进入**发布前确认**：
核对文件数/大小，填写设备、任务、采集时间，再显式发布一个数据包；不会静默自动建包。
文件夹作业从选择那一刻起写入 localStorage：文件相对路径/大小/修改时间、已拿到的 `upload_id/blob_id`、四步幂等键与元数据。刷新后必须重新选择同一文件夹，核对路径/大小/修改时间一致才继续；已进入发布阶段的作业不需要重选。
存储写入失败时，文件夹区域显示独立的恢复降级提示，不随上传进度清除；上传继续，
后续作业快照成功写入后提示消失。页面挂载时用独立探针检测存储写入能力，因此永久配额
失败即使刷新后没有作业信封，也会明确说明无法恢复，并给出手工组包路径。

数据包详情页提供单文件与整包下载。队列跨页面保留，每个浏览器最多执行两个作业，
每作业一个在途数据请求。

- 上传按服务端返回的 `part_size`（默认 64 MiB）发送；全文件与分片 SHA-256 在 Web Worker
  中增量计算，不把整文件载入内存。新服务端先读 GET /v1/uploads/options，Worker 单次
  扫描源文件同时输出 whole/part SHA；旧端点404或会话分片配置不同会回退到既有路径。
  刷新、中断后重新选择相同文件可继续上传，恢复时查询
  上传会话：**已上传分片只核对长度，不再重读重算摘要**（整文件摘要已把本地文件与会话
  绑定），过期会话重新创建。文件夹上传完成后进入发布前确认，不会自动建包；
  散文件的 Blob 仍可在「新建数据包」页手动组装。一次选择多个文件夹时，当前文件夹
  完成发布后才会开始下一个；刷新后每次重选当前文件夹即可。
- 选择下载目录后，使用连续 Range GET，按 8 MiB 独立保存到 `.sp-transfer-*` 临时目录。
  重新选择同一目录并发起同一下载，可复用已完成分段。完整摘要通过后才提交最终文件。
  临时分段与最终文件需要约两倍文件大小的空闲磁盘；成功后清理分段。
- 整包下载按 Manifest 路径保留目录，放入 `<package_id>-v<version>` 子目录；同内容的既有文件
  校验后跳过，不覆盖不同内容的文件。拒绝路径穿越、Windows 保留名和大小写路径冲突。
  最终写入请求浏览器排他锁；取得句柄后检查文件内容，关闭前复核文件身份、大小与修改时刻。
  失败仅中止临时写入流，保留目标路径，避免误删期间出现的同名文件。请使用专用下载目录，
  下载期间避免在其它程序中编辑该目录：File System Access API 没有面向系统外部写入者的
  原子“不覆盖安装”接口，旧浏览器也可能忽略 `mode: exclusive`。
- 未选择目录时，支持保存文件选择器的浏览器可以直接流式写单文件（重试从头开始）。
  其它浏览器采用校验后的普通下载，单文件上限 **64 MiB**；整包和大文件需要支持目录访问的浏览器。
- 关闭网页或账号退出会中断传输；页面内导航与切换项目不会改变已提交作业的项目。
  任务状态只保留在当前页面会话。刷新前会把在途作业写入 `sessionStorage` 中断快照：
  传输页显示“上次刷新中断了 N 个传输”，首页显示“上次中断 N”，确认后清除；
  不会把已断开的作业伪装成仍在传输。上传恢复信息与目录临时分段保留以便再次发起恢复。
- 队列支持暂停/继续；暂停保留作业和恢复信息，继续等待旧执行清理完成后再启动。
  取消后立即重试也不会与旧执行重叠。保存文件句柄不会跨浏览器重启持久保存；直接写单文件
  的下载继续可能从头开始，分段目录下载可复用完整片段。

## 新建数据包

上传只产生 Blob，**上传不会自动创建数据包**（见上文）。浏览器侧的组装入口是
`#/packages/new`（数据包页与传输页都有链接）：勾选已完成的[上传记录](#文件传输)，
确认清单路径（默认 `raw/<文件名>`，可改）与角色（`raw`/`auxiliary`/`annotation`，
发布要求至少一个 `raw`），填写设备/任务/采集时间/标签后发布。

- 发布按 `docs/api.md` 走四步：`POST /v1/packages` → `POST …/versions`
  （`expected_parent_version=0`）→ `PUT …/manifest` → `POST …/publish`。
- 一次提交复用同一组幂等键（`web-pkg-*`/`web-ver-*`/`web-pub-*`），失败重试不会重复建包；
  “再建一个数据包”才换键。清单 PUT 是整份替换，发布后清单不可改。
  发布响应丢失后重试，若清单 PUT 返回 409 `invalid_state`，读取实际版本；只有状态为
  PUBLISHED、摘要非空且完整清单一致（忽略 JSON 对象键顺序）才确认成功，其余冲突继续报错。
- 客户端先做与服务端同口径的路径校验（相对路径、无空段/`.`/`..`、无冒号/反斜杠/控制字符、
  ≤1024 字节、不重复、文件与后代不共存）与元数据归一（采集时间转 UTC、重复标签键拒绝），
  服务端仍会再校验一次。
- 发布成功后首页计数、数据包列表、数据包详情（版本时间线 + 清单 + 下载）与标注工作台都可见。
- 上传记录列表最多列最近 200 条（接口上限 200/页）；更早的记录需要分页支持时再补。
- 回归：`web/test_create_package.mjs`（纯逻辑：路径/元数据校验、四步顺序与幂等键、失败即抛出）；
  真实 Chromium 已覆盖“选文件 → 发布 → 列表/首页/详情可见”。

## 转换任务与结果

数据包列表的“转换”链接携带该行的包与匹配版本（`#/conversions/<pkg>/<ver>`），转换页把
它作为固定输入；包下拉可继续加载后续 200 条，版本可加载后续 50 条，提交前再次显示
“包 ID + 版本”。转换中心创建任务后立即显示任务并查询单任务 GET，不依赖任务是否位于列表首页。
幂等 POST 可能重放首次创建时的排队快照；顶部“当前任务”与列表统一使用实时状态，
不会把创建响应的“排队中”永久保留为当前结论。成功结果和失败原因也显示在顶部。
任务列表每 3 秒尝试刷新；在途请求不重叠，网络慢时等待本轮结束。列表 API 按随机
`task_id` 排序，已加载任务在页面内按创建时间倒序展示；后台逐页发现其它入口创建的
任务，并单独追踪已显示的排队/运行任务直到终态，不因其超出首页 200 条而停止更新。
“加载更多任务”与后台扫描使用各自游标，重复任务合并去重。

- **排队中**：等待 Worker 领取，不能据此判断转换失败；应核对 Worker 是否运行。
- **运行中**：显示实际进度与阶段，50% 表示转换子进程正在执行。
- **转换成功**：点击“查看转换结果”进入派生包，查看已发布的文件和下载入口。
- **转换失败**：展开错误查看完整原因，失败任务不伪造成功输出。
- **取消中 / 已取消**：收到停止请求后显示取消中，终止后明确说明没有结果。
- **重新转换**：终态任务可显式新建一轮转换，保留原输入、转换器与参数；
  同一旧任务在本次页面会话内重复点击复用本轮幂等键，不自动重启被取消任务。
- **刷新失败**：保留已显示任务并自动重试；最近成功刷新时间可用于判断数据新鲜度。

`test_stale_pages.mjs` 覆盖慢请求、创建/刷新交错、跨页终态、游标隔离、去重、
单任务 404 与恢复；`smoke_conversions.mjs` 使用真实 Chromium 与 API 契约桩验证
从创建到结果文件浏览的界面行为，**不代表真实 HDF5/Worker 转换或现场部署验收**。

## 数据包的归属、删除与上传记录

- **数据包列表按“文件夹”展示**：一个包一行，显示 `metadata.name`（旧包回退为包 ID 前缀）、
  包 ID 与条目数；点击名称进入详情看版本时间线、清单与下载，列表不再展开文件。
- **上传记录显示上传者与耗时**：`uploaded_by_name` 是创建会话时的认证身份（用户或“项目令牌”），
  `duration_seconds = completed_at - created_at`（服务端返回，缺失为 `null`）。
- **文件唯一归属**：发布（publish）时服务端为每个 Blob 写 `blob-owner` 记录，同一 Blob 只能属于
  一个数据包（同包后续版本可继续引用）。冲突时写清单 422 `invalid_manifest`、发布 409
  `blob_owned`；归属记录与 PUBLISHED 状态同一 WriteBatch 落盘。
  派生包可携带实际已发布输入版本清单中的 Blob，支持多代转换，原始归属不变。
- **删除边界**：
  - 未并入：只能在传输页删除（`DELETE /v1/uploads/{id}`），同一次 apply 移除会话/对象/引用索引；
  - 已并入：传输页只显示“已并入数据包 X · v1”与“数据包内删除”，**没有删除按钮**；删除入口在
    数据包详情（`DELETE /v1/packages/{id}/versions/{v}`，墓碑，物理回收按保留期）；
  - “新建数据包”只列未归属的上传记录，已归属文件不会再被组装。
- 上传记录在文件被并入后仍然保留（历史），但不提供任何操作；对象回收完成时才移除归属记录。

## 工作台播放与大列表（本轮未验证）

播放头由每个工作台独立 store 管理，相机和时间轴叶子以 useSyncExternalStore 订阅；
工作台键盘操作读取即时快照，不随每帧播放重渲染整页。播放10秒的提交预算仍待浏览器取证。
放弃草稿改为异步内联确认；取消、换资源或卸载均以false结束，不让导航事务悬挂。

审核队列每次请求200条服务端状态，窗口最多渲染24行，上一页/下一页按游标读取。
排序为**页内优先级**，不承诺全局优先级；全局索引/排序仍待服务端设计。
盲审回退仍使用完整预览索引，不能用当前页状态子集推导名单。
标注工作台预览索引改为按集读取：READY 后先取无帧时间戳的轻量摘要，切集时只请求当前集；
旧服务端缺少 `/annotation/preview` 或 `/annotation/episodes/{e}/preview` 时回退整包
`index.json`，功能不退化，但会重新下载完整索引。
版本manifest折叠卸载，展开每页100条；完整manifest仍一次下载和缓存，DOM有界不代表
网络和内存与总条数无关。万集/万条首屏时延与DOM预算尚未实测。

取证入口（均已接入 CI `browser` 作业，本地命令见上文「开发与测试」）：`npm run
test:large-lists:browser` 使用万集/万条契约夹具，记录首屏/打开时间（<1s）与DOM（<2k），
并断言按需分页、滚动复位和折叠卸载；`npm run test:longtask:browser` 对真实9路视频采集
10s长任务（≤5）与工作台根组件提交（<150）。提交计数只由脚本的Vite transform注入，
不进入产品bundle。两者的 `--record-only` 仅放宽性能门禁，行为失败和无效取证仍失败。

## 高风险动作与未保存内容

- 质检的合格/退回/进一步确认/隔离/解除隔离、用户停用/提权/撤销登录、训练冻结/停用、
  数据包批量删除/转换，统一经过可键盘操作的确认对话框（对象、后果、明细；默认焦点在取消）。
- 返工回应、审核依据、训练证据与选数草稿都纳入页面离开守卫：未保存时切集/返回/切项目/
  登出会先提示；标注事件草稿仍先尝试自动保存。
- 非法版本/集号（如 `1abc`、`Infinity`、`0`）整条路由判无效，绝不静默回落到 v1/e0。

## 认证与安全边界

Web 登录和文件传输统一使用 HttpOnly Cookie（`credentials: include`），写请求携带当前 CSRF。
传输请求通过 `X-Project-ID` 固定作业项目，通过 `X-User-ID` 绑定提交任务的用户；
后端每次验证账号与项目授权，不改变 Cookie 会话的当前项目。
401 终止作业并回到登录；CSRF 失效时刷新会话供用户重试，不自动重放写请求。

上传恢复记录仅包含幂等键与上传 ID，键按端点、用户、项目、大小、文件摘要隔离。
写入恢复记录失败（隐私模式、存储配额已满）不中断上传，只失去断点恢复能力。
同源跨标签页使用 Web Locks 防止同文件恢复作业互相干扰。后端鉴权、容量限制、校验、
限流和 Raft 提交仍是最终边界。429 遵循 Retry-After 并随机退避，不通过无限并发提高吞吐。

业务接口请求默认 30s 超时（`ApiConfig.requestTimeoutMs` 可覆盖，≤0 关闭），超时以
`request_timeout` 归类为可重试的瞬时失败；调用方自己的 `AbortSignal` 与超时信号组合，
任一触发即中止底层请求。文件传输的 Range GET 与分片 PUT 由传输层退避策略单独控制，
两者共用同一份"指数上限 + 抖动"实现。

能力判断继续以服务端响应 `enabled` 为准。UI 动效与可访问性遵循 `src/styles.css` 中的 Apple HIG 约束。


## 标注质检与训练交付

[流程契约](../docs/annotation-quality-delivery-workflow.md)。管理员用户管理页支持项目多权限、
管理员身份、停用、撤销登录、流程启用与历史补检。侧栏按权限显示入口，后端始终复核授权。
标注入口区分待标注/我的返工/公共待领取/已提交，审核入口提供六类状态视图。
返工保留原因和问题定位，保存草稿及逐项回应；重新提交产生新检查轮次，旧问题显示等待复核。
审核详情提供修改前后对照、四种决定、人工追加问题、转交、疑难、重试和解除隔离。
训练页独立显示质量与训练资格，冻结失败保留草稿及选择并逐集显示阻断原因；冻结成员不可修改，
通过复制草稿调整，停用保留摘要。ZIP 为停机 export-training 的暂存目录，不包含在线大文件导出。
真实组件行为回归包括返工回应、迟到旧轮次、历史版本对照、重复冻结与失败保留选择。

### 可访问性与布局回归

- 明暗主题分别运行像素采样审计；不保留已知低对比度豁免。
- --strict-targets 将低于 44px 的触控目标警告升级为错误。包列表复选框保留 16px 视觉尺寸，
  触屏下由 44px label 承接点击；审计还点击 label 边缘验证真实命中。
- Users 行内菜单收起前将焦点交给常驻 summary，确认、取消、Escape 后均检查焦点归还。
- 2026-10-26 扩大移动端复选框点击区域后重录了 16 状态布局基线；桌面几何保持原基线。
- 2026-11-09 功能解耦：标注/审核/抽样各自拥有独立入口页（`AnnotationEntry` /
  `ReviewEntry` / `SamplingEntry`），在各自页面内完成"数据集 + 版本"选择并直接进入工作台或
  报表；`#/sampling` 不再落到"去数据包列表"的引导页，抽样报表的返回目标改为抽样列表。
  首页的功能入口同时补齐标注、审核、抽样、训练交付，四个工作台不再只能从数据包页进入。
- 2026-11-09 纸面重设计 + 全路由基线：覆盖面从 4 条页面扩到 **18 条路由 × 4 档宽度
  = 72 个状态**（首页、登录、数据包列表/详情、新建数据包、传输、转换、训练交付、用户、
  系统状态、标注入口/工作台、审核入口/队列/工作台、抽样入口/报表、无效地址）。桩数据
  同时补齐预览索引、领取、审核记录与质检详情；工作台相机画面仍为空媒体（桩不提供视频），
  只保证外壳与时间轴几何。窄屏下传输/上传记录/转换表改为容器内横滚，不再把每列压成
  一个字。

运行命令（在 web/）：

```bash
node smoke_a11y_audit.mjs --strict-targets --theme=light
node smoke_a11y_audit.mjs --strict-targets --theme=dark
node smoke_a11y_audit.mjs --self-test
node smoke_visual_layout.mjs
```

### 真实保存与续传故障回归（2026-10-27）

既有 smoke_real_annotation.mjs 和 smoke_real_backend.mjs 支持
`SP_E2E_BROWSER=chromium|firefox|webkit`，默认 chromium；缺环境仍 exit 2。
WebKit 模式使用 openssl 生成仅供该次测试使用的一日自签证书，Vite 入口为 HTTPS，
保留服务端 Secure/HttpOnly/SameSite Cookie 属性。浏览器上下文只在此本地夹具中
忽略证书信任错误，Node 预热仅信任生成的证书；其他浏览器维持原 HTTP 回环入口。
设置 `SP_E2E_KEEP_WORK=1` 可保留后端日志、result.json、final.png 和主浏览器上下文
trace.zip，退出时打印现场路径。trace 包含测试账号交互，应按诊断数据保管。
健康检查单独记录导航/组件卸载引起的 GET 取消（各浏览器错误名不同）；写请求失败、
其他网络错误、5xx 和页面异常仍必须失败。
Chromium 也会把已收到真实成功状态后不消费的响应体标为取消：仅对 204、HEAD 的
2xx、分片 PUT 的 200 单独记账。没有成功确认的写入取消不豁免；分片仍须经续传计数、
最终发布和下载 SHA256 断言验证。
重新登录后先验证原 hash 已恢复，并等待自动领取的真实响应完整接收，再检查旧草稿
未重放；不对同一 URL 重复整页导航，以免测试自身取消在途 POST claim。

标注覆盖保存断网、真实提交响应丢失、两个独立浏览器会话争租约、真实 401，及更换用户
后不重放旧草稿；网络故障注入不伪造业务成功。preview/QC 是最小协议夹具；真实 Worker
与真实样本另由 smoke_real_conversions.mjs 验收。

真实上传使用 4 MiB 分片和一个 9 MiB 以上文件：确认分片 0 后中断、刷新、重选目录，
验证已确认分片和已完成文件不重传，发布后逐文件下载校验 SHA256。配额不足仍真实完成
后端上传，刷新后明确提示恢复降级。smoke_folder_resume.mjs 同步保护 25 文件中 1 个
失败时仍持久化 24 个完成项，恢复仅补失败文件，同批成功文件零重传。
