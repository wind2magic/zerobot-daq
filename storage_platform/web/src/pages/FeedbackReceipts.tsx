import { useEffect, useState } from "react";
import { describeApiError, type ApiClient, type PackagePage, type PackageSummary } from "../api/client";

const kKind = "online_feedback_receipt";
const kMaxReceiptBytes = 64 * 1024 * 1024;
const kStatus: Record<string, string> = {
  complete: "完整", partial: "部分接收", imported: "已导入",
  already_received: "已接收", summary_received: "已接收摘要", logs_received: "已接收日志",
  pending_full: "待补全", conflict: "冲突", missing: "缺失",
  checksum_failed: "校验失败", publish_failed: "发布失败",
};

function record(value: unknown): Record<string, unknown> {
  return value !== null && typeof value === "object" && !Array.isArray(value)
    ? value as Record<string, unknown> : {};
}

function text(value: unknown): string {
  return typeof value === "string" ? value : "";
}

function reasons(value: unknown): string[] {
  return Array.isArray(value) ? value.map((issue) => text(record(issue).reason)).filter(Boolean) : [];
}

function PackageLink({ id, version }: { id: unknown; version: unknown }) {
  if (typeof id !== "string" || !/^[0-9a-f]{32}$/.test(id) ||
      typeof version !== "number" || !Number.isSafeInteger(version) || version < 1) return <>—</>;
  return <a href={`#/package/${id}/${version}`}>{id} v{version}</a>;
}

function ReceiptDetail({ api, pkg }: { api: ApiClient; pkg: PackageSummary }) {
  const [receipt, setReceipt] = useState<Record<string, unknown> | null>(null);
  const [error, setError] = useState("");

  useEffect(() => {
    const controller = new AbortController();
    void (async () => {
      try {
        const version = await api.getVersion(pkg.package_id, pkg.version, controller.signal);
        const tags = version.manifest?.metadata.tags;
        const entry = version.manifest?.entries.find((item) => item.path === "receipt.json" && item.role === "raw");
        if (version.state !== "PUBLISHED" || tags?.kind !== kKind || !entry) {
          throw new Error("固定版本缺少线上反馈回执");
        }
        const bytes = await api.getBlobBytes(entry.blob_id, {
          signal: controller.signal, maxBytes: kMaxReceiptBytes,
        });
        const value = record(JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(bytes)));
        if (value.schema_version !== 1 || value.kind !== kKind || value.transfer_id !== tags.transfer_id ||
            value.manifest_sha256 !== tags.manifest_sha256 || !Array.isArray(value.items)) {
          throw new Error("回执格式或清单身份不匹配");
        }
        if (!controller.signal.aborted) setReceipt(value);
      } catch (err) {
        if (!controller.signal.aborted) setError(describeApiError(err));
      }
    })();
    return () => controller.abort();
  }, [api, pkg]);

  if (error) return <p role="alert">{error}</p>;
  if (!receipt) return <p role="status">正在读取回执…</p>;
  const items = (receipt.items as unknown[]).map(record);
  const pending = items.filter((item) => item.receipt_status === "pending_full").length;
  const conflicts = items.filter((item) => item.receipt_status === "conflict" ||
    (Array.isArray(item.issues) && item.issues.some((issue) => record(issue).status === "conflict"))).length;
  const batchIssues = reasons(receipt.batch_issues);
  const batchStatus = text(receipt.batch_status);
  return <div className="card">
    <h2>{text(receipt.transfer_id)}</h2>
    <p>{kStatus[batchStatus] ?? batchStatus} · {items.length} 集 · 待补全 {pending} · 冲突 {conflicts}</p>
    <p>回执版本 <PackageLink id={pkg.package_id} version={pkg.version} /></p>
    {batchIssues.length > 0 && <p>批次问题：{batchIssues.join("、")}</p>}
    <div className="table-wrap">
      <table>
        <thead><tr><th>Episode</th><th>回执状态</th><th>问题</th><th>原始包版本</th></tr></thead>
        <tbody>{items.map((item, index) => {
          const status = text(item.receipt_status);
          const raw = record(item.raw);
          return <tr key={`${text(item.episode_id)}:${index}`}>
            <td>{text(item.episode_id) || "—"}</td><td>{(kStatus[status] ?? status) || "—"}</td>
            <td>{reasons(item.issues).join("、") || "—"}</td>
            <td><PackageLink id={raw.package_id} version={raw.version} /></td>
          </tr>;
        })}</tbody>
      </table>
    </div>
  </div>;
}

export function FeedbackReceiptsPage({ api }: { api: ApiClient }) {
  const [transferId, setTransferId] = useState("");
  const [query, setQuery] = useState({ transferId: "", cursors: [] as string[] });
  const [page, setPage] = useState<PackagePage | null>(null);
  const [selected, setSelected] = useState<PackageSummary | null>(null);
  const [error, setError] = useState("");

  useEffect(() => {
    const controller = new AbortController();
    setPage(null);
    setSelected(null);
    setError("");
    const tags: Record<string, string> = { kind: kKind };
    if (query.transferId) tags.transfer_id = query.transferId;
    void api.listPackages({ tags, limit: 50, cursor: query.cursors[query.cursors.length - 1], signal: controller.signal })
      .then((result) => { if (!controller.signal.aborted) setPage(result); })
      .catch((err: unknown) => { if (!controller.signal.aborted) setError(describeApiError(err)); });
    return () => controller.abort();
  }, [api, query]);

  return <section>
    <h1>线上反馈回执</h1>
    <form onSubmit={(event) => {
      event.preventDefault();
      setQuery({ transferId: transferId.trim(), cursors: [] });
    }}>
      <label>批次 ID <input value={transferId} onChange={(event) => setTransferId(event.target.value)} maxLength={64} /></label>{" "}
      <button type="submit">查询</button>
    </form>
    {error && <p role="alert">{error}</p>}
    {!page && !error && <p role="status">正在查询已发布回执…</p>}
    {page?.items.length === 0 && <p>当前页没有匹配的回执。</p>}
    {page && page.items.length > 0 && <div className="table-wrap">
      <table>
        <thead><tr><th>批次 ID</th><th>发布时间</th><th>回执版本</th></tr></thead>
        <tbody>{page.items.map((pkg) => <tr key={pkg.package_id}>
          <td>{pkg.tags.transfer_id || "—"}</td><td>{pkg.published_at || "—"}</td>
          <td><button type="button" aria-pressed={selected?.package_id === pkg.package_id}
            onClick={() => setSelected(pkg)}>查看回执 v{pkg.version}</button></td>
        </tr>)}</tbody>
      </table>
    </div>}
    <nav aria-label="回执分页">
      <button type="button" disabled={query.cursors.length === 0} onClick={() =>
        setQuery({ ...query, cursors: query.cursors.slice(0, -1) })}>上一页</button>{" "}
      <button type="button" disabled={!page?.next_cursor} onClick={() => {
        if (page?.next_cursor) setQuery({ ...query, cursors: [...query.cursors, page.next_cursor] });
      }}>下一页</button>
    </nav>
    {selected && <ReceiptDetail key={`${selected.package_id}:${selected.version}`} api={api} pkg={selected} />}
  </section>;
}
