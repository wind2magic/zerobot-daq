/**
 * 证据详情（§7.1、§15.2 的 /lineage/evidence/:id）。
 *
 * - 展示生产者声明、记录摘要、校验维度（integrity/consistency）、源文件定位与
 *   首次/当前接收时间、修订与人工处理历史。
 * - 源文件当前可读性来自 availability（每次读取重新核查），与已登记事实分开：
 *   文件删除不删除历史摘要关系。
 * - 原始文件继续经既有固定版本/Blob API 获取；本页不读取文件字节，也不把缺失当成功。
 */

import { useEffect, useRef, useState } from "react";
import { isLineageNotFound, type LineageEvidenceRecord } from "../../api/lineage";
import {
  availabilityLabel,
  consistencyLabel,
  createRequestGeneration,
  evidenceEventLabel,
  formatTimestamp,
  integrityLabel,
  shortHex,
} from "./model";
import {
  LineageErrorNotice,
  LoadingCard,
  Mark,
  useLineageClient,
  type LineagePageContext,
} from "./shared";
import styles from "./lineage.module.css";

/**
 * 证据页。
 *
 * @param lineage 连接/会话上下文。
 * @param evidenceId 32 位小写十六进制 evidence_id。
 */
export function LineageEvidencePage({
  lineage,
  evidenceId,
}: {
  lineage: LineagePageContext;
  evidenceId: string;
}) {
  const client = useLineageClient(lineage);
  const [record, setRecord] = useState<LineageEvidenceRecord | null>(null);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<unknown>(null);
  const [nReload, setNReload] = useState(0);
  const genRef = useRef(createRequestGeneration());

  useEffect(() => {
    const token = genRef.current.begin();
    let bCancelled = false;
    setLoading(true);
    setError(null);
    client
      .getEvidence(evidenceId)
      .then((next) => {
        if (bCancelled || !genRef.current.isCurrent(token)) return;
        setRecord(next);
        setLoading(false);
      })
      .catch((e: unknown) => {
        if (bCancelled || !genRef.current.isCurrent(token)) return;
        setError(e);
        setLoading(false);
      });
    return () => {
      bCancelled = true;
    };
  }, [client, evidenceId, nReload]);

  const header = (
    <div className="page-head">
      <h1>血缘证据</h1>
      <p className="lede">
        证据是平台按固定来源保存的声明与校验记录；文件当前可读性另由 availability
        表示，二者不能互相替代。
      </p>
      <p className={styles.codeLine}>
        <a href="#/lineage">← 查询入口</a>
        {" · "}
        <a href="#/lineage/imports">导入任务</a>
        {" · "}
        <a href="#/lineage/conflicts">矛盾列表</a>
      </p>
    </div>
  );

  if (loading && record === null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <LoadingCard text="正在读取证据…" />
      </div>
    );
  }

  if (error !== null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        {isLineageNotFound(error) && (
          <p className={styles.hint}>证据不存在或当前项目不可见（权限每次重新核验）。</p>
        )}
        <LineageErrorNotice
          error={error}
          title="读取证据失败"
          onRetry={() => setNReload((n) => n + 1)}
        />
      </div>
    );
  }

  if (record === null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <p className={styles.hint}>没有证据数据。</p>
      </div>
    );
  }

  const source = record.source;
  const locatorText =
    source.locator.kind === "json_pointer"
      ? `JSON Pointer ${source.locator.value === "" ? "（整个对象）" : source.locator.value}`
      : `JSONL 第 ${source.locator.value} 行`;

  return (
    <div className={`page ${styles.page}`}>
      {header}

      <section className="card" aria-labelledby="lineage-evidence-identity">
        <div className={styles.sectionHead}>
          <h2 id="lineage-evidence-identity">声明与身份</h2>
          <div className={styles.markRow}>
            <Mark mark={integrityLabel(record.integrity)} />
            <Mark mark={consistencyLabel(record.consistency)} />
            <Mark mark={availabilityLabel(record.availability.state)} />
          </div>
        </div>
        <p className={styles.codeLine}>{record.evidence_id}</p>
        <dl className={styles.formGrid}>
          <div>
            <dt className={styles.summaryLabel}>记录类型 / 业务身份</dt>
            <dd>
              {record.record_type}
              <div className={styles.codeLine}>{record.record_id}</div>
            </dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>生产者</dt>
            <dd>
              {record.producer.component}
              <div className={styles.subtle}>版本 {record.producer.version}</div>
            </dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>记录摘要</dt>
            <dd className={styles.codeLine}>{record.record_sha256}</dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>首次 / 最近接收</dt>
            <dd>
              {formatTimestamp(record.first_received_at)}
              <div className={styles.subtle}>最近 {formatTimestamp(record.last_received_at)}</div>
            </dd>
          </div>
        </dl>
        {record.availability.reason !== null && (
          <p className={styles.hint}>可读性说明：{record.availability.reason}</p>
        )}
      </section>

      <section className="card" aria-labelledby="lineage-evidence-source">
        <div className={styles.sectionHead}>
          <h2 id="lineage-evidence-source">来源引用与定位</h2>
          <span className={styles.hint}>
            源文件继续经既有固定版本/Blob API 获取；本页不读取文件字节，也不把摘要比对当作内容可信认证。
          </span>
        </div>
        {record.source_ref !== null ? (
          <dl className={styles.formGrid}>
            <div>
              <dt className={styles.summaryLabel}>source_ref（固定包版本）</dt>
              <dd className={styles.codeLine}>
                package {record.source_ref.package_id} v{record.source_ref.version}
                <div className={styles.subtle}>manifest {record.source_ref.manifest_digest}</div>
              </dd>
            </div>
            <div>
              <dt className={styles.summaryLabel}>source</dt>
              <dd className={styles.codeLine}>
                {source.path}
                <div className={styles.subtle}>{locatorText}</div>
                <div className={styles.subtle}>文件摘要 {source.sha256}</div>
              </dd>
            </div>
          </dl>
        ) : (
          <dl className={styles.formGrid}>
            <div>
              <dt className={styles.summaryLabel}>native_ref（平台固定副本）</dt>
              <dd className={styles.codeLine}>
                {record.native_ref === null ? "未知" : JSON.stringify(record.native_ref)}
              </dd>
            </div>
            <div>
              <dt className={styles.summaryLabel}>source</dt>
              <dd className={styles.codeLine}>
                {source.path}
                <div className={styles.subtle}>{locatorText}</div>
                <div className={styles.subtle}>副本摘要 {source.sha256}</div>
              </dd>
            </div>
          </dl>
        )}
        {record.availability.state !== "available" && (
          <p className={styles.notice}>
            当前文件状态为 {record.availability.state}：已登记的事实与摘要关系仍保留；
            不能据此把本条证据显示成“文件可读”或“记录已删除”。文件删除属于审计回执，
            不改变历史报告与图关系。
          </p>
        )}
      </section>

      <section className="card" aria-labelledby="lineage-evidence-history">
        <div className={styles.sectionHead}>
          <h2 id="lineage-evidence-history">修订与处理历史</h2>
          <span className={styles.hint}>
            历史按登记水位排序；人工决定只改变后续水位的结论，不改写旧报告。
          </span>
        </div>
        {record.history.length === 0 ? (
          <p className={styles.hint}>没有额外历史事件（仅首次接收）。</p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">证据历史：登记水位、事件、时间、操作者与理由</caption>
              <thead>
                <tr>
                  <th scope="col">registration_seq</th>
                  <th scope="col">事件</th>
                  <th scope="col">时间</th>
                  <th scope="col">操作者</th>
                  <th scope="col">理由</th>
                </tr>
              </thead>
              <tbody>
                {record.history.map((entry) => (
                  <tr key={`${entry.registration_seq}|${entry.event}|${entry.at}`}>
                    <td>{entry.registration_seq}</td>
                    <td>{evidenceEventLabel(entry.event)}</td>
                    <td>{formatTimestamp(entry.at)}</td>
                    <td className={styles.codeLine}>{entry.actor_id}</td>
                    <td>{entry.reason ?? "无"}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        )}
      </section>

      <section className="card">
        <div className={styles.sectionHead}>
          <h2>相关处理入口</h2>
        </div>
        <p className={styles.hint}>
          {record.consistency === "conflict"
            ? "本条证据处于冲突状态：请到矛盾列表查看双方声明与人工决定；处理只影响新水位结论。"
            : "需要核对其他来源的同一主体时，可从报告中的关系端点进入对应证据。"}
        </p>
        <div className={styles.actions}>
          <a href="#/lineage/conflicts">矛盾列表</a>
          <a href="#/lineage/imports">导入任务</a>
          <a href="#/lineage">新查询</a>
        </div>
        <p className={styles.subtle}>evidence_id {shortHex(record.evidence_id, 16)}</p>
      </section>
    </div>
  );
}
