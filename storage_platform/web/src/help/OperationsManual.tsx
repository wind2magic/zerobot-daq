/**
 * 应用内「操作说明」内容组件。
 *
 * 本组件只负责内容呈现：标题、目录、页内定位、搜索过滤与语义化区块。
 * 打开/关闭（抽屉、对话框、页面路由）由父级负责；这里不创建 dialog、不监听 Escape、
 * 不修改全局导航或 hash 路由。
 *
 * 页内锚点使用按钮 + `scrollIntoView`，不使用 `href="#..."`：应用本身以 hash 路由，
 * 写 hash 链接会把“跳到章节”变成“切到另一个页面”。
 */

import { useId, useMemo, useState, type ReactNode } from "react";
import {
  filterManualSections,
  kManualIntro,
  kManualSections,
  kManualTitle,
  kManualVersion,
  manualAnchorId,
  type ManualBlock,
  type ManualSection,
} from "./operationsManual";
import styles from "./operationsManual.module.css";

/** 速查卡的固定文案；只放本组件可显示的短句，完整流程仍在下方章节。 */
const kQuickConnection: { strItem: string; strSpec: string }[] = [
  {
    strItem: "API 端点",
    strSpec:
      "顶栏“连接…”或登录页“服务端点设置…”；留空 = 同源，经 Web 服务器/开发代理转发 `/v1` 与 `/health`。端点存 sessionStorage，不存账号密码。",
  },
  {
    strItem: "登录/会话",
    strSpec:
      "用户名 + 密码登录；浏览器用 HttpOnly Cookie，程序会话用 Bearer。Cookie 写操作需 CSRF；401 清理会话，不自动重放写请求。",
  },
  {
    strItem: "当前项目",
    strSpec:
      "顶栏项目切换器只列登录响应下发的项目，不能手填项目 ID。没有项目时数据页不渲染；切项目会重挂资源页并清空旧草稿、租约与缓存。",
  },
  {
    strItem: "权限前置",
    strSpec:
      "查看 `data.read`；上传/建包/采集/主动学习写 `data.manage`；转换 `data.convert`；标注 `annotation.edit`；审核/抽样 `quality.review`；训练/复采提案 `training.deliver`；管理员旁路全部。",
  },
];

const kQuickModules: { strModule: string; strConfig: string; strEvidence: string }[] = [
  {
    strModule: "上传/建包",
    strConfig:
      "浏览器用 Chrome/Edge 目录写入能力；文件夹上传后每个文件夹作为一个数据包，全部文件以 `raw` 进入清单。至少一个 `raw`；清单路径/角色发布后不可改。",
    strEvidence:
      "`upload_id`、`blob_id` → `package_id`、`version`、`manifest_digest`；文件 `sha256` 必须等于实际字节。上传/发布不等于质量或训练准入。",
  },
  {
    strModule: "转换 Worker",
    strConfig:
      "需要已部署转换 Worker；正式内转用 `hdf5-to-lerobot-v3`，输入固定为已发布原始版本。报告固定采集器、机器人 profile、mapping、标定、URDF/frame 与转换器版本。",
    strEvidence:
      "`provenance.hdf5_digest` = 原始 HDF5 实际摘要；`provenance.lerobot_digest` = 派生内容摘要；`episode_map` 唯一映射集号。缺报告/摘要不进入 READY。",
  },
  {
    strModule: "标注",
    strConfig:
      "`annotation.edit` + 质量能力 `enabled`（cv7+）。输入必须是 READY LeRobot 派生包；选择 `package_id` + `version` + `episode`。标签用活动 `label_id`；预览未就绪先“准备预览”。",
    strEvidence:
      "发布 JSONL v2 新标注版本，返回 `annotation_version`、`annotation_digest`、`submission_id`、`round`；提交即创建 QC 轮次。",
  },
  {
    strModule: "QC/审核",
    strConfig:
      "`quality.review`；质量流程启用；配置用 `quality/config/v1`（cv9/cv10）；Worker 用 `lerobot-event-qc`。审核必须对应同一被检版本与 QC 引用。",
    strEvidence:
      "机器 `PASS/REVIEW/REJECT`；人工 `ACCEPT/RETURN_FOR_EDIT/ESCALATE/REJECT_DATA`。绑定含 `annotation_digest`、`qc_ref`、规则/本体/模板/profile/标定版本；过期需重跑。",
  },
  {
    strModule: "训练冻结",
    strConfig:
      "`training.deliver`；成员逐项为 `{package_id, episode_index}` 并固定所选版本。输入角色沿用 `OBSERVATION`/`ACTION_TARGET`/`INSTRUCTION`/`ANNOTATION_TARGET`；只选符合准入的 episode。",
    strEvidence:
      "`snapshot_id`；划分按批次/同源组 union，目标 80/10/10、种子 42，不帧随机、不拆组；三个集合非空才正式评估。冻结后成员不可改。",
  },
  {
    strModule: "反馈/主动学习",
    strConfig:
      "报告/库存/策略/评估证据先上传并发布为固定 artifact。复采预览四字段：`feedback_ref {feedback_id, revision}`、`input_artifact`、`inventory_id`、`policy_ref`。",
    strEvidence:
      "返回 `input_digest`、`proposal_digest`。cv41 承接 `recollect_demo`（复采），cv43 承接 `annotate_existing`（待标注）；采集任务承接用 `plan_ref {plan_id, revision, sha256}`，不是 `selection_digest`。",
  },
  {
    strModule: "采集任务",
    strConfig:
      "`data.manage` + 项目写权限；`plan_ref` 或人工需求；任务 `{collection_task_id, revision, sha256}`；执行单 `{execution_order_id, revision, sha256}`、`operator_id`、`robot_id`、`allocated_count`；交接 `transfer_id`。",
    strEvidence:
      "Episode 五项 artifact；`state_version` 做 CAS；结项 `closure_id`/`observed_at`/`counts`；计划反馈 `batch_id` + artifact + `reason` + `record_seq`。平台不控制机器人。",
  },
];

const kQuickRecorderFacts: { strFact: string; strRequirement: string }[] = [
  {
    strFact: "稳定身份",
    strRequirement:
      "生产方给出稳定 `robot_id`、`collection_batch_id`、`episode_id`（如 robot/batch/attempt）与 `attempt_index`；文件名不是全局 ID，改名不能换身份。",
  },
  {
    strFact: "时间",
    strRequirement:
      "`started_at`/`ended_at` 用源时间；另有 `retention_expires_at`、`occurred_at`、平台 `received_at`。缺失写未知，不回退文件 mtime。",
  },
  {
    strFact: "保存状态",
    strRequirement:
      "`recording_status=saved/not_saved`；只有正常保存的完整原始文件可交付；未保存只留摘要/日志，不回流临时 HDF5。",
  },
  {
    strFact: "操作员结果",
    strRequirement:
      "`outcome=success/failure/partial_success/ambiguous/null`，来源 `operator` 并记录 `marked_by`/`marked_at`；与录制器 `result=success`（仅表示保存）分开。",
  },
  {
    strFact: "控制覆盖",
    strRequirement:
      "要求 `mode=teleop_only`、`coverage=complete`、无自主区间、无接管；`control.evidence_ref` 必须实际可读并校验字节。自填 `teleop_only` 不足以证明。",
  },
  {
    strFact: "运行时会话",
    strRequirement:
      "`--session` 必须绑定到该尝试；缺失或未绑定写 `identity_status=missing`。`--control` 只有覆盖整个尝试且首个切换不晚于 `started_at` 才记 `coverage=complete`。",
  },
  {
    strFact: "原始 SHA / 同源",
    strRequirement:
      "`source_group_id` 必须等于原始 HDF5 实际 SHA-256。同一 raw SHA 的不同文件名、派生片段、重复导入都是同一来源，不能当多个独立示范。",
  },
];

const kQuickDataSpecs: { strItem: string; strSpec: string }[] = [
  {
    strItem: "固定 artifact",
    strSpec:
      "`{package_id, version, manifest_digest, path, sha256}`：包 32 位小写十六进制、版本正整数、摘要 64 位小写十六进制、`path` 包内相对路径。服务端按实际字节复核。",
  },
  {
    strItem: "清单/版本",
    strSpec:
      "版本清单条目固定 `path`、`role`（`raw`/`auxiliary`/`annotation`）、`blob_id`；发布后不可改。版本发布要求至少一个 `raw`；`manifest_digest` 固定清单。",
  },
  {
    strItem: "HDF5/raw",
    strSpec:
      "HDF5 必须是原始包的 `raw` 条目；文件 `sha256` = 实际字节；`source_group_id` = 该 raw SHA。原始 HDF5 只作血缘锚点，不是训练输入；`raw_hdf5_included=false` 时导出排除 `.hdf5/.h5`。",
  },
  {
    strItem: "LeRobot/转换",
    strSpec:
      "派生包 `source` 指向原始包/版本；`conversion/report.json` 含 `hdf5_digest`、`lerobot_digest`、唯一 `episode_map`。缺任一项不进入 READY；拒绝外部链接/外部 VDS。",
  },
  {
    strItem: "标注 JSONL v2",
    strSpec:
      "`annotations/lerobot_events/v2/episode-NNNNNN.jsonl`；首行 `record:\"episode\"`（`episode_index`、`ontology_version`、`instruction`、`outcome`、`failures[]`）；事件行有 `event_id`、`kind`、`label_id`、`start_us`/`end_us`、`note`、`attrs`。",
  },
  {
    strItem: "QC 报告/绑定",
    strSpec:
      "报告 `qc/index.json`、`qc/sampling.json`（可缺失）；决策 `PASS/REVIEW/REJECT`；绑定覆盖 `hdf5_digest`、`lerobot_digest`、`raw_digest`、`episode_index`、`annotation_digest`、`ontology_version`、`binding_digest`、模板/规则/提取器/profile/标定版本。",
  },
  {
    strItem: "训练快照",
    strSpec:
      "`snapshot_id` 固定成员、版本、证据与划分；`snapshot.json`、`splits.json`、`instructions.jsonl`、`manifests/`、`evidence/`、`transfer.json`、`checksums.sha256`。`splits_sha256` 固定划分。",
  },
];

const kQuickCaveats: { strTitle: string; strText: string }[] = [
  {
    strTitle: "未知不是 0",
    strText:
      "缺字段、读取失败或不可读显示“未知”/`null`/`—`，不能按 0、目标值或旧别名顶替；`remaining_target=null`、`coverage=unknown`、`reported_*=null` 都保留未知。只有服务端明确返回 0 才是 0（0/0 的 complete 报告合法）。",
  },
  {
    strTitle: "幂等与重试",
    strText:
      "写请求同一意图复用同一 `Idempotency-Key` 与同一正文；同键异内容 409。状态冲突先重新读取。采集 pending 最终提升必须同一五项 artifact + 新键。切换端点/项目会取消在途传输，不静默续跑。",
  },
  {
    strTitle: "真实 vs 模拟",
    strText:
      "`episode_386.hdf5` 的真实字节/真实 Worker/真实标注与 AI 质检链路可跑通；同批邻近尝试、操作员结论、训练消费、逐案例评估和反馈若标为模拟，只证明流转与额度逻辑，不证明现场身份、USB、统计充分性、模型改善或跨系统验收。",
  },
  {
    strTitle: "同源唯一 / 条件额度",
    strText:
      "同一 raw SHA 的复制、改名、派生片段不能变成多个独立来源。当前额度只到 `task_id`×`scene_id`；`condition_id`/`condition_ref`/`condition_target` 暂不支持，条件只作诊断证据。",
  },
];

const kQuickDocs: string[] = [
  "docs/api.md",
  "docs/cli.md",
  "docs/annotation-data-contract.md",
  "docs/annotation-quality-delivery-workflow.md",
  "docs/training-pipeline-design.md",
  "docs/active-learning-workflow-contract.md",
  "docs/active-learning-recollection-design.md",
  "docs/collection-task-management-design.md",
  "docs/online-episode-feedback-design.md",
];

function QuickSpecs() {
  return (
    <section className={styles.quickSpecs} aria-labelledby="operations-manual-quick-specs">
      <div>
        <h2 className={styles.quickTitle} id="operations-manual-quick-specs">
          接入配置与数据规格（速查）
        </h2>
        <p className={styles.quickIntro}>
          先把连接、权限和固定引用对上，再操作模块。以下为主文内联的最低要求；完整流程见下方章节，
          仓库文档只作补充。
        </p>
      </div>

      <h3 className={styles.quickSubtitle}>1. 连接与权限</h3>
      <ul className={styles.quickList}>
        {kQuickConnection.map((jsItem) => (
          <li key={jsItem.strItem}>
            <strong>{jsItem.strItem}：</strong>
            <Inline text={jsItem.strSpec} />
          </li>
        ))}
      </ul>

      <h3 className={styles.quickSubtitle}>2. 模块接入配置</h3>
      <div className={styles.tableWrap}>
        <table className={styles.table}>
          <thead>
            <tr>
              <th scope="col">模块</th>
              <th scope="col">必填配置 / 固定引用</th>
              <th scope="col">产物 / 校验</th>
            </tr>
          </thead>
          <tbody>
            {kQuickModules.map((jsItem) => (
              <tr key={jsItem.strModule}>
                <td><strong>{jsItem.strModule}</strong></td>
                <td><Inline text={jsItem.strConfig} /></td>
                <td><Inline text={jsItem.strEvidence} /></td>
              </tr>
            ))}
          </tbody>
        </table>
      </div>

      <h3 className={styles.quickSubtitle}>3. 录制事实与文件规格</h3>
      <ul className={styles.quickList}>
        {kQuickRecorderFacts.map((jsItem) => (
          <li key={jsItem.strFact}>
            <strong>{jsItem.strFact}：</strong>
            <Inline text={jsItem.strRequirement} />
          </li>
        ))}
      </ul>
      <div className={styles.tableWrap}>
        <table className={styles.table}>
          <thead>
            <tr>
              <th scope="col">规格项</th>
              <th scope="col">具体标识 / 文件 / 摘要</th>
            </tr>
          </thead>
          <tbody>
            {kQuickDataSpecs.map((jsItem) => (
              <tr key={jsItem.strItem}>
                <td><strong>{jsItem.strItem}</strong></td>
                <td><Inline text={jsItem.strSpec} /></td>
              </tr>
            ))}
          </tbody>
        </table>
      </div>

      {kQuickCaveats.map((jsItem) => (
        <p className={styles.quickCaveat} key={jsItem.strTitle}>
          <strong>{jsItem.strTitle}：</strong>
          <Inline text={jsItem.strText} />
        </p>
      ))}

      <p className={styles.docRefs}>
        补充文档（仓库内；主文已内联，部署未提供静态 docs 时链接可能不可用）：{" "}
        {kQuickDocs.map((strDoc, nIndex) => (
          <span key={strDoc}>
            {nIndex > 0 && "、"}
            <a
              href={`./docs/${strDoc.replace(/^docs\//, "")}`}
              target="_blank"
              rel="noreferrer"
            >
              {strDoc}
            </a>
          </span>
        ))}
      </p>
    </section>
  );
}

/** 把 `code` 反引号片段渲染成 `code`，其余保持纯文本（搜索仍按原始文本匹配）。 */
function Inline({ text }: { text: string }) {
  const arrParts = text.split(/(`[^`]+`)/g);
  return (
    <>
      {arrParts.map((strPart, nIndex) => {
        if (strPart.startsWith("`") && strPart.endsWith("`") && strPart.length > 2) {
          return <code key={nIndex}>{strPart.slice(1, -1)}</code>;
        }
        return <span key={nIndex}>{strPart}</span>;
      })}
    </>
  );
}

function ManualBlockView({ block }: { block: ManualBlock }) {
  switch (block.kind) {
    case "paragraph":
      return (
        <p className={styles.paragraph}>
          <Inline text={block.text} />
        </p>
      );
    case "list":
      return block.ordered === true ? (
        <ol className={styles.list}>
          {block.items.map((strItem, nIndex) => (
            <li key={nIndex}><Inline text={strItem} /></li>
          ))}
        </ol>
      ) : (
        <ul className={styles.list}>
          {block.items.map((strItem, nIndex) => (
            <li key={nIndex}><Inline text={strItem} /></li>
          ))}
        </ul>
      );
    case "steps":
      return (
        <ol className={styles.steps}>
          {block.items.map((jsStep, nIndex) => (
            <li key={nIndex}>
              <strong className={styles.stepTitle}><Inline text={jsStep.title} /></strong>
              <p className={styles.stepDetail}><Inline text={jsStep.detail} /></p>
            </li>
          ))}
        </ol>
      );
    case "table":
      return (
        <div className={styles.tableWrap}>
          <table className={styles.table}>
            {block.caption !== undefined && <caption className={styles.tableCaption}><Inline text={block.caption} /></caption>}
            <thead>
              <tr>
                {block.columns.map((strColumn, nIndex) => (
                  <th key={nIndex} scope="col"><Inline text={strColumn} /></th>
                ))}
              </tr>
            </thead>
            <tbody>
              {block.rows.map((arrRow, nRow) => (
                <tr key={nRow}>
                  {arrRow.map((strCell, nCell) => (
                    <td key={nCell}><Inline text={strCell} /></td>
                  ))}
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      );
    case "note":
      return (
        <aside
          className={styles.note + (block.tone === "warn" ? ` ${styles.noteWarn}` : "")}
          role="note"
        >
          <strong className={styles.noteTitle}><Inline text={block.title} /></strong>
          <p className={styles.noteText}><Inline text={block.text} /></p>
        </aside>
      );
    case "terms":
      return (
        <dl className={styles.terms}>
          {block.items.map((jsItem, nIndex) => (
            <div className={styles.termRow} key={nIndex}>
              <dt><Inline text={jsItem.term} /></dt>
              <dd><Inline text={jsItem.detail} /></dd>
            </div>
          ))}
        </dl>
      );
    default:
      return null;
  }
}

export interface OperationsManualProps {
  /** 页内锚点前缀；同一页面渲染多份时请显式传入不同值。 */
  strIdPrefix?: string;
  /** 是否显示标题与版本说明；父级已有标题时可关闭。 */
  bShowTitle?: boolean;
  /** 是否显示搜索框。 */
  bShowSearch?: boolean;
  /** 额外类名，仅用于父级布局，不覆盖内容样式。 */
  className?: string;
}

/**
 * 渲染完整操作说明。
 *
 * 搜索只过滤章节粒度：命中后整节显示，避免步骤/表格被切碎后失去上下文。
 * 目录与“回到目录”按钮都不写 hash，避免干扰应用路由。
 */
export function OperationsManual({
  strIdPrefix,
  bShowTitle = true,
  bShowSearch = true,
  className,
}: OperationsManualProps) {
  const strAuto = useId();
  const strPrefix = strIdPrefix ?? `om-${strAuto.replace(/[^A-Za-z0-9_-]/g, "")}`;
  const strTocId = manualAnchorId(strPrefix, "toc");
  const [strQuery, setStrQuery] = useState("");
  const vVisible = useMemo(
    () => filterManualSections(kManualSections, strQuery),
    [strQuery],
  );

  const goTo = (strElementId: string) => {
    const el = document.getElementById(strElementId);
    if (el === null) return;
    el.scrollIntoView({ block: "start" });
    el.focus({ preventScroll: true });
  };

  return (
    <article className={styles.manual + (className !== undefined ? ` ${className}` : "")} aria-label={kManualTitle}>
      {bShowTitle && (
        <header className={styles.header}>
          <h1 className={styles.title}>{kManualTitle}</h1>
          <p className={styles.meta}>{kManualVersion}</p>
          <p className={styles.intro}>{kManualIntro}</p>
        </header>
      )}

      <QuickSpecs />

      {bShowSearch && (
        <div className={styles.searchRow}>
          <label className={styles.searchField}>
            <span>搜索说明</span>
            <input
              type="search"
              value={strQuery}
              placeholder="例如：manifest_digest、待验收、复采、幂等"
              onChange={(evtChange) => setStrQuery(evtChange.target.value)}
            />
          </label>
          <span className={styles.searchResult} role="status" aria-live="polite">
            {strQuery.trim() === ""
              ? `共 ${kManualSections.length} 节`
              : `匹配 ${vVisible.length} / ${kManualSections.length} 节`}
          </span>
          {strQuery !== "" && (
            <button type="button" className={styles.clearButton} onClick={() => setStrQuery("")}>
              清空搜索
            </button>
          )}
        </div>
      )}

      <nav className={styles.toc} aria-label="操作说明目录" id={strTocId} tabIndex={-1}>
        <h2 className={styles.tocTitle}>目录</h2>
        {vVisible.length === 0 ? (
          <p className={styles.empty} role="status">没有匹配的章节。可换关键词，或清空搜索查看全部。</p>
        ) : (
          <ol className={styles.tocList}>
            {vVisible.map((jsSection) => (
              <li key={jsSection.id}>
                <button
                  type="button"
                  className={styles.tocLink}
                  onClick={() => goTo(manualAnchorId(strPrefix, jsSection.id))}
                >
                  <span className={styles.tocLabel}><Inline text={jsSection.title} /></span>
                  <span className={styles.tocSummary}><Inline text={jsSection.summary} /></span>
                </button>
              </li>
            ))}
          </ol>
        )}
      </nav>

      {vVisible.length === 0 ? (
        <section className={styles.section} aria-label="无匹配结果">
          <p className={styles.paragraph}>
            当前搜索没有匹配到章节。你可以清空搜索，或换用更短的词（例如“计划”“复核”“摘要”）。
          </p>
        </section>
      ) : (
        vVisible.map((jsSection) => (
          <ManualSectionView
            key={jsSection.id}
            jsSection={jsSection}
            strAnchor={manualAnchorId(strPrefix, jsSection.id)}
            fnBack={() => goTo(strTocId)}
          />
        ))
      )}
    </article>
  );
}

function ManualSectionView({
  jsSection,
  strAnchor,
  fnBack,
}: {
  jsSection: ManualSection;
  strAnchor: string;
  fnBack: () => void;
}) {
  return (
    <section className={styles.section} aria-labelledby={strAnchor}>
      <div className={styles.sectionHead}>
        <h2 className={styles.sectionTitle} id={strAnchor} tabIndex={-1}>
          <Inline text={jsSection.title} />
        </h2>
        <button type="button" className={styles.backToToc} onClick={fnBack}>
          ↑ 目录
        </button>
      </div>
      <p className={styles.sectionSummary}><Inline text={jsSection.summary} /></p>
      {jsSection.blocks.map((jsBlock, nIndex) => (
        <ManualBlockView key={nIndex} block={jsBlock} />
      ))}
    </section>
  );
}

/** 供父级在页面内直接复用分区渲染（当前组件内部使用）。 */
export function OperationsManualSection({
  section,
  strAnchor,
  bShowBack = false,
  fnBack,
}: {
  section: ManualSection;
  strAnchor: string;
  bShowBack?: boolean;
  fnBack?: () => void;
}): ReactNode {
  return (
    <section className={styles.section} aria-labelledby={strAnchor}>
      <div className={styles.sectionHead}>
        <h2 className={styles.sectionTitle} id={strAnchor} tabIndex={-1}>
          <Inline text={section.title} />
        </h2>
        {bShowBack && fnBack !== undefined && (
          <button type="button" className={styles.backToToc} onClick={fnBack}>↑ 目录</button>
        )}
      </div>
      <p className={styles.sectionSummary}><Inline text={section.summary} /></p>
      {section.blocks.map((jsBlock, nIndex) => (
        <ManualBlockView key={nIndex} block={jsBlock} />
      ))}
    </section>
  );
}
