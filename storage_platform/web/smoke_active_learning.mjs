// Browser contract smoke. Backend evidence/admission and durability are tested separately.
// Run: cd web && node smoke_active_learning.mjs
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import { chromium } from "playwright-core";
import { createServer } from "vite";

const prefix = "/v1/active-learning";
const project = "1".repeat(32);
const planId = "3".repeat(32);
const inventoryId = "4".repeat(32);
const reportId = "eval-01";
const baselineId = "baseline|previous";
const observedAt = "2026-11-25T12:00:00Z";
const feedback = {
  feedback_id: reportId, revision: 1, source_kind: "offline_validation",
  dataset_role: "validation", plannable: true, group_count: 1, gap_count: 0,
  groups: [{ task_id: "pick", scene_id: "table", sample_counts: { episodes: 8 },
    raw_metrics: [{ name: "joint_mae", value: 0.12, unit: "rad" }] }],
};
const list = (items) => ({ items, next_cursor: null });
const vite = await createServer({ root: fileURLToPath(new URL(".", import.meta.url)),
  logLevel: "error", server: { host: "127.0.0.1", port: 0 } });
let browser;

async function scenario({ enabled, canWrite }) {
  const page = await browser.newPage({ viewport: { width: 1440, height: 1050 } });
  page.setDefaultTimeout(20_000);
  const errors = [];
  const reads = [];
  const writes = [];
  const storedRecords = [];
  let plan;
  page.on("pageerror", (error) => errors.push(String(error)));
  await page.route("**/v1/**", async (route) => {
    const req = route.request();
    const { pathname } = new URL(req.url());
    const send = (body, status = 200) => route.fulfill({ status,
      contentType: "application/json", body: JSON.stringify(body) });
    if (pathname.startsWith("/v1/auth/")) {
      return send({ user: { id: "2".repeat(32), username: "planner", display_name: "规划员" },
        projects: [{ project_id: project, name: "主动学习测试", can_write: canWrite,
          permissions: canWrite ? ["data.read", "data.manage"] : ["data.read"] }],
        current_project_id: project, csrf_token: "csrf-al",
        expires_at: new Date(Date.now() + 900_000).toISOString() });
    }
    if (!pathname.startsWith(prefix)) return send(list([]));
    const suffix = pathname.slice(prefix.length);
    if (req.method() === "GET") {
      reads.push(suffix);
      if (suffix === "/capability") return send({ enabled, feedback_inspection_enabled: true });
      if (suffix === "/feedback") return send(list([feedback, { ...feedback, feedback_id: baselineId, revision: 3 }]));
      if (suffix === "/inventories") return send(list([{ inventory_id: inventoryId, observed_at: observedAt }]));
      if (suffix === "/plans") return send(list(plan ? [plan] : []));
      if (suffix === `/plans/${planId}` && plan) return send(plan);
    } else {
      writes.push({ suffix, headers: req.headers(), body: req.postDataJSON() });
      const body = writes.at(-1).body;
      if (suffix === "/plans" && canWrite) {
        plan = { ...body, plan_id: planId, revision: 1, confirmed_revision: 0, status: "draft",
          selection_digest: "a".repeat(64), groups: [{ ...body.groups[0], status: "complete",
            selected_count: 1, annotation_shortfall: 1,
            selected: [{ episode_id: "selected-episode", selection_rank: 1, reason: "batch_round_robin" }],
            exclusions: [], reuse_recommendations: [] }] };
        return send(plan, 201);
      }
      if (suffix === `/plans/${planId}/confirm` && canWrite && plan) {
        plan = { ...plan, status: "confirmed", confirmed_revision: 1, revision_confirmed: true, recollection_progress: [{
          task_id: "pick", scene_id: "table", recollection_target: 5, qualified_count: 1, historical_qualified_count: 1,
          current_valid_count: 0, current_invalid_count: 0, current_unknown_count: 1, current_remaining_target: null,
          remaining_target: null, historical_remaining_target: 4,
        }] };
        return send(plan);
      }
      if (suffix === `/plans/${planId}/records` && canWrite && plan?.status === "confirmed") {
        if (body.kind === "recollection_recheck") {
          const recheck = { ...body, record_seq: 3, seq: 3, target_record_seq: 2, checked_at: observedAt,
            checks: [{ episode_id: "recollected-episode", status: "unknown" }], unknown_count: 1,
            valid_count: 0, invalid_count: 0, counts_toward_target: false };
          const progress = plan.recollection_progress[0];
          storedRecords.push(recheck);
          plan = { ...plan, records: [...storedRecords], recollection_progress: [{ ...progress,
            current_invalid_count: 0, current_unknown_count: 1, current_remaining_count: 0,
            current_remaining_target: null, remaining_target: null }] };
          return send(recheck);
        }
        const receipt = { ...body, seq: 1, appended_at: observedAt, counts_toward_target: false };
        storedRecords.push(receipt, { seq: 2, kind: "recollection", counts_toward_target: true,
          credit: { credited: [{ episode_id: "recollected-episode" }] }, appended_at: observedAt });
        plan = { ...plan, records: [...storedRecords] };
        return send(receipt);
      }
    }
    return send({ error: { code: "not_found", message: `Unexpected ${req.method()} ${suffix}` } }, 404);
  });
  await page.goto(`http://127.0.0.1:${vite.httpServer.address().port}/#/active-learning`,
    { waitUntil: "domcontentloaded", timeout: 30_000 });
  return { page, reads, writes, errors, storedRecords };
}

try {
  await vite.listen();
  browser = await chromium.launch({ channel: "chromium-headless-shell", headless: true,
    args: ["--no-sandbox", "--disable-dev-shm-usage"] });

  const disabled = await scenario({ enabled: false, canWrite: true });
  await disabled.page.getByRole("heading", { name: "主动学习工作流尚未开启" }).waitFor();
  assert.deepEqual([...new Set(disabled.reads)], ["/capability"]);
  assert.deepEqual(disabled.writes, []);
  assert.deepEqual(disabled.errors, []);
  await disabled.page.close();
  console.log("PASS explicit capability off: no workflow reads or writes");

  const reader = await scenario({ enabled: true, canWrite: false });
  await reader.page.getByRole("heading", { name: "只读权限" }).waitFor();
  await reader.page.getByText(reportId, { exact: true }).waitFor();
  assert.equal(await reader.page.getByRole("button", { name: "登记报告", exact: true }).count(), 0);
  assert.deepEqual(reader.writes, []);
  assert.deepEqual(reader.errors, []);
  await reader.page.close();
  console.log("PASS read-only project member: evidence visible, registration unavailable");

  const writer = await scenario({ enabled: true, canWrite: true });
  const { page, storedRecords } = writer;
  await page.getByLabel("计划使用的库存").selectOption(inventoryId);
  const reportRow = page.getByRole("listitem").filter({ hasText: reportId });
  await reportRow.getByRole("checkbox").check();
  await reportRow.getByRole("button", { name: "展开任务×场景", exact: true }).click();
  await page.getByText("0.12", { exact: false }).waitFor();
  await page.getByRole("button", { name: "加入草稿", exact: true }).click();
  await page.getByLabel("判断", { exact: true }).selectOption("regressed");
  await page.getByLabel("比较依据").selectOption(`${baselineId}|3`);
  await page.getByLabel("判断理由").fill("按场景人工核对关节误差");
  await page.getByLabel("标注额度", { exact: true }).fill("2");
  await page.getByLabel("复采目标", { exact: true }).fill("5");
  await page.getByRole("button", { name: "生成计划草稿", exact: true }).click();
  assert.deepEqual(writer.writes, []);
  await page.getByRole("alertdialog").getByRole("button", { name: "生成草稿", exact: true }).click();
  await page.getByText("selected-episode", { exact: false }).waitFor();
  const create = writer.writes[0];
  assert.equal(create.body.expected_revision, 0);
  assert.equal(create.body.groups[0].annotation_quota, 2);
  assert.equal(create.body.groups[0].recollection_target, 5);
  assert.deepEqual(create.body.groups[0].assessment.compare_to, { feedback_id: baselineId, revision: 3 });
  await page.getByLabel("确认说明").fill("已核对固定候选和额度缺口");
  const confirm = page.getByRole("button", { name: "确认并冻结", exact: true });
  await page.getByLabel("标注额度", { exact: true }).fill("3");
  assert.equal(await confirm.isEnabled(), false, "must save manual edits before confirmation");
  await page.getByLabel("标注额度", { exact: true }).fill("2");
  await confirm.click();
  assert.equal(writer.writes.length, 1);
  await page.getByRole("alertdialog").getByRole("button", { name: "确认计划", exact: true }).click();
  await page.getByText("计划已确认并冻结。交接请另行登记，不自动派发。", { exact: true }).waitFor();
  await page.getByText(/历史入账\s*1/).waitFor();
  await page.getByText(/距当前目标\s*未知/).waitFor();
  await page.getByLabel("交接接收方").fill("离线标注负责人");
  await page.getByLabel("记录说明").fill("人工交接固定候选名单");
  await page.getByRole("button", { name: "登记人工交接", exact: true }).click();
  assert.equal(writer.writes.length, 2);
  const handover = page.getByRole("alertdialog", { name: "登记人工交接？" });
  await handover.getByRole("button", { name: "追加记录", exact: true }).click();
  await page.getByText("记录已追加（第 1 条），绑定第 1 版。", { exact: true }).waitFor();
  assert.deepEqual(writer.writes.map(({ suffix }) => suffix), ["/plans", `/plans/${planId}/confirm`, `/plans/${planId}/records`]);
  for (const write of writer.writes) {
    assert.equal(write.headers["x-project-id"], project);
    assert.equal(write.headers["x-csrf-token"], "csrf-al");
    assert.ok(write.headers["idempotency-key"]);
  }
  assert.equal(writer.writes[1].body.expected_revision, 1);
  assert.deepEqual(writer.writes[2].body, { expected_revision: 1, kind: "handover", reason: "人工交接固定候选名单",
    handover: { work_type: "annotation", recipient: "离线标注负责人", manifest_sha256: "a".repeat(64) } });
  const originalRecords = [{ ...writer.writes[2].body, seq: 1, appended_at: observedAt, counts_toward_target: false },
    { seq: 2, kind: "recollection", counts_toward_target: true,
      credit: { credited: [{ episode_id: "recollected-episode" }] }, appended_at: observedAt }];
  await page.getByRole("button", { name: "复核这条交付", exact: true }).click();
  await page.getByLabel("复核原因").fill("审批已撤销，核对当前有效数");
  await page.getByRole("button", { name: "提交复核", exact: true }).click();
  await page.getByRole("alertdialog", { name: "复核这条复采交付？" })
    .getByRole("button", { name: "提交复核", exact: true }).click();
  await page.getByText(/已追加复采复核/).waitFor();
  await page.getByText(/复核第 2 条交付 · 当前有效 0 · 当前失效 0 · 当前未知 1/).waitFor();
  await page.getByText(/距当前目标\s*未知/).waitFor();
  assert.equal(storedRecords.length, originalRecords.length + 1);
  assert.deepEqual(storedRecords.slice(0, originalRecords.length), originalRecords);
  assert.deepEqual(writer.writes[3].body, { expected_revision: 1, record_seq: 2,
    kind: "recollection_recheck", reason: "审批已撤销，核对当前有效数" });
  assert.deepEqual(writer.errors, []);
  console.log("PASS writer: independent quotas, exact confirmation, pinned handover and separate recheck progress");
} finally {
  await browser?.close();
  await vite.close();
}
