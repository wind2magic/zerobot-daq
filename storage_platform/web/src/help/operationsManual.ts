/**
 * 应用内「操作说明」的静态内容与类型。
 *
 * 约束（面向维护者）：
 * - 本文件只放可搜索、可渲染的纯数据，不依赖 React/DOM；`OperationsManual.tsx` 负责
 *   目录、滚动定位、搜索过滤与可访问性。
 * - 内容必须与当前 Web 页面、公开 HTTP 契约与 CLI 文档一致；不写未注册的端点，不把
 *   能力探测成功当成已启用，不把「已声明」「已上传」「已发布」当成质量通过或训练使用。
 * - 所有固定引用统一为 `{package_id, version, manifest_digest, path, sha256}` 五项；
 *   服务端还会读取实际字节复核。摘要缺失或不可读时写「未知」，不拿 0 或目标值顶替。
 * - 这里解释的是**操作与证据边界**；具体部署、节点运维和外部训练执行不在 Web 手册
 *   范围内，按仓库 docs/ 与现场交接要求另行验收。
 */

export type ManualTone = "info" | "warn" | "ok";

export type ManualBlock =
  | { kind: "paragraph"; text: string }
  | { kind: "list"; ordered?: boolean; items: string[] }
  | { kind: "steps"; items: { title: string; detail: string }[] }
  | { kind: "table"; caption?: string; columns: string[]; rows: string[][] }
  | { kind: "note"; tone: ManualTone; title: string; text: string }
  | { kind: "terms"; items: { term: string; detail: string }[] };

export interface ManualSection {
  id: string;
  title: string;
  summary: string;
  blocks: ManualBlock[];
}

export const kManualTitle = "操作说明";
export const kManualVersion = "按当前 Web、API 与 CLI 契约整理（2026-12）";

export const kManualIntro =
  "本手册按页面模块说明“在哪里操作、需要什么权限与配置、会产生哪些固定身份和证据、失败时先看什么”。" +
  "它覆盖上传、建包、转换、标注、质检审核、抽样、训练交付、主动学习、采集任务、血缘、AI 设置与系统状态。" +
  "所有写操作最终由服务端按当前会话、项目权限、能力位和状态机复核；界面上的按钮只是入口，不是授权。";

export const kManualSections: ManualSection[] = [
  {
    id: "overview",
    title: "0. 平台总览与使用顺序",
    summary:
      "先认识导航、页面职责和唯一一条主数据流；再按“上传→发布→转换→标注→质检/审核→训练→反馈/复采”的顺序操作。",
    blocks: [
      {
        kind: "paragraph",
        text:
          "平台把原始采集文件保存为不可变的数据包版本，并在此之上叠加转换结果、正式标注、质检与人工审核、训练快照和主动学习计划。" +
          "各模块共享同一套固定身份：数据包 ID、版本号、清单摘要、文件摘要、标注摘要、质检引用和计划/任务引用。复制或口头转述这些身份时，必须连同完整摘要一起传递，不能只写一个短 ID。",
      },
      {
        kind: "table",
        caption: "左侧导航分组与入口（以当前 Sidebar 为准）",
        columns: ["分组", "入口", "主要用途"],
        rows: [
          ["首页", "首页", "项目概览、健康状态、功能入口；无项目时只显示项目选择。"],
          ["数据", "数据包、传输、转换中心", "查看/发布包与版本、上传与下载、创建 Worker 转换任务。"],
          [
            "质量",
            "标注、审核、抽样、训练交付、主动学习、采集任务",
            "编辑正式标注、人工确认质检、查看抽检报表、冻结训练快照、规划复采/补标注、管理采集任务。",
          ],
          ["系统", "系统状态、用户管理、AI 设置", "健康检查、管理员用户/项目授权、AI 模型与项目激活。"],
          [
            "直达地址",
            "血缘 `#/lineage`",
            "查询与导入数据血缘、查看证据与矛盾；当前不从侧栏分组进入，可用地址或页面内链接打开。",
          ],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "1. 连接并选择项目",
            detail:
              "登录后在顶栏确认当前项目。没有项目时先由管理员授权；页面不会自动挑一个项目，也不会把项目 ID 当权限。",
          },
          {
            title: "2. 上传原始数据并发布版本",
            detail:
              "传输页上传文件夹，或在新建数据包页组装已有上传。至少一个 `raw` 条目，发布会固化为不可修改版本。",
          },
          {
            title: "3. 转换出可标注的派生版本",
            detail:
              "转换中心/数据包页选择原始版本，由 Worker 产出新的 LeRobot 派生版本；标注只接受带 HDF5 来源和双摘要的 READY 派生包。",
          },
          {
            title: "4. 标注、质检与审核",
            detail:
              "标注提交会发布新的标注版本并创建质检轮次；机器意见不能替代人工决定。有效 REVIEW 可经人工 ACCEPT 后进入训练准入。",
          },
          {
            title: "5. 冻结训练快照并接收外部反馈",
            detail:
              "训练交付只挑选符合准入的 episode，冻结后不可改。真实训练与评估在平台外执行，结果以固定证据回流。",
          },
          {
            title: "6. 主动学习与定向复采",
            detail:
              "登记的固定报告/库存生成人工计划；确认复采提案后，用采集任务承接计划的 `plan_ref`，执行、验收并通过结项反馈回写。",
          },
        ],
      },
      {
        kind: "note",
        tone: "info",
        title: "三种“看起来完成”必须分开",
        text:
          "上传完成只代表 Blob 已存在；版本发布只代表清单不可变；转换成功只代表派生包已产出。" +
          "它们都不等于质检合格、人工审核通过、训练已使用或采集任务已验收。页面会把这些事实分列，不能相互替代。",
      },
    ],
  },

  {
    id: "connect",
    title: "1. 连接、登录、项目与会话",
    summary:
      "端点决定请求发往哪里，登录会话决定“我是谁”，当前项目决定“我能看到哪一份数据”。三者任何一个变化，页面状态都会重建。",
    blocks: [
      {
        kind: "table",
        caption: "连接三要素：每次请求都由端点 + 会话 + 当前项目共同决定",
        columns: ["要素", "怎么设置", "变化时发生什么", "注意"],
        rows: [
          [
            "API 端点",
            "登录页“服务端点设置…”或顶栏“连接…”；留空 = 同源，经 Web 服务器/开发代理转发 `/v1` 与 `/health`。",
            "端点变化即重建客户端与认证，取消在途浏览器传输；有在途作业时先提示再二次确认。",
            "端点存 sessionStorage，不存账号密码；不要把另一个部署的 URL 拼进当前页面。",
          ],
          [
            "登录会话",
            "用户名 + 密码登录；服务端签发 HttpOnly Cookie（程序会话用 Bearer）。",
            "登录用户变化会重挂资源页；401 清理会话，不自动重放可能重复写入的请求。",
            "Cookie 写操作需 CSRF；CSRF 失败刷新会话，不静默重试写请求。",
          ],
          [
            "当前项目",
            "顶栏项目切换器只列登录响应下发的项目，不能手填项目 ID。",
            "项目切换经导航守卫；切换即清空旧项目的草稿、租约、列表缓存与在途响应。",
            "没有当前项目时数据页不渲染；服务端按项目逐请求复核，`X-Project-ID` 只能表达预期值。",
          ],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "设置 API 端点",
            detail:
              "登录页的“服务端点设置…”或登录后顶栏的“连接…”都可修改 API 端点。留空表示同源，由 Web 服务器/开发代理把 `/v1` 与 `/health` 转发到后端。端点保存在浏览器 sessionStorage，不保存账号密码。",
          },
          {
            title: "登录",
            detail:
              "使用用户名与密码登录。会话由服务端签发的 HttpOnly Cookie 维持；登录失败统一提示，不区分账号不存在与密码错误。没有权限或会话失效时服务端逐请求重新判定。",
          },
          {
            title: "选择当前项目",
            detail:
              "顶栏项目切换器只列出登录响应中下发的项目，不能手填项目 ID。没有当前项目时数据页不渲染，先进入项目选择器。切换项目会重新挂载资源页，清空旧项目的草稿、租约、列表缓存和在途响应。",
          },
          {
            title: "退出登录",
            detail:
              "退出会吊销服务端会话，并通过导航事务先处理未保存的标注/选数草稿。退出失败时会话仍有效，页面会提示重试，不会假装已登出。",
          },
        ],
      },
      {
        kind: "list",
        items: [
          "切换端点或登录用户会取消在途浏览器传输；仍有在途传输时，连接设置会给出提示并要求二次确认。",
          "项目切换同样经过导航守卫：未保存的标注草稿或训练选数必须先保存或确认放弃。",
          "程序会话可在请求中使用 `X-Project-ID` 表达“我预期当前项目是哪个”；不一致返回 404。该头不能切换或覆盖项目。",
          "Cookie 写操作需要 CSRF；服务端拒绝 CSRF 时客户端刷新会话，不会静默重放写请求。",
          "401 会清理本地会话；页面不会自动重试可能导致重复写入的请求。",
        ],
      },
      {
        kind: "note",
        tone: "warn",
        title: "端点不是项目",
        text:
          "端点决定“连到哪套部署”，项目决定“在这套部署里看哪一份数据”。换端点后旧会话不再有效；换项目后旧页面缓存必须重建。" +
          "不要把另一个项目的 URL、ID 或下载结果直接拼进当前页面。",
      },
      {
        kind: "list",
        items: [
          "CLI 对应：`sp auth login --username <用户>`、`sp auth session`、`sp auth project --id <项目>`、`sp status ready`；`--endpoint` 与 `--session-file` 放在业务域之前。",
          "程序会话使用服务器签发的短期会话文件；并行处理多个项目时分别登录，避免把同一会话复制到多个文件。",
        ],
      },
    ],
  },

  {
    id: "permissions",
    title: "2. 权限、能力位与模块前置条件",
    summary:
      "六个项目权限决定可见动作；独立能力位决定某些工作流是否部署。缺权限时入口不出现或给出提示，服务端仍会逐请求复核。",
    blocks: [
      {
        kind: "table",
        caption: "项目权限（管理员拥有全部权限）",
        columns: ["权限", "允许的主要动作", "典型页面"],
        rows: [
          ["`data.read`", "查看项目内数据包、版本、清单、状态、主动学习/采集任务只读内容。", "首页、数据包、状态、只读计划/任务。"],
          ["`data.manage`", "上传建包、发布版本、删除未引用版本、采集任务写操作、主动学习写操作。", "传输、新建数据包、采集任务、主动学习。"],
          ["`data.convert`", "创建/取消/重试转换任务。", "转换中心、数据包批量转换。"],
          ["`annotation.edit`", "领取标注租约、保存草稿、提交正式标注。", "标注工作台。"],
          ["`quality.review`", "领取审核权、人工确认/退回/隔离、查看抽检报表。", "审核队列、审核工作台、抽样。"],
          ["`training.deliver`", "创建/冻结/停用训练快照、下载证据包，以及复采预览/提案承接。", "训练交付、主动学习复采建议。"],
        ],
      },
      {
        kind: "table",
        caption: "能力位与前置条件：缺字段一律按“未启用”，不按请求成功推断",
        columns: ["模块", "先看什么", "明确要求"],
        rows: [
          [
            "转换",
            "转换任务接口是否可用（部署未启用时 404/405）",
            "需要已部署的转换 Worker；任务创建后停在 `QUEUED` 说明没有 Worker 领取。",
          ],
          [
            "标注/质检",
            "`GET /v1/quality/capability` 的 `enabled`",
            "需要 cv=7 及以上质量流转；质量服务不可用时工作台只读并给出升级提示。",
          ],
          [
            "采集任务",
            "`GET /v1/collection-tasks/capability`",
            "主能力 `enabled`；交接、修订、执行单生命周期、计划来源/反馈、归属审计、cv23 完成生命周期各自独立。缺键不显示入口。",
          ],
          [
            "主动学习",
            "`GET /v1/active-learning/capability`",
            "主工作流 `enabled`；复采提案 `recollection_proposal_enabled`（cv41）、待标注提案 `recollection_annotation_proposal_enabled`（cv43）、取消结算 `recollection_settlement_enabled`（cv42）分别判断。",
          ],
          [
            "AI",
            "管理员权限 + 已保存模型配置",
            "保存配置不等于启用；项目激活需要单独审批、`activation_sha256`、已登记 Worker、启用标签与 R4 外发确认。",
          ],
          [
            "血缘",
            "当前项目的 `data.read`/`data.manage`",
            "查询需要已发布版本与固定引用；导入/矛盾处理受 `data.manage` 限制。",
          ],
        ],
      },
      {
        kind: "table",
        caption: "把数据接到各模块：项目/会话、权限/能力、固定输入与 Worker",
        columns: ["模块", "项目与会话", "权限/能力", "数据、固定引用与 Worker"],
        rows: [
          [
            "数据包/传输",
            "当前项目 + Cookie 会话；写请求带 CSRF。",
            "`data.read` 查看；`data.manage` + 项目写权限上传/建包/发布。",
            "`upload_id`、`blob_id`、`package_id`、`version`、`manifest_digest`；发布要求至少一个 `raw`。浏览器需目录写入能力。",
          ],
          [
            "转换",
            "当前项目；创建任务绑定固定输入版本。",
            "`data.convert`；转换服务已部署。",
            "输入 `package_id`+`version`、转换器名、JSON 参数；需要转换 Worker 领取，缺 Worker 停在 `QUEUED`。",
          ],
          [
            "标注",
            "当前项目；编辑租约绑定用户/会话。",
            "`annotation.edit`；质量能力 `enabled=true`（cv7+）。",
            "READY LeRobot 派生包（HDF5 来源 + `hdf5_digest`/`lerobot_digest`）、`package_id`+`version`+`episode`；预览 Worker。",
          ],
          [
            "质检/审核",
            "当前项目；审核租约绑定用户/会话。",
            "`quality.review`；质量流程启用；项目质量配置/激活可用。",
            "已提交标注的 `annotation_version`/`annotation_digest`、`qc_ref`、`episode`；QC Worker 使用 `lerobot-event-qc`。",
          ],
          [
            "抽样",
            "当前项目。",
            "`quality.review`。",
            "质检派生包 `package_id`+`version`；抽检报表 `qc/sampling.json` 可缺失，缺失时按索引汇总并标注。",
          ],
          [
            "训练交付",
            "当前项目；冻结快照按项目隔离。",
            "`training.deliver`。",
            "符合准入的 episode、标注/QC/审核/控制证据、`snapshot_id`、`splits_sha256`；不需要训练 Worker。",
          ],
          [
            "主动学习",
            "当前项目；写操作绑定操作者/时间。",
            "`data.manage` + 项目写权限；预览/提案另需 `training.deliver`；对应能力位。",
            "已发布 `feedback`/`inventory`/`policy` 固定 artifact、`feedback_id+revision`、`inventory_id`；复采预览无需 Worker。",
          ],
          [
            "采集任务",
            "当前项目；任务详情返回 `state_version`。",
            "`data.read` 查看；`data.manage` + 项目写权限写入；对应能力位。",
            "已确认计划 `plan_ref` 或人工需求；任务/执行单固定引用、Episode `artifact`、`transfer_id`；平台不控制机器人。",
          ],
          [
            "AI",
            "管理员全局配置；项目激活单独选择项目。",
            "管理员权限；已保存配置 + `activation_sha256`。",
            "项目已登记 Worker（含凭据代数）、启用标签、R4 外发确认与证明摘要；浏览器不接触 API Key。",
          ],
          [
            "血缘",
            "当前项目。",
            "`data.read` 查询；`data.manage` 导入/处理。",
            "已发布包/版本/文件摘要、血缘导入 ID、证据 ID；只读报告不改原始数据。",
          ],
        ],
      },
      {
        kind: "list",
        items: [
          "只读项目仍可查看已确认计划、任务和报表，但不显示写按钮；服务端也不会接受写入。",
          "能力探测 403 是终态，页面会停止重试，避免“403→刷新权限→新客户端→再 403”的闪烁循环。",
          "能力探测成功但字段不是显式 `true` 时，按未启用处理；旧集群缺字段不能被当成支持。",
          "切换项目会重新探测能力；不要把 A 项目的“已启用”用在 B 项目。",
        ],
      },
    ],
  },

  {
    id: "packages",
    title: "3. 数据包、版本、清单与下载",
    summary:
      "数据包是业务单位，版本是冻结的清单，Blob 是文件内容。上传只产生 Blob；必须显式建包、写清单、发布后才成为一个可引用的版本。",
    blocks: [
      {
        kind: "terms",
        items: [
          {
            term: "数据包（package）",
            detail:
              "`package_id` 是 32 位小写十六进制；名称/设备/任务/采集时间/标签用于检索，发布后不作为可变权限依据。",
          },
          {
            term: "版本（version）",
            detail:
              "正整数，单调分配且允许空洞；一个版本固定一份清单。已删除版本不再返回，但历史引用不能伪造。",
          },
          {
            term: "清单（manifest）",
            detail:
              "条目包含包内相对路径、角色（`raw`/`auxiliary`/`annotation`）和 Blob ID。发布要求至少一个 `raw` 条目；同一路径不可重复，也不能同时出现文件与其后代路径。",
          },
          {
            term: "摘要",
            detail:
              "`manifest_digest` 与文件 `sha256` 都是 64 位小写十六进制。固定引用必须同时带包、版本、清单摘要、路径、文件摘要五项。",
          },
        ],
      },
      {
        kind: "table",
        caption: "上传、清单与 HDF5/raw 的硬要求",
        columns: ["项", "要求", "证据/后果"],
        rows: [
          [
            "发布最低条件",
            "每个版本清单至少一个 `role=raw` 条目；路径为包内相对路径；同一路径不可重复，也不能同时出现文件与其后代路径。",
            "缺少 raw 时发布按钮不可用，服务端也会拒绝；发布后清单不可改。",
          ],
          [
            "原始 HDF5",
            "HDF5 必须是原始包中的 `raw` 条目，路径唯一；文件 `sha256` 必须等于实际字节。",
            "后续转换只接受已发布原始版本；HDF5 文件名不是全局 ID，不能拿来当 episode/attempt 身份。",
          ],
          [
            "版本与摘要",
            "`package_id` 32 位小写十六进制；`version` 正整数；`manifest_digest` 与文件 `sha256` 均为 64 位小写十六进制。",
            "所有跨模块引用都带这五项；摘要不一致 fail closed，不退回“最新版本”。",
          ],
          [
            "HDF5 转换输入",
            "输入必须是已发布 `raw` 版本；转换报告要给出 `provenance.hdf5_digest`、`provenance.lerobot_digest` 与唯一 `episode_map`；拒绝 ExternalLink/SoftLink/外部 VDS。",
            "报告不完整时不能进入标注/QC；具体见“转换中心与 Worker”卡片。",
          ],
          [
            "训练输入",
            "原始 HDF5 只作血缘锚点，不作为训练输入；`raw_hdf5_included=false` 时导出排除 `.hdf5/.h5` 血缘条目。",
            "训练准入看 LeRobot/标注/QC/审核证据；HDF5 缺失不可用“看起来等价”的版本替代。",
          ],
          [
            "同源身份",
            "`source_group_id` 必须等于实际原始 HDF5 的 SHA-256；派生包摘要不能冒充原始摘要。",
            "同源去重、库存、隔离与训练 split 都按此身份；不同文件名但相同 raw SHA 仍是同一来源。",
          ],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "浏览与筛选",
            detail:
              "数据包页按名称/ID/设备/任务/标签筛选；当前页的分类计数只针对本页，不能当成全项目统计。分类互斥为原始、转换、质检；标注数据是“当前版本清单含 `role=annotation`”的横切视图。",
          },
          {
            title: "打开版本时间线",
            detail:
              "详情页按版本号倒序展示，展开某版本才按需读取完整清单。可以逐文件下载、整包下载或选择下载目录；已删除版本不显示。",
          },
          {
            title: "删除版本",
            detail:
              "删除是墓碑语义：立即不可见，物理回收按保留期。被训练快照引用、受引用闭包保护的版本会被服务端拒绝删除；不要尝试用重传覆盖。",
          },
          {
            title: "从版本进入标注/转换",
            detail:
              "每个版本行的“标注”按钮先探测该版本是否支持事件标注；只有由 HDF5 内转产生的 READY LeRobot 派生包可用。转换链接会把包与版本带入转换中心。",
          },
        ],
      },
      {
        kind: "note",
        tone: "warn",
        title: "发布后清单不可改",
        text:
          "需要改路径、角色或文件集合时，必须创建新版本或新派生版本，不能原地修改已发布清单。" +
          "下载/引用时始终带版本号与摘要，不要使用“最新版本”代替固定版本。",
      },
      {
        kind: "list",
        items: [
          "CLI 对应：`sp upload file --input <文件>` 得到 Blob；`sp package create` 建包；`sp package version-create --id <包> --body-file -` 建版本；`sp package manifest-set --id <包> --version <版本> --body-file -` 写清单；`sp package publish --id <包> --version <版本> --body-file -` 发布；`sp package download --id <包> --version <版本> --output <目录>` 下载。",
          "每一步把上一步返回的 `blob.blob_id`、`package_id`、`version`、`manifest_digest` 带入下一步；不要手填或复用另一份数据的摘要。",
        ],
      },
    ],
  },

  {
    id: "transfers",
    title: "4. 传输：上传、续传、下载与浏览器能力",
    summary:
      "传输页以文件夹作业为主：每个文件夹上传完成后立即进入发布确认，全部文件以 raw 加入同一数据包。刷新后不能自动续传，必须重新选择同一文件夹。",
    blocks: [
      {
        kind: "steps",
        items: [
          {
            title: "选择或拖入文件夹",
            detail:
              "点击“选择文件夹”或把文件夹拖到选择区。页面会读取目录内文件，按作业顺序上传；多个文件夹顺序执行，避免队列与包名交叉。",
          },
          {
            title: "等待上传完成",
            detail:
              "上传按分片/校验/重试处理；传输作业表显示等待、运行中、已暂停、完成、失败、已取消。成功上传只产生 Blob 记录，不会自动成为已发布版本。",
          },
          {
            title: "发布前确认",
            detail:
              "文件夹全部上传后进入 PUBLISH 阶段：所有文件以 `raw` 加入同一清单；填写数据包名称、设备、任务、采集时间，确认后创建并发布新数据包。",
          },
          {
            title: "刷新后的恢复",
            detail:
              "浏览器无法跨刷新保留文件夹句柄。重新选择同一文件夹后，页面会比较相对路径、大小与修改时间；不一致会拒绝恢复，避免把另一份数据套进旧清单。",
          },
          {
            title: "管理传输作业",
            detail:
              "在途作业可暂停/继续/取消；失败/取消可重试。已成功上传会从服务端上传记录重新读取，不靠本地作业列表留存。",
          },
        ],
      },
      {
        kind: "table",
        caption: "浏览器能力与提示",
        columns: ["能力", "页面提示", "影响"],
        rows: [
          ["目录写入 + 单文件写入", "浏览器传输 · 完整", "支持目录、断点恢复与整包下载。"],
          ["仅单文件写入", "浏览器传输 · 受限", "只能单文件保存；整包/大文件需要 Chrome/Edge 的目录写入能力。"],
          ["不支持文件写入", "浏览器传输不可用", "不能从浏览器落盘，改用受支持浏览器或 CLI。"],
        ],
      },
      {
        kind: "list",
        items: [
          "上传记录只显示服务端返回的 COMPLETE 上传；未并入数据包的可删除，已归属的只能到数据包页面管理。",
          "文件夹作业的本地恢复数据存在浏览器存储；存储不可用时仍可继续上传，但刷新后无法恢复，页面会明确提示。",
          "取消整个文件夹作业不会删除已上传 Blob；这些文件仍可在“新建数据包”页重新组装。",
          "下载记录同样会显示在传输作业中；整包下载按包 ID 和版本创建子目录，已有不同内容的文件不会被覆盖。",
        ],
      },
      {
        kind: "note",
        tone: "warn",
        title: "不要手工改恢复文件",
        text:
          "恢复依赖相对路径、大小和修改时间的比对。改动源文件夹或本地作业记录会让页面拒绝续传；此时应重新上传或到“新建数据包”页手工组装。",
      },
    ],
  },

  {
    id: "conversions",
    title: "5. 转换中心与 Worker",
    summary:
      "转换任务固定输入包与版本，由 Linux Worker 读取、产出新 Blob/新版本并自动发布。转换成功只代表派生包已生成，不代表质检或训练准入。",
    blocks: [
      {
        kind: "steps",
        items: [
          {
            title: "选择固定输入",
            detail:
              "在转换中心选择输入数据包、已发布版本。创建后输入固定为当时的版本，不跟随后续发布头变化。",
          },
          {
            title: "选择转换器与参数",
            detail:
              "内置可选转换器：`hdf5-to-lerobot-v3`（HDF5→LeRobot v3）、`jsonl-compact`、`lerobot-v3-preview`。参数必须是 JSON 对象；预览转换器用于预览验证，不能替代正式 HDF5 内转。标注准备入口也使用内置预览转换器。",
          },
          {
            title: "创建并跟踪",
            detail:
              "创建后立即读取当前任务状态，不能只依赖幂等 POST 返回的旧 `QUEUED` 快照。任务列表每 3 秒合并状态，失败/取消的终态可显式“重新转换”。",
          },
          {
            title: "处理取消与重试",
            detail:
              "取消是“请求 Worker 停止”；完成前可能显示 `cancel_requested`。重新转换使用原输入与参数并分配新幂等键；同一页面重复点击旧任务复用该键。",
          },
        ],
      },
      {
        kind: "table",
        caption: "转换任务状态",
        columns: ["状态", "含义", "下一步"],
        rows: [
          ["`QUEUED`", "已受理，等待 Worker 领取。", "确认转换服务与 Worker 已部署；不要反复创建同一任务。"],
          ["`RUNNING`", "Worker 正在处理；进度阶段为下载输入→转换中→上传产物→发布中。", "等待或按需取消；50% 可能停留到转换结束。"],
          ["`SUCCEEDED`", "输出包与版本已发布。", "打开结果版本，继续预览/标注/质检。"],
          ["`FAILED`", "执行失败，错误详情可展开。", "修复输入/Worker 后显式重试；失败不等于质量拒绝。"],
          ["`CANCELED`", "任务已取消，不生成转换结果。", "如需结果，重新创建任务。"],
        ],
      },
      {
        kind: "table",
        caption: "源固定与 Worker profile：报告必须能闭合到原始 HDF5",
        columns: ["项", "要求", "失败时"],
        rows: [
          [
            "源 pin",
            "输入固定 `package_id` + `version`；转换报告 `provenance.hdf5_digest` 必须等于原始 HDF5 条目实际摘要，`provenance.lerobot_digest` 必须是 SHA-256。",
            "报告缺失/摘要不符时不进入 READY，QC/标注闸门拒绝。",
          ],
          [
            "episode 映射",
            "`provenance.episode_map`（兼容顶层）必须把派生 `episode_index` 唯一映射到原始 HDF5 路径；集数与索引一致。",
            "多 HDF5 映射缺失时阻断训练冻结与标注准备，不能随手取第一个。",
          ],
          [
            "profile/版本",
            "转换报告固定采集器、机器人 profile、mapping 配置、标定、URDF/frame、转换器版本；profile 与采集器版本不匹配时内转拒绝。",
            "不能靠列名猜测关节/夹爪/相机语义；缺标定按不可用处理，不降级猜。",
          ],
          [
            "HDF5 安全",
            "只接受普通文件；拒绝 ExternalLink/SoftLink/外部 VDS。一个转换任务处理一个 HDF5。",
            "拒绝后需重新准备输入包；不要改成“看起来等价”的另一个文件。",
          ],
          [
            "输出身份",
            "派生版本必须记录 `source` 指向原始包/版本；其 `manifest_digest` 与输出文件摘要固定。",
            "输出只证明转换成功，不证明标注/QC/训练准入。",
          ],
        ],
      },
      {
        kind: "list",
        items: [
          "转换部署未启用时接口返回 404/405，页面显示“未启用”，不会伪造能力或一直排队。",
          "Worker 只能读取固定输入版本与已发布文件；不能直接读 RocksDB 或本地临时文件冒充输入。",
          "HDF5 内转会记录 `hdf5_digest` 与 `lerobot_digest`，QC 前置闸门会检查二者与转换报告、episode 索引是否一致。",
          "数据包列表的“批量转换”为选中的原始包各建一个 `hdf5-to-lerobot-v3` 任务；单条失败会汇总提示，其余任务继续。",
        ],
      },
    ],
  },

  {
    id: "annotation",
    title: "6. 标注工作台",
    summary:
      "标注对象是“包 + 版本 + 集号 + 一次提交”，不是整个包的最新版本。进入工作台会自动领取租约，草稿自动保存，提交后发布新标注版本并创建质检轮次。",
    blocks: [
      {
        kind: "table",
        caption: "前置条件",
        columns: ["条件", "说明"],
        rows: [
          [
            "输入版本",
            "必须是 HDF5 归档源经 `hdf5-to-lerobot-v3` 内转发布的 READY LeRobot 派生包；转换报告须含 `hdf5_digest` 与 `lerobot_digest`，且 episode 索引一致。",
          ],
          ["项目权限", "`annotation.edit`；管理员旁路。只读项目只能查看，不能领取/保存/提交。"],
          [
            "质量能力",
            "需要 `GET /v1/quality/capability` 的 `enabled=true`（cv=7 及以上）；不可用时编辑锁定并提示升级。",
          ],
          [
            "预览包",
            "进入后若 `preparation.state` 不是就绪，先点“准备预览”；服务端用内置 `lerobot-v3-preview` 生成，完成前不能编辑。",
          ],
        ],
      },
      {
        kind: "table",
        caption: "标注 schema（JSONL v2）与提交规格",
        columns: ["项", "规格"],
        rows: [
          [
            "文件路径",
            "`annotations/lerobot_events/v2/episode-NNNNNN.jsonl`；已提交空集也必须有一行 episode 记录，不能是零字节。",
          ],
          [
            "首行 episode",
            "`{schema_version:2, record:\"episode\", episode_index, ontology_version?, instruction?, outcome, failures[]}`；`instruction` 含 `text`、`lang`、`source`（`annotator`/`dataset`/`station_sidecar`），`outcome` 为 `success`/`partial_success`/`failure`/`ambiguous`/`null`。",
          ],
          [
            "事件行",
            "`{record:\"event\", event_id, episode_index, kind, label_id, label_name, start_us, end_us, note?, attrs?}`；`attrs` 只允许 `arm`（left/right/both）与 `object_id`，未知键返回 422。",
          ],
          [
            "时间戳",
            "`start_us`/`end_us` 使用源时间轴；按 `(start_us, end_us, event_id)` 排序；不得按 fps 重建时间轴或跨 episode 拼接。单集事件 ≤500、正文 ≤1 MiB、备注 ≤512 字节。",
          ],
          [
            "标签与指令",
            "标签通过 `label_id` 关联标签字典；停用标签仍可读历史，但不能静默改名冒充。指令来源只接受上述枚举；`null` 表示沿用派生包任务文本，缺真实指令会阻断训练准入但不阻断标注/QC。",
          ],
          [
            "提交",
            "服务端一律写 v2，发布新标注版本并创建 QC 轮次；返回 `submission_id`/`annotation_version`/`annotation_digest`/`round`。同一幂等键同内容重放原响应，冲突保留草稿并提示当前发布头。",
          ],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "进入并领取",
            detail:
              "从“标注”入口的待标注/我的返工/公共待领取/已提交列表打开目标 episode；也可从数据包版本行点“标注”。工作台进入即尝试领取编辑租约，每个 episode 只尝试一次；被他人持有时显示持有人，不自动抢锁。",
          },
          {
            title: "编辑事件与结果",
            detail:
              "左侧三路相机、下方时间轴、右侧事件检查器。拖出区间创建事件，`[`/`]` 记起点/终点，`P` 打瞬时点；1–9 装填标签，`Ctrl/⌘+Z` 撤销，`Delete` 删除选中事件。每集还需在“提交前检查”里填写结果：成功、部分成功、失败、结果不明；失败需选择固定原因并给定位。",
          },
          {
            title: "保存草稿",
            detail:
              "编辑会自动保存草稿；保存失败保留内存内容并显示“重试保存”。租约到期前会续租；租约失效后工作台转只读，未保存内容不会假装已提交。",
          },
          {
            title: "提交发布",
            detail:
              "点提交先出现阻断式“发布审核”，核对 episode、事件数、标签计数、结果、指令、失败原因和目标版本。确认后提交写入新的 JSONL v2 标注版本，并创建质检轮次。",
          },
          {
            title: "处理冲突",
            detail:
              "若发布头已被他人推进，提交冲突提示当前版本并保留草稿；重新领取后再次提交。不要用新内容覆盖别人的已发布版本。",
          },
        ],
      },
      {
        kind: "table",
        caption: "提交后关键身份",
        columns: ["字段", "含义"],
        rows: [
          ["`submission_id`", "本次提交身份；重放/审计使用。"],
          ["`annotation_version`", "本次发布的标注版本号。"],
          ["`annotation_digest`", "该 episode JSONL 的内容摘要；QC、审核和训练证据都引用它。"],
          ["`round` / `revision`", "质检轮次与提交修订；退回后的再次提交递增轮次。"],
        ],
      },
      {
        kind: "list",
        items: [
          "标注 JSONL v2 首行固定是 episode 记录（即使事件为空）；事件有上限（≤500 个、正文 ≤1 MiB、备注 ≤512 字节）。",
          "事件未知键或非法值在草稿阶段就返回 422，不能只靠提交时静默丢弃。",
          "标签预设可新增/停用；已停用标签仍会显示在历史事件中，不能静默改名冒充同一标签。",
          "AI 盒子只是本地覆盖层：可编辑、撤销，但在来源（`ai_sources/event_id`）未持久化前正式提交会被阻止。",
          "快捷键面板只列出已实现的键盘行为；不要把它当成服务端操作说明。",
        ],
      },
    ],
  },

  {
    id: "quality",
    title: "7. 质检、人工审核与抽样",
    summary:
      "机器质检给 PASS/REVIEW/REJECT 意见，人工决定才决定去向。检查执行失败（QC_FAILED）不是质量拒绝；隔离用于确认原始数据不可用。",
    blocks: [
      {
        kind: "table",
        caption: "流转状态（Web 显示文案）",
        columns: ["状态", "含义", "可进入的下一步"],
        rows: [
          ["`UNSUBMITTED`", "未提交/草稿。", "领取、保存、提交质检。"],
          ["`QC_QUEUED`", "第 N 轮自动检查排队。", "等待 Worker 领取。"],
          ["`QC_RUNNING`", "自动检查中；已提交版本只读。", "完成或执行失败。"],
          ["`QC_FAILED`", "检查未完成（执行失败），不能称为不合格。", "审核人员重试本轮执行。"],
          ["`AWAITING_REVIEW`", "待人工确认，显示机器意见、问题与视频定位。", "合格、退回、进一步确认、隔离。"],
          ["`APPROVED`", "人工确认质检合格，另显示训练资格与阻断原因。", "选数；新标注提交；发现质量问题重新处理。"],
          ["`RETURNED`", "退回修改；有草稿时显示“修改中 · 尚未重新提交”。", "保存修改回应、新提交或申请进一步确认。"],
          ["`NEEDS_CONFIRMATION`", "待进一步确认。", "人工领取，填写原因后审核、转交返工或复检。"],
          ["`QUARANTINED`", "已隔离，阻断返工和训练。", "说明原因解除隔离，再完整检查和人工确认。"],
        ],
      },
      {
        kind: "table",
        caption: "QC/审核证据与配置：PASS/RETURN/REJECT 的口径",
        columns: ["项", "规格"],
        rows: [
          [
            "机器三态",
            "`PASS`/`REVIEW`/`REJECT` 是自动检查意见，不是人工结论；`REJECT` 不能直接 ACCEPT，`REVIEW` 必须人工处理。",
          ],
          [
            "人工四态",
            "`ACCEPT` → `APPROVED`；`RETURN_FOR_EDIT` → `RETURNED`；`ESCALATE` → `NEEDS_CONFIRMATION`；`REJECT_DATA` → `QUARANTINED`（确认源数据不可用）。退回/转交/隔离必须写原因。",
          ],
          [
            "QC 配置",
            "规则/本体/绑定/模板/提取器/profile/标定按 `quality/config/v1` 版本化（cv=9）；项目配置与激活用 cv=10。配置或规则变化会使相关报告过期，需重跑。",
          ],
          [
            "证据绑定",
            "QC 结果缓存键覆盖 `hdf5_digest`、`lerobot_digest`、`raw_digest`、`episode_index`、`annotation_digest`、`ontology_version`、`binding_digest`、`template`、`qc_rule_version`、`extractor_version`、`robot_profile_version`、`calibration_version`；任一不符即过期。",
          ],
          [
            "审核引用",
            "审核必须对应相同被检版本与 QC 引用；`qc_ref.annotation_digest` 与当前已发布 JSONL 摘要不符返回 `qc_stale`，草稿保留，不能移用另一标注版本的 ACCEPT。",
          ],
          [
            "执行失败",
            "`QC_FAILED` 表示检查未完成；重试增加 attempt、保留旧执行任务，不增加标注返工轮次。重试不是质量拒绝，也不能当作 PASS。",
          ],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "从审核入口进入",
            detail:
              "“审核”入口按状态分页：待人工确认、待进一步确认、已合格、退回修改、已隔离、检查异常。列表每 10 秒在可见标签页刷新；打开后进入审核工作台。",
          },
          {
            title: "查看问题并定位",
            detail:
              "右栏按“质检状态→问题列表→审核决策”排列。问题可跳转到时间轴区间；机器报告显示 `PASS/REVIEW/REJECT`，但按钮只按人工决策提交。",
          },
          {
            title: "做人工决定",
            detail:
              "四个可用动作：`ACCEPT`（确认合格）、`RETURN_FOR_EDIT`（退回修改）、`ESCALATE`（待进一步确认）、`REJECT_DATA`（确认源数据不可用并隔离）。退回/转交/隔离必须填写原因；逐项问题可标记“已核实解决/检查误报”。",
          },
          {
            title: "处理返工",
            detail:
              "退回后回到标注入口的“我的返工/公共待领取”。保存草稿及修改回应时，先保存标注草稿，再保存逐项回应；提交时每项回应与修改说明必须齐全。连续三次返工仍未解决转进一步确认，不自动隔离。",
          },
          {
            title: "确认训练证据",
            detail:
              "质量合格不等于可训练。审核通过后还需在训练证据区核对成功、整集纯遥操作、真实指令与英文、采集批次/机器人/任务/场景和来源；确认动作由服务端记录确认人、时间与当前标注/QC 绑定。",
          },
        ],
      },
      {
        kind: "note",
        tone: "warn",
        title: "常见误判",
        text:
          "`QC_FAILED` 是“检查没跑完”，不是“数据不合格”；`REVIEW` 是机器意见，必须人工处理；" +
          "`REJECT` 不能直接批准，只能核实、修复或纠正依据后复检。自审允许，但抽检统计会按自审排除规则处理，不能把自审当成独立复核。",
      },
      {
        kind: "list",
        items: [
          "质检配置使用 `quality/config/v1`（cv=9）；项目质量配置与激活使用 cv=10。配置或规则版本变化会使相关 QC 结论过期，需要重跑。",
          "管理员可在“用户管理→质量工作流”启用流程；历史已提交标注可分批“历史补检”。启用/补检各自复用幂等键，失败重试不会重复下发。",
          "抽样入口只列出质检派生包（`kind=derived` 且 `tags.converted_by` 以 `lerobot-event-qc` 开头）。抽检报表缺失时退回按索引汇总，并标注比例是稳定期初值，不是实际档位。",
          "抽检比例、漏检/误杀和按任务×机器人×操作员分层只是质量报表，不是自动验收或自动训练开关。",
        ],
      },
    ],
  },

  {
    id: "training",
    title: "8. 训练交付：选数、冻结与证据包",
    summary:
      "训练页只挑选符合准入的 episode，冻结后成员与内容不可改。冻结快照不等于已训练；实际消费与评估由外部训练方回传。",
    blocks: [
      {
        kind: "table",
        caption: "训练准入要点",
        columns: ["情况", "首版准入"],
        rows: [
          ["有效 QC PASS + 当前版本人工审核通过 + 成功/纯遥操作/指令等条件齐全", "可以纳入。"],
          ["有效 QC REVIEW + 对该版本相关问题人工 ACCEPT + 无未解决项", "可以纳入，保留 REVIEW 与 ACCEPT 证据，不伪造 PASS。"],
          ["QC 过期、缺 QC、审核未终结", "阻断；重跑或完成审核后重新判断。"],
          ["QC REJECT 或人工 REJECT_DATA", "阻断；旧 ACCEPT 不覆盖当前拒绝。"],
          ["failure / partial_success / ambiguous / 结果未确认", "不作正确动作示范；可用于诊断、评估或复采依据。"],
          ["自主执行、混合控制、发生人工接管", "不纳入首版示范集；不自动截取看似正确片段。"],
          ["缺真实指令、英文不符合规范或来源不可追溯", "阻断；禁止用示例指令补位。"],
        ],
      },
      {
        kind: "table",
        caption: "快照、成员与划分的硬规则",
        columns: ["项", "规则"],
        rows: [
          [
            "快照身份",
            "`snapshot_id` 固定本次选中的 episode、具体版本、证据和划分；快照正文由 `snapshot.json`、`splits.json`、`instructions.jsonl` 与负载索引固定摘要。数据/标注/准入/划分变化必须生成新快照。",
          ],
          [
            "成员",
            "逐项列出 `{package_id, episode_index}` 及所选版本；同一源 episode 在一个快照只选一个训练版本；仅保存查询条件或包列表不构成快照。",
          ],
          [
            "划分",
            "按采集批次与同源 HDF5 SHA-256 合并为不可拆组，目标 train/val/test = 80%/10%/10%、种子 42；先合并同源组再按固定算法分配，不按帧随机拆分，不拆组凑比例。",
          ],
          [
            "阻断",
            "少于三个独立组、历史同源归属冲突、无法形成三个非空集合时阻断正式评估与候选确认；只可创建明确标注的 `adapter_smoke` 适配冒烟，不输出正式评估结论。",
          ],
          [
            "冻结/停用",
            "冻结在服务端重新核验全部成员；冻结后成员与内容不可改，只能复制为新草稿。停用阻断后续在线正式下载，原因写入不可变记录，但无法撤回线下副本。",
          ],
          [
            "实际消费",
            "快照包含不等于已训练。外部训练必须回传 run/checkpoint、`data_usage`、评估配置/名单和逐案例结果；没有可信消费证据时该成员为 `unknown`，不能按 0 或“在快照里”推断。",
          ],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "筛选可选数据",
            detail:
              "“可选数据/条件未满足”按任务、场景、机器人、采集批次筛选；列表分页。每行显示质量状态与训练条件；不符合的行不能勾选。",
          },
          {
            title: "加入草稿",
            detail:
              "勾选符合条件的 episode，右侧草稿显示成员数。名称可改；草稿修改与列表筛选相互独立，打开已有草稿不会覆盖当前可见筛选。",
          },
          {
            title: "保存与冻结",
            detail:
              "先“保存选数草稿”，再“冻结交付清单”。冻结在服务端重新核验全部成员；不满足时整次拒绝并返回逐集 `blockers`，草稿和成员保留，页面逐集显示原因。",
          },
          {
            title: "下载或复制",
            detail:
              "已冻结且 `delivery_status=ACTIVE` 时可下载证据包 ZIP；冻结后只能“复制为新草稿”再改成员。“停用此清单”会阻断后续在线正式下载，原因写入不可变流转记录，但无法收回线下副本。",
          },
        ],
      },
      {
        kind: "list",
        items: [
          "快照状态：`DRAFT`（草稿，可改）与 `FROZEN`（已冻结，成员和内容不可改）；交付状态 `ACTIVE`/`WITHDRAWN`。",
          "冻结按采集批次与同源 HDF5 SHA-256 合并为不可拆组，目标 train/val/test = 80%/10%/10%、种子 42；不按帧随机拆分，不拆组凑比例。",
          "少于三个独立组、历史同源归属冲突或无法形成三个非空集合时，正式评估被阻断；只能做明确标注的适配冒烟。",
          "证据包固定包含 `snapshot.json`、`splits.json`、`instructions.jsonl`、`manifests/`、`evidence/`、`transfer.json`、`checksums.sha256`；大文件由停机 `sp-admin export-training` 物化。",
          "冻结后新标注不会改旧快照；针对引用版本发现质量问题会自动停用受影响清单，旧快照仍保留原内容。",
          "下载/导出只能证明交付物固定；实际训练消费必须另有训练运行、检查点与 `data_usage` 证据，未提供时为 `unknown`，不能把“在快照里”当成“已训练”。",
        ],
      },
      {
        kind: "note",
        tone: "info",
        title: "CLI 对应",
        text:
          "在线可 `sp training snapshot-download --id <snapshot_id> --output training.zip` 获取证据暂存包；解压后在停机节点用 `sp offline export-training --input <暂存目录> --output <交付目录>` 校验并组装固定交付物。",
      },
    ],
  },

  {
    id: "active-learning",
    title: "9. 主动学习：报告、库存、计划与复采建议",
    summary:
      "主动学习只做人工规划与证据登记，不自动训练、部署、派发采集或排班。结论性判断只能来自人工输入；复采/待标注提案由服务端重跑预览判定类别。",
    blocks: [
      {
        kind: "table",
        caption: "能力与权限",
        columns: ["操作", "权限", "能力位"],
        rows: [
          ["登记报告/库存、生成/确认/取消计划、追加记录", "`data.manage` + 项目写权限", "主工作流 `enabled=true`；Cookie 写另需 CSRF。"],
          ["复采预览 `POST /v1/active-learning/recollection-preview`", "`data.manage` + `training.deliver`", "只读计算，不创建计划或占用额度。"],
          ["承接复采提案 `recollect_demo`", "`data.manage` + `training.deliver`", "`recollection_proposal_enabled`（cv41）。"],
          ["承接待标注提案 `annotate_existing`", "同上", "`recollection_annotation_proposal_enabled`（cv43）。"],
          ["取消提案计划/采集结算", "项目写权限", "`recollection_settlement_enabled`（cv42）。"],
        ],
      },
      {
        kind: "table",
        caption: "复采预览四字段、固定摘要与提案能力",
        columns: ["字段/能力", "要求"],
        rows: [
          [
            "`feedback_ref`",
            "`{feedback_id, revision}`；指向已登记固定报告，不是文件名或短 ID。",
          ],
          [
            "`input_artifact`",
            "五项固定引用 `{package_id, version, manifest_digest, path, sha256}`；已发布、当前项目、实际字节复核通过。",
          ],
          [
            "`inventory_id`",
            "已冻结库存身份；库存必须显式声明覆盖批次/同源组与候选名单，不是全项目数据全集。",
          ],
          [
            "`policy_ref`",
            "五项固定引用；策略 `schema_version:1`，阈值用万分比（例如 25% = `2500`）。",
          ],
          [
            "返回摘要",
            "`input_digest` 标识分析输入，`proposal_digest` 固定归一化建议；同输入同结果，输入变化生成新建议。",
          ],
          [
            "cv41 `recollect_demo`",
            "`annotation_quota=0`、`recollection_target` 为正数并带 `instruction`；确认后建立 task×scene 采集承诺。",
          ],
          [
            "cv43 `annotate_existing`",
            "`recollection_target=0`、`annotation_quota` 为 `1..suggested_annotation_count` 且无 `instruction`；确认只预留精确候选，不创建采集任务或复采承诺。",
          ],
          [
            "`plan_ref`",
            "已确认计划的 `{plan_id, revision, sha256}`，取自计划详情；采集任务承接必须用它，**不能**用 `selection_digest`。",
          ],
          [
            "条件级额度",
            "当前不支持：分组仍拒绝 `condition_id`/`condition_ref`/`condition_target`；额度只到 `task_id`×`scene_id`，条件只能作为诊断证据。",
          ],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "1. 先发布固定文件",
            detail:
              "报告、库存、策略、预览/评估证据都必须先在现有包 API 上传、写清单并发布。页面只接受已发布版本的固定引用，不接受本地路径或未发布草稿。",
          },
          {
            title: "2. 登记报告与库存",
            detail:
              "在“登记固定证据”选“验证报告”或“固定库存”，粘贴五项 artifact JSON，填写核对理由。服务端按固定包版本读取实际字节、记录登记水位；同一身份同一摘要重复登记不新增，不同内容拒绝。",
          },
          {
            title: "3. 选择库存与报告",
            detail:
              "在“证据与选择”选一份库存（生成草稿时固定，不再跟随最新），勾选可规划报告并展开任务×场景。独立测试/不可规划报告只供查看，不能加入计划。",
          },
          {
            title: "4. 填写分组与额度",
            detail:
              "每个分组必填 `task_id`、`scene_id`、判断类型与理由、唯一正整数 `priority_order`。`weak`/`regressed` 才可填非负的 `annotation_quota` 与 `recollection_target`；`insufficient_evidence`/`not_evaluated` 必须为 0。`regressed` 还必须选一份可比较的已登记报告，不能是本次引用的同一份。",
          },
          {
            title: "5. 生成、修订、确认",
            detail:
              "点“生成计划草稿”得到系统名单和第 1 版草稿。修改额度/顺序/判断后“保存为新版本”；确认只冻结**已保存版本**，本地有未保存改动时不能确认。确认冲突先重新读取，不静默替换名单。",
          },
          {
            title: "6. 交接、结果与导出",
            detail:
              "确认后追加交接/回执/标注/复采/质量/训练/验证/问题记录。人工交接需 `work_type`、接收方与 `manifest_sha256`（必须等于该确认版 `selection_digest`）；其他结果需固定 artifact。导出只针对明确指定的已确认版本。",
          },
        ],
      },
      {
        kind: "table",
        caption: "计划分组状态（`status` 只由服务端给出）",
        columns: ["状态", "含义"],
        rows: [
          ["`complete`", "范围内可确定。"],
          ["`inventory_scope_incomplete`", "库存范围不完整。"],
          ["`isolation_scope_incomplete`", "隔离名单不完整。"],
          ["`both_scopes_incomplete`", "库存与隔离范围都不完整。"],
          ["`actual_use_scope_incomplete`", "训练使用范围不完整。"],
          ["`duplicate_group_request`", "任务/场景重复。"],
          ["`invalid_group_request`", "分组请求无效。"],
          ["`unknown_status`", "状态未知；不要当作完整。"],
        ],
      },
      {
        kind: "list",
        items: [
          "判断类型：`weak`（薄弱·可投入）、`regressed`（退化·可投入）、`insufficient_evidence`（证据不足·先补验证）、`not_evaluated`（未评估·未知）。页面不按指标自动分类。",
          "正标注额度要求报告固定成员名单与库存中一份受保护名单的完整引用一致；两类额度独立，不能互相替代。",
          "理由 ≤4096 字节；分组 ≤64；引用报告 ≤32；优先序号必须唯一且为正整数。",
          "计划状态：`draft`（草稿）、`confirmed`（已确认）、`cancelled`（已取消）。取消只追加事件，已占用的工作不会自动重新分配。",
          "记录类型：`handover`、`receipt`、`annotation`、`recollection`、`quality`、`training`、`validation`、`issue`、`recollection_recheck`。`recollection_recheck` 只能由专用复核动作追加，不能手选绕过目标校验。",
          "复采结果必须重新核对固定原始/派生版本、实际采集与控制证据、当前 QC/审核和训练准入，才可能计入目标；外部自填合格数不直接计入。",
          "复采进度分列历史入账、当前有效/失效/未知。缺字段一律显示“未知”；只要存在未知，`current_remaining_target` 为 `null`，不按 0 或目标值推算。",
          "CLI 对应：`sp active-learning recollection-preview --body-file preview.json`、`sp active-learning plan-create --body-file plan.json`、`sp active-learning plan-confirm ...`；随后用 `sp collection create` 承接已确认计划，`sp collection order-create` 建执行单，结项后用 `sp collection plan-feedback-template` 与 `plan-feedback-create` 回写。",
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "复采建议预览（可选）",
            detail:
              "准备 `feedback_ref`、`input_artifact`、`inventory_id`、`policy_ref` 四字段，调用 `POST /v1/active-learning/recollection-preview` 或 `sp active-learning recollection-preview --body-file preview.json`。返回逐组决策、数量、依据与诊断，不创建计划、不占额度。",
          },
          {
            title: "承接建议",
            detail:
              "选中 `can_generate_request` 的分组，把四字段预览请求原样放入 `proposal_ref.preview`，并把该组 `proposal_digest` 放入 `proposal_ref.proposal_digest`，创建计划草稿。服务端重跑预览后决定 `recollect_demo`（cv41，复采）或 `annotate_existing`（cv43，待标注）；客户端不能自选类别。",
          },
          {
            title: "确认与交接",
            detail:
              "复采提案：`annotation_quota` 为 0、`recollection_target` 为正且带 `instruction`，确认后建立任务×场景采集承诺。待标注提案：`recollection_target` 为 0、`annotation_quota` 为 1..建议数且无 `instruction`，确认只预留精确候选，不创建采集任务或复采承诺。",
          },
          {
            title: "查看采集工作",
            detail:
              "已确认提案计划的详情/导出会带只读 `recollection_work_items`：`status=available` 时给出任务数、已结算/未结算数、明细（最多 128 条）与 `truncated`；扫描超过 4096、分页失败或记录损坏时返回 `unavailable`，此时不显示任何计数，不能按 0 任务推断。",
          },
        ],
      },
      {
        kind: "note",
        tone: "warn",
        title: "取消提案计划前",
        text:
          "绑定复采提案的计划取消前，全部采集任务必须已安全结束执行单、处置回流/交付、通过固定结项反馈入账并完成额度结算；否则返回 `409 recollection_conflict`。" +
          "待标注提案没有采集任务或复采承诺，取消不释放采集额度。",
      },
    ],
  },

  {
    id: "collection",
    title: "10. 采集任务、执行单与验收",
    summary:
      "采集任务只管理平台侧要求、执行单和验收记录，不排班、不预约设备、不控制机器人、不自动补采。状态、计数和证据都取服务端最近一次观察。",
    blocks: [
      {
        kind: "table",
        caption: "任务状态与允许动作",
        columns: ["状态", "含义", "下一步"],
        rows: [
          ["`draft`", "草稿；正文未确认，不能交接执行。", "核对正文后确认冻结。"],
          ["`confirmed`", "已确认，任务要求与固定引用冻结。", "人工建立执行单。"],
          ["`in_progress`", "已分配/交接，展示执行事实和平台验收进度。", "登记交付、刷新计数、处置执行单、结项。"],
          ["`pending_acceptance`", "负责人登记本轮现场工作结束；继续处理交付/转换/审核。", "不足时返回进行中；达标后结项。"],
          ["`completed`", "当前合格数达标、依据完整并人工结项。", "证据变化时可重新开启并另记差异。"],
          ["`cancelled`", "人工取消，保存当时计数；不表示离线执行方已停止。", "补采需新建任务。"],
        ],
      },
      {
        kind: "table",
        caption: "采集尝试事实：身份、来源、结果与控制证据",
        columns: ["事实", "要求", "不能替代"],
        rows: [
          [
            "稳定 episode/attempt ID",
            "生产方提供稳定 `episode_id`（例如 robot/batch/attempt）与 `attempt_index`；文件名不是全局 ID，改名不能换身份。",
            "平台生成的 `collection_task_id` 或 `execution_order_id`；三者不能互相顶替。",
          ],
          [
            "批次/任务/场景",
            "`collection_batch_id`、`task_id`、`scene_id` 必填且与本任务/计划分组匹配；批次是同源隔离单位。",
            "目录名、相似指令或“看起来同一批”不能建立等价关系。",
          ],
          [
            "操作员结果",
            "`outcome=success/failure/partial_success/ambiguous/null`，来源为 `operator` 并记录 `marked_by`/`marked_at`；`null` 表示结果未知。",
            "录制器固定 `result=success` 只表示保存，不证明任务成功。",
          ],
          [
            "控制覆盖",
            "要求 `mode=teleop_only`、`coverage=complete`、无自主区间、无接管；`control.evidence_ref` 必须实际读取并校验字节。",
            "自填 `teleop_only` 或固定 `control_mode=1` 不足以证明全程纯遥操作。",
          ],
          [
            "原始 SHA",
            "`source_group_id` 必须等于原始 HDF5 实际 SHA-256；派生包/文件名/批次名都不能冒充。",
            "相同 raw SHA 的多个文件名/派生片段仍是同一来源，不能当多个独立示范。",
          ],
          [
            "保存/交付",
            "`recording_status=saved/not_saved`；只有完整原始文件校验入库的 episode 才算 delivered。未保存只保留摘要/日志，不回流临时 HDF5。",
            "上传成功、仅有摘要或未核验文件都不算完整交付。",
          ],
          [
            "执行事件",
            "`received`/`started`/`reported_done`/`cancel_received` 是执行方报告；`reported_done` 只作现场报告。",
            "平台验收、设备停止、订单状态或合格计数。",
          ],
        ],
      },
      {
        kind: "table",
        caption: "任务/执行单/结项/反馈的固定身份与幂等",
        columns: ["对象", "关键字段", "规则"],
        rows: [
          [
            "任务",
            "`collection_task_id`（平台生成）、`revision`、`ref.sha256`、`state_version`、状态",
            "`revision` 是任务正文版本；`ref.sha256` 是固定要求摘要；`state_version` 只用于 CAS。",
          ],
          [
            "执行单",
            "`execution_order_id`、`revision`、`sha256`、`operator_id`、`robot_id`、`allocated_count`",
            "分配不锁设备；替换生成新 ID 并固定引用；取消先请求、后确认回执。",
          ],
          [
            "Episode",
            "`execution_order_id`、`episode_id`、五项 `artifact`、`qualification`、`reason_codes`",
            "同一尝试可随证据更新固定入口；同源重复只能一个主条目计合格。",
          ],
          [
            "结项",
            "`closure_id`、`observed_at`、`state_version`、`counts`、逐集证据摘要",
            "保存结项时依据；之后证据变化另记差异，不改写历史结项。可导出复核。",
          ],
          [
            "计划反馈",
            "`batch_id`、五项 `artifact`、`reason`、`record_seq`",
            "同批次同文件首次回执重放，异内容冲突；反馈只由计划账本裁决入账。",
          ],
          [
            "并发/重放",
            "`expected_state_version`、`Idempotency-Key`",
            "同键同正文重放；同键异内容 409。pending 最终提升必须同一 artifact + 新键。",
          ],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "1. 建任务",
            detail:
              "填写 `task_id`、`scene_id`、真实 `instruction`、`target_count`（1–512）、`owner_id` 和人工需求 `reason`，创建草稿。若能力位 `plan_source_enabled`，可选择已确认主动学习计划分组作为来源；必须使用该确认版的 `plan_ref`（不是 `selection_digest`）。",
          },
          {
            title: "2. 确认任务",
            detail:
              "确认会冻结任务正文和固定 `ref`，不会派发采集或占用设备。确认后的修改需另立修订，不能原地改写旧版。",
          },
          {
            title: "3. 分配执行单",
            detail:
              "指定一名操作员、一台机器人、正整数 `allocated_count`，可选带时区的计划起止时间。计划时间只是安排，不锁定设备；平台不会自动下发。",
          },
          {
            title: "4. 离线交接",
            detail:
              "为进行中任务和未处置执行单签发交接信封，登记 `transfer_id`；相同任务/执行单用同一 ID 重试返回首次信封。平台回执未到时显示待确认，不能声称设备已停采。",
          },
          {
            title: "5. 登记 episode",
            detail:
              "交付的固定 Episode JSON 必须已发布在当前项目。传 `execution_order_id` 与五项 `artifact`；同一尝试可随证据到齐更新固定入口，不增加尝试数。登记只记录交付，不自动判合格。",
          },
          {
            title: "6. 刷新计数与处置",
            detail:
              "“刷新计数/重新全量核算”按当前已登记证据重算并记录 `observed_at`，不改变状态、不自动结项。执行单处置只记录人工判断：`reported_done`（本轮结束）或 `cancel_unconfirmed`（取消未确认），不代表远端设备状态。",
          },
          {
            title: "7. 结项、重开或取消",
            detail:
              "结项要求全部执行单已处理、证据可完整复核且合格数达标，保存当时计数与观察时点。未达标结束应记取消并保留实际数量；达标不等于自动完成，必须人工确认。重新开启保留原结项历史。复采提案任务不能完成目标时，可在结项时接受缺额，由平台重验已交付证据并固定实际合格数与可证明未填补的释放额度；不能手工改计数。",
          },
        ],
      },
      {
        kind: "table",
        caption: "关键计数（缺字段显示未知，不补 0）",
        columns: ["字段", "口径"],
        rows: [
          ["`target_count`", "当前确认任务版本要求的新增合格示范数。"],
          ["`assigned_quota`", "执行单分配数量之和；不与合格缺口简单相减。"],
          ["`reported_attempt_count` / `reported_saved_count`", "执行方声明；缺失为 `null`，0/0 是合法声明，但不替代平台登记数。"],
          ["`coverage`", "报告自身覆盖：新声明只允许 `complete`/`partial`；`unknown` 表示没有可信完整分母，不能当 0。"],
          ["`registered_attempt_count`", "已接收、去重并绑定该任务的尝试身份数（含 not_saved）。"],
          ["`delivered_count`", "原始完整文件校验并入库成功的唯一 episode 数；仅摘要/未核验不算。"],
          ["`qualified_count` / `pending_count` / `rejected_count` / `excluded_count`", "delivered 名单在观察水位的互斥分类；合格不等于已训练使用。"],
          ["`shortfall` / `surplus`", "`max(target - qualified, 0)` / `max(qualified - target, 0)`。"],
          ["`target_met`", "观察时达标，不等于任务 `completed` 或额度已释放。"],
        ],
      },
      {
        kind: "list",
        items: [
          "任务/执行单固定引用：任务 `{collection_task_id, revision, sha256}`；执行单 `{execution_order_id, revision, sha256}`。`state_version` 是并发控制，不是固定正文摘要。",
          "逐集结论：`qualified`（合格）、`pending`（待处理）、`rejected`（拒绝）、`excluded`（排除）。排除原因可多项，但 episode 只计一次。",
          "同源重复只允许一个主条目计合格，其余 delivered 记 excluded 并保留工作量；不能靠重传/换包名增加合格数。",
          "cv23 完成生命周期：`pending_acceptance` 只从 `in_progress` 进入；`resume` 返回进行中；`cancel` 只在未达标时可用，是终态且不声称设备停止。待验收期间不得新分配、新签发交接、创建/激活/丢弃修订或替换执行单；既有处置、逐条登记/交付与取消请求/确认继续。",
          "任务修订：`revisions_enabled` 时另立草稿并显式激活；旧要求、执行单与结项保留，旧合格数不自动迁移。",
          "执行单改派/取消：`order_lifecycle_enabled` 时，新执行单使用新 ID 和固定引用替换原单；取消先登记 `cancel-request`，拿到执行方回执后 `cancel-confirm`，未确认不能声称设备已停采。",
          "结项反馈：`plan_feedback_enabled` 时用 `plan-feedback/template` 取真实结项批次模板，发布反馈文件后用固定 artifact 提交；同批次同文件首次回执重放，异内容冲突。",
          "pending 回流：签发出站被证明不存在时暂存 `pending_reference`，只保存五字段 artifact pin，不计数。最终提升必须使用**同一 artifact + 新的 `Idempotency-Key`**；旧键只重放 pending 回执。",
          "观察导出：`GET .../observation/export?expected_state_version=N` 只读；版本或证据变化返回 409，不返回部分快照。下载后可交给 `sp-admin collection export` 生成 evidence/worklist。",
          "归属差异审计只追加 hold/no_credit 或 resolve/credit 记录；resolve 必须给出原执行任务/执行单与当前生效修订，服务端重读固定证据。客户端不能自填实际事实或合格结论。",
          "执行方报告汇总（`reported_done` 的 attempts/saved/coverage）只作声明展示；`report_only=true`、`affects_counts=false`，不改变设备状态或订单状态。",
          "CLI 对应：采集端 `sp collection publish-capture`、`sp upload file`、`sp package *`；交接方 `sp collection pack-return`、`sp collection verify --direction return`；平台导出用 `sp-admin collection export --input <文件> --output <目录>`。",
        ],
      },
    ],
  },

  {
    id: "lineage",
    title: "11. 血缘、导入与矛盾",
    summary:
      "血缘页回答“这条数据来自哪、被谁引用、证据是什么”。查询与报告只读；导入和矛盾处理受项目权限限制。",
    blocks: [
      {
        kind: "list",
        items: [
          "地址：`#/lineage`（查询入口）、`#/lineage/imports`（导入历史）、`#/lineage/conflicts`（矛盾列表）；详情 ID 均为 32 位小写十六进制。",
          "查询入口填写精确身份（包/版本/episode/摘要等），报告页展示来源、消费、证据和冲突；不同查询结果不互相覆盖。",
          "导入任务使用公开上传/发布 API 保存固定文件，再用血缘导入路由登记；导入只增加解析结果，不改写原始包/标注/QC。",
          "矛盾页列出同身份异内容、缺失引用或来源冲突；处理结果保留历史，不能静默删矛盾。",
          "当前侧栏分组未包含血缘入口；可直接打开地址，或从血缘页面内链接进入。需要固定入口时由页面外壳负责人补导航项。",
        ],
      },
      {
        kind: "note",
        tone: "info",
        title: "阅读顺序",
        text:
          "先看报告摘要与固定引用，再逐项打开证据；只有实际字节、摘要和引用闭包都能对上时，才把来源关系当成已核验。页面的“已解析”不等于“已确认真实采集”。",
      },
    ],
  },

  {
    id: "ai",
    title: "12. AI 辅助标注、质检与设置",
    summary:
      "AI 设置只由管理员配置端点/协议/模型参数；浏览器可临时接收用于查询模型目录的 API Key，但不会保存。保存配置不等于启用，项目激活还要单独审批。AI 标注/质检结果是辅助意见，不是正式提交或人工结论。",
    blocks: [
      {
        kind: "steps",
        items: [
          {
            title: "保存模型配置",
            detail:
              "管理员在“AI 设置”选择 OpenAI 官方或 r4.codes 命名端点。填写 Base URL 和 API Key 后可获取 `/models` 列表并选择模型，也可手填；查询不推断上下文容量。再填写协议（官方仅 Responses；r4 可选 Responses/Chat）、可选响应模型、思考等级和可选的上下文/最大输出容量。保存按 revision CAS，不发起模型推理、不产生费用。",
          },
          {
            title: "项目激活",
            detail:
              "在同一页下方选择项目与已登记 Worker，确认 R4 图像外发与运维提供的证明文件 SHA-256，并选择启用标签。启用前要求已保存配置带 `activation_sha256`、Chat 输出契约为 `prompt_json`、token 字段为 `max_tokens`、Worker 有凭据代数；任何一项缺失都禁止猜测启用。",
          },
          {
            title: "使用辅助结果",
            detail:
              "AI 标注以本地覆盖层展示，可编辑/撤销；在来源（`ai_sources/event_id`）持久化前正式提交会被阻止。AI 分段质检结果在审核工作台下方独立展示，仍需人工审核决策。",
          },
          {
            title: "管理密钥",
            detail:
              "模型目录查询的 API Key 仅用于本次 `/models` 请求：输入会遮蔽，发起请求后清空；仅通过 HTTPS 或本机回环发送，不写入配置、数据库或浏览器存储。Worker 运行时密钥仍由运维在部署机本地绑定；不要把密钥写进 URL、日志或仓库。",
          },
        ],
      },
      {
        kind: "list",
        items: [
          "r4.codes 是第三方网关：启用会把项目图像发送到 R4，画面离开本部署，必须由管理员显式确认。",
          "模型目录中的条目不代表项目已就绪；只有服务端实际保存并通过激活校验的配置才算可执行策略。",
          "AI 结果不能替代 QC 三态决策、人工 ACCEPT 或训练准入。",
          "AI Worker 使用项目专用凭据领取任务、确认调用许可并回报结果；凭据文件按 CLI `--secret-output` 管理，不进入 Web。",
        ],
      },
    ],
  },

  {
    id: "users-status",
    title: "13. 用户管理、质量开关与系统状态",
    summary:
      "用户管理只对管理员开放；系统状态是只读健康页。它们都不提供“修改历史”或“强制通过”的入口。",
    blocks: [
      {
        kind: "steps",
        items: [
          {
            title: "创建与管理用户",
            detail:
              "管理员可创建用户、设置显示名/管理员、停用账号、重置/撤销会话。高风险动作先确认；目标是当前账号时会点名提示。最后一个可用管理员不能被停用或降级。",
          },
          {
            title: "编辑项目授权",
            detail:
              "按项目勾选 `data.read`、`data.manage`、`data.convert`、`annotation.edit`、`quality.review`、`training.deliver`。显式空数组表示撤销项目授权；旧 `can_write` 只作为兼容字段。",
          },
          {
            title: "启用质量工作流",
            detail:
              "管理员在“质量工作流”启用流程；启用命令幂等，失败重试不重复下发。历史已提交标注可用“历史补检”分批接入，每批是独立命令。",
          },
          {
            title: "查看系统状态",
            detail:
              "状态页每 5 秒静默轮询存活/就绪；分别显示数据库、存储与剩余空间。被移除节点是终态，单独提示 `node_not_member`，不并入网络错误，也不自动重试被拒绝的写请求。",
          },
        ],
      },
      {
        kind: "list",
        items: [
          "系统状态只读，不执行全量扫描、修复或清理。",
          "健康接口失败只影响该卡片，其他页面照常；首页数字取不到时显示“—”，不显示 0。",
          "浏览器传输能力标签来自真实浏览器检测，不来自服务端健康状态；不支持就如实标为受限/不可用。",
        ],
      },
    ],
  },

  {
    id: "data-flow",
    title: "14. 端到端数据流与规格",
    summary:
      "一条数据从上传到训练反馈要经过固定版本、转换、标注、质检/审核、快照、外部训练和复采交接。每一步都产生新的固定身份，不能跳过证据直接宣称下一阶段完成。",
    blocks: [
      {
        kind: "table",
        caption: "主数据流：输入、输出与必须带上的身份",
        columns: ["阶段", "输入", "输出/固定证据", "不能当成"],
        rows: [
          [
            "上传",
            "本地原始文件（HDF5/MCAP/MP4 等）",
            "`upload_id`、`blob_id`、实际字节 SHA-256",
            "数据包已发布、文件已验收。",
          ],
          [
            "建包/发布",
            "已上传 Blob、清单路径/角色、元数据",
            "`package_id`、`version`、`manifest_digest`、发布头",
            "质量合格或训练准入。",
          ],
          [
            "转换",
            "固定 `package_id` + `version` + 转换器 + 参数",
            "转换 `task_id`、输出包/版本、转换报告（含 `hdf5_digest`、`lerobot_digest`）",
            "标注完成或质检通过。",
          ],
          [
            "标注提交",
            "READY LeRobot 派生包、`episode`、租约/草稿",
            "`annotation_version`、`annotation_digest`、`submission_id`、`round`；JSONL v2 版本",
            "质检合格；提交只创建轮次。",
          ],
          [
            "质检/审核",
            "已提交标注版本、QC 规则/配置/绑定/profile",
            "机器 `PASS/REVIEW/REJECT`、人工 `ACCEPT/RETURN_FOR_EDIT/ESCALATE/REJECT_DATA`、`review_id/seq`",
            "训练消费或任务成功。",
          ],
          [
            "训练快照",
            "符合准入的 episode、划分、指令、证据",
            "`snapshot_id`、`splits_sha256`、`manifest_digest`、逐集证据、冻结状态/停用记录",
            "已训练或已部署。",
          ],
          [
            "外部训练/评估",
            "冻结快照交付物",
            "`run_id`、`attempt_id`、`checkpoint_ref`、`data_usage`、`evaluation_cases`、评估配置/名单摘要",
            "平台已核验模型效果；平台只核对文件、身份、关联与覆盖。",
          ],
          [
            "主动学习",
            "已发布反馈/库存/策略/消费/评估固定文件",
            "`feedback_id+revision`、`inventory_id`、`plan_id+revision+sha256`、`proposal_digest`、`input_digest`",
            "自动复采或自动训练；必须人工确认。",
          ],
          [
            "采集交接",
            "已确认计划 `plan_ref` 或人工需求",
            "`collection_task_id+revision+sha256`、`execution_order_id+revision+sha256`、`transfer_id`、Episode `artifact`",
            "设备已停止或任务已验收。",
          ],
          [
            "结项反馈",
            "固定结项批次、已发布反馈文件、人工理由",
            "计划账本 `record_seq`、入账/结算结果、`recollection_work_items`",
            "自动生成下一轮训练或自动提升模型。",
          ],
        ],
      },
      {
        kind: "table",
        caption: "固定引用与 ID 速查",
        columns: ["名称", "格式/作用"],
        rows: [
          ["`package_id`", "32 位小写十六进制；不是名称或短 ID。"],
          ["`version`", "正整数；固定版本，不允许用 `latest` 代替。"],
          ["`manifest_digest`", "64 位小写十六进制；固定清单。"],
          ["`sha256`", "64 位小写十六进制；固定实际文件字节。"],
          ["`path`", "包内相对路径；不能为空或超长。"],
          ["`feedback_id` / revision", "报告身份 + 正整数版本；同身份同摘要重放、异摘要冲突。"],
          ["`inventory_id`", "固定库存身份；库存不是全项目数据全集。"],
          ["`plan_id` / `revision` / `sha256`", "计划确认版固定正文；`sha256` 不是 `selection_digest`。"],
          ["`proposal_digest` / `input_digest`", "建议输出与输入指纹；同输入同结果，输入变化生成新建议。"],
          ["`selection_digest`", "计划确认时冻结的选中名单摘要；人工交接的 `manifest_sha256` 必须等于它。"],
          ["`collection_task_id` / `task_id`", "前者是平台生成的不透明 ID；后者是语义任务/场景字段，不能互换。"],
          ["`state_version`", "采集任务并发控制版本；每个写操作带上一次详情返回的值。"],
          ["`transfer_id`", "1–64 位 ASCII 字母/数字/`-`/`_`，首位为字母或数字；项目内按方向唯一。"],
        ],
      },
      {
        kind: "note",
        tone: "warn",
        title: "真实 HDF5 与模拟链路要分开说",
        text:
          "`episode_386.hdf5` 可作为单条真实录制：真实原始字节、真实 Worker 转换、真实三路预览/标注/AI 质检链路可跑通。但同批的额外尝试、操作员结论、训练消费、逐案例评估和反馈登记若标为模拟，就只能验证数据流转、状态机和额度逻辑。" +
          "同一 HDF5 复制/改名不能变成多个独立来源；单源真实链路不证明现场机器人/操作员身份、USB 交接、统计充分性、模型改善或完整跨系统验收。平台不能判断生产方数据是否为模拟，页面会标“生产方声明”而不是“平台已核验”。",
      },
      {
        kind: "note",
        tone: "info",
        title: "条件级额度暂不支持",
        text:
          "当前计划与采集额度只到 `task_id`×`scene_id`；`condition_id`、`condition_ref`、`condition_target` 会被拒绝。质量、标签、场景条件可以写入诊断/交接说明，但不能据此建立独立采集额度或验收。",
      },
      {
        kind: "note",
        tone: "info",
        title: "数据流的最小闭环",
        text:
          "原始包发布 → HDF5→LeRobot 转换 → 标注提交 → QC/审核 → 训练快照冻结 → 外部训练消费/评估 → 固定反馈登记 → 主动学习计划 → 采集任务执行/验收 → 结项反馈回写。" +
          "每段都有独立证据；缺一段只能说明“尚未发生/尚未提供”，不能推断下一段已完成。",
      },
    ],
  },

  {
    id: "evidence",
    title: "15. 真实证据、模拟证据与未知/待定",
    summary:
      "平台能核对固定文件字节、身份、关联和覆盖，但通常不能判断生产方数据是否为模拟。真实 HDF5 测试证明链路可跑通，不证明现场身份、模型效果或跨系统验收。",
    blocks: [
      {
        kind: "table",
        caption: "证据级别与可主张的结论",
        columns: ["证据", "可以主张", "不能主张"],
        rows: [
          [
            "真实 HDF5 录制（如 `episode_386.hdf5`）",
            "真实文件字节可上传/转换；真实 Worker 能产出 LeRobot 派生包；预览、标注、QC 报告/曲线可在真实录制上跑通。",
            "多个独立现场示范、机器人/操作员身份、控制来源、USB 交接、模型改善、生产验收。",
          ],
          [
            "合成夹具/本地模拟链路",
            "数据流转、状态机、额度、幂等和守卫按预期工作；可复现测试。",
            "真实数据准确性、现场批次、外部训练系统行为或统计充分性。",
          ],
          [
            "生产方声明（消费、评估、成功/失败、attempts/coverage）",
            "生产方声称发生了什么；平台只核对文件、身份、关联、覆盖与摘要。",
            "平台已独立验证真实执行、模型效果或数据非模拟。",
          ],
          [
            "平台核验结果（文件字节、摘要、登记水位、当前 QC/隔离）",
            "固定引用可读、摘要一致、范围/覆盖可计算、当前质量状态可判定。",
            "样本对模型表现的因果贡献；需受控实验或同协议复测。",
          ],
        ],
      },
      {
        kind: "list",
        items: [
          "本地模拟链路：`episode_386` 已有真实 AI 标注、AI 质检和模拟反馈登记；该记录没有正式训练准入、实际消费或真实评估，因此不能作为复采正例通过。",
          "真实 HDF5 单源链路使用同一文件的真实字节；不得复制 HDF5、改文件名/尝试号/批次来伪造多个独立来源。相同 raw SHA-256 必须归入同一 `source_group_id`。",
          "离线反馈聚合标记 `producer_declaration_only=true`、`producer_identity_verified=false`、`eligible_for_auto_recollection=false`；它只作诊断，不自动触发复采，也不提升为平台确认。",
          "页面注释中的“生产方声明/平台核验”必须逐字保留：消费与逐案例评估由生产方声明，平台只核对固定文件字节、身份、关联与覆盖；平台无法判断数据是否为模拟。",
          "“已上传/已发布/已交接/已进快照/已登记”都不是质量通过；只有当前 QC/审核与训练准入证据都成立，才能进入下一步。",
        ],
      },
      {
        kind: "table",
        caption: "常见“未知/待定”的含义",
        columns: ["显示", "含义", "正确处理"],
        rows: [
          ["首页“—”", "该接口取数失败/不可用。", "不要当成 0；查看状态或重试。"],
          ["主动学习“未知”", "字段缺失、服务端未给出或当前不可读。", "不要用旧别名或目标值顶替；重新读取或补证据。"],
          ["`remaining_target=null`", "存在未确定项，无法计算可确定差额。", "显示未知；不推算缺口。"],
          ["`recollection_work_items.status=unavailable`", "扫描/分页/记录损坏导致整体失败关闭。", "不显示计数；不按零任务或已结清推断。"],
          ["采集 `coverage=unknown` / `reported_*=null`", "没有可信完整分母或没有签名报告。", "保留未知；不能按 0 或平台观测数反推。"],
          ["采集 `pending`", "已交付但仍在转换/质检/审核。", "继续处理；不计合格。"],
          ["采集 `pending_acceptance`", "现场工作登记结束，但任务未 completed。", "继续处理交付/审核；不足可 resume。"],
          ["`cancel_unconfirmed` / `cancelled`", "取消未确认/任务取消，不声称设备已停止。", "保留现场差异；补采需新建任务。"],
          ["训练 `WITHDRAWN`", "清单停用，阻断后续在线正式下载。", "保留历史；线下副本无法远程收回。"],
          ["`QC_FAILED`", "检查执行失败，不是质量拒绝。", "重试检查；不要直接 ACCEPT。"],
        ],
      },
    ],
  },

  {
    id: "idempotency",
    title: "16. 幂等、重放、并发冲突与错误处理",
    summary:
      "结果不明时复用同一个幂等键和原始正文；状态冲突先重新读取再决定。不要用新键重发同一意图，也不要在冲突后静默替换名单。",
    blocks: [
      {
        kind: "table",
        caption: "幂等与并发控制",
        columns: ["场景", "规则"],
        rows: [
          ["所有写请求", "带 `Idempotency-Key`；同项目/操作者/资源/请求指纹去重。同键同内容重放首次结果；同键异内容 409 `idempotency_conflict`。"],
          ["主动学习计划", "创建/修订/确认/取消/记录都带 `expected_revision`；确认只冻结已保存版本。"],
          ["采集任务", "除创建、回流登记和结项反馈外，每个 POST 带 `expected_state_version`；过期 409，重新读取后由人决定。"],
          ["训练快照", "更新/冻结/停用带 `expected_revision`；冻结重试不重复推进草稿修订号。"],
          ["AI 配置/项目激活", "保存/启用带 revision CAS；冲突后重新读取，读取失败则冻结保存，只允许显式刷新 revision。"],
          ["质检提交", "同一 Idempotency-Key 同内容重放原响应；响应丢失后用原键重试，不再由浏览器补发检查。"],
          ["采集 pending 回流", "首次 pending 回执不覆盖；最终提升必须同一五字段 artifact + **新**幂等键；旧键只重放 pending。"],
        ],
      },
      {
        kind: "steps",
        items: [
          {
            title: "网络失败/超时/5xx",
            detail:
              "如果不知道服务端是否已提交，使用同一个幂等键和同一正文重试。不要换新键，否则可能重复建包、重复确认、重复登记或重复计合格。",
          },
          {
            title: "明确 409 状态冲突",
            detail:
              "重新读取最新计划/任务/配置，核对差异后由人决定新动作。不要自动用旧正文覆盖，也不要在冲突后复用旧键提交不同正文。",
          },
          {
            title: "成功响应丢失",
            detail:
              "同一键重试会返回首次结果；若服务端明确返回 `idempotency_conflict`，说明同键内容已不同，重新发起新意图并换键。",
          },
          {
            title: "列表/详情冲突",
            detail:
              "计划名单、采集清单、训练成员都以服务端返回为准；页面不推算、不补齐、不用目标值替代缺失字段。",
          },
        ],
      },
      {
        kind: "table",
        caption: "常见业务码与下一步",
        columns: ["错误码", "含义", "下一步"],
        rows: [
          ["`version_conflict` / `state_version_conflict`", "计划/任务/配置已被他人推进。", "重新读取，人工核对后提交。"],
          ["`invalid_state`", "当前状态不接受该动作。", "重新读取状态，按允许动作操作。"],
          ["`evidence_changed` / `evidence_unavailable`", "固定证据在读取/提交间变化或不可读。", "补齐/重新固定证据，再建立新版本或新观察。"],
          ["`invalid_evidence` / `invalid_artifact`", "固定引用或文件内容不满足要求。", "核对五项引用、摘要与文件字段，不猜字段。"],
          ["`recollection_conflict`", "同任务×场景已有未处置承诺/采集工作。", "先结清/合并，不重复分配同一缺口。"],
          ["`recollection_quota_exceeded`", "同一承诺累计分配超过计划目标。", "核对计划目标与已分配量，不能静默超额。"],
          ["`active_recollection_pending`", "同任务×场景有正在执行的复采承诺。", "先结清或结算采集任务，再取消计划。"],
          ["`preview_evidence_limit`", "预览读取的固定证据超限。", "拆分/减少引用后重试，不截断后声称完整。"],
          ["`cluster_version_too_old`", "集群尚未全部支持该能力。", "等待成员升级；不要用 `>=` 推断支持。"],
          ["`database_unavailable`", "元数据尚未跟上主节点。", "稍后重试；不要伪造成功。"],
          ["`forbidden` / `not_found`", "无权限/不存在（跨项目按不存在处理）。", "检查项目、权限与登录状态；不要复用旧项目令牌。"],
        ],
      },
    ],
  },

  {
    id: "troubleshooting",
    title: "17. 常见问题与操作边界",
    summary:
      "先分清是权限、能力、状态、证据还是 Worker/部署问题。页面上的空、未知、待定和失败都有明确含义，不能用一个“重试”掩盖。",
    blocks: [
      {
        kind: "terms",
        items: [
          {
            term: "看不到上传/转换/标注/审核按钮",
            detail:
              "先看当前项目权限与能力位；只读项目不会显示写入口。服务端仍会复核，不能靠改前端绕过。",
          },
          {
            term: "转换一直排队",
            detail:
              "任务接口可用但无 Worker 领取。检查转换 Worker 部署与凭据；不要反复创建同一任务。",
          },
          {
            term: "标注页只读/编辑锁定",
            detail:
              "可能被他人持有租约、质量能力不可用、预览未就绪或项目无写权限。按页面给出的原因处理，不自动抢锁。",
          },
          {
            term: "审核页没有待处理",
            detail:
              "检查当前项目和状态页签；只列当前页/当前状态，不能把空列表当成全项目没有任务。",
          },
          {
            term: "训练清单冻结失败",
            detail:
              "逐条看 `details.blockers`：QC 过期、审核未终结、控制证据不足、同源冲突或分组不足都可能阻断。不要删成员凑数。",
          },
          {
            term: "主动学习确认冲突",
            detail:
              "先重新读取计划与固定证据。提案计划确认会重跑预览；证据变化或范围冲突返回 409，不能静默替换名单。",
          },
          {
            term: "采集计数与现场不一致",
            detail:
              "页面显示最近一次观察，不是实时状态。先“刷新计数/重新全量核算”，再看待处理、未交付、待处理回流和排除项；不要按缺口直接重复派单。",
          },
          {
            term: "浏览器无法上传/下载",
            detail:
              "检查 HTTPS 与 Chrome/Edge 目录能力；受限模式只能单文件保存。必要时改用 CLI 传输并保留摘要。",
          },
        ],
      },
      {
        kind: "note",
        tone: "warn",
        title: "平台不会自动做的事",
        text:
          "不会自动训练、自动部署、自动派发采集、自动排班、自动补采、自动结项、自动解除隔离或自动批准 AI 结果。" +
          "所有这类动作都需要人工确认或由外部系统执行后再以固定证据回流。",
      },
      {
        kind: "list",
        items: [
          "不要用“最新版本”替代固定版本；不要在摘要不一致时继续引用。",
          "不要把上传成功、转换成功、QC REVIEW、训练快照包含、任务 target_met 当成同一件事。",
          "不要修改已确认计划/已冻结快照/已发布清单来“修正”历史；应新建修订或新版本并保留旧证据。",
          "不要删除或覆盖仍被训练快照、计划或质检引用的版本；服务端会拒绝，历史必须可追溯。",
          "现场身份、机器人控制、USB 介质、真实混合版本滚动升级和模型效果仍需独立验收；本机/合成验证不能替代。",
        ],
      },
    ],
  },

  {
    id: "glossary",
    title: "18. 术语表",
    summary: "统一本手册中的缩写与口径，避免把平台记录当成现场事实。",
    blocks: [
      {
        kind: "terms",
        items: [
          { term: "Blob", detail: "平台按内容寻址保存的文件对象；上传成功只代表 Blob 已存在。" },
          { term: "Manifest", detail: "版本的清单，固定路径、角色、Blob 与摘要；发布后不可改。" },
          { term: "READY 派生包", detail: "由 HDF5 经 `hdf5-to-lerobot-v3` 转换并发布的 LeRobot 版本，带双摘要和 episode 映射，才可进入标注/QC。" },
          { term: "annotation_digest", detail: "某 episode 已提交 JSONL 的内容摘要；QC、审核、快照都按它固定版本。" },
          { term: "QC 轮次", detail: "一次标注提交触发的自动检查流转；重试执行不增加返工轮次，重新提交才进入新一轮。" },
          { term: "训练快照", detail: "固定成员、版本、证据与划分的不可变集合；不是训练运行，也不代表实际消费。" },
          { term: "producer declaration", detail: "外部训练/采集方声明的消费、评估、成功或尝试数；平台只核对文件、身份、关联与覆盖。" },
          { term: "selection_digest", detail: "计划确认时冻结的选中名单摘要；与计划正文 `sha256` 不同。" },
          { term: "plan_ref", detail: "已确认计划的 `{plan_id, revision, sha256}`；采集任务承接复采提案时必须使用它。" },
          { term: "state_version", detail: "采集任务的并发控制版本；每次写操作带上一次详情返回的值。" },
          { term: "pending_reference", detail: "签发出站尚不存在时的回流暂存回执；保存五字段 artifact，不计数，最终提升需同一 artifact + 新幂等键。" },
          { term: "unknown", detail: "没有可信、完整或可读的值；不能按 0、目标值或旧别名顶替。" },
        ],
      },
    ],
  },
];

/** 把任意块拼成可搜索文本；表格按单元格、步骤按标题与说明展开。 */
export function manualBlockText(block: ManualBlock): string {
  switch (block.kind) {
    case "paragraph":
      return block.text;
    case "list":
      return block.items.join(" ");
    case "steps":
      return block.items.map((item) => `${item.title} ${item.detail}`).join(" ");
    case "table":
      return [block.caption ?? "", block.columns.join(" "), ...block.rows.map((row) => row.join(" "))].join(" ");
    case "note":
      return `${block.title} ${block.text}`;
    case "terms":
      return block.items.map((item) => `${item.term} ${item.detail}`).join(" ");
    default:
      return "";
  }
}

/** 单节全文，供搜索与测试使用。 */
export function manualSectionText(section: ManualSection): string {
  return [section.title, section.summary, ...section.blocks.map(manualBlockText)].join(" ");
}

/**
 * 按关键词过滤章节；大小写不敏感，空查询返回全部章节。
 *
 * 只过滤到章节粒度：命中后整节展示，避免把步骤/表格切碎后失去上下文。
 */
export function filterManualSections(
  sections: readonly ManualSection[],
  strQuery: string,
): ManualSection[] {
  const strNeedle = strQuery.trim().toLocaleLowerCase();
  if (strNeedle === "") return [...sections];
  return sections.filter((section) => manualSectionText(section).toLocaleLowerCase().includes(strNeedle));
}

/** 稳定的页内锚点 ID；不使用 hash 路由地址，避免与 `#/...` 冲突。 */
export function manualAnchorId(strPrefix: string, strSectionId: string): string {
  return `${strPrefix}-${strSectionId}`;
}
