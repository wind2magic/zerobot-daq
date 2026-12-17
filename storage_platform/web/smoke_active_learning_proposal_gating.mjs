// Browser contract smoke：复采（cv=41）与待标注（cv=43）提案承接分开门控。
// Run: cd web && node smoke_active_learning_proposal_gating.mjs
//
// 固定四件事：
// 1. 只有 cv=41 时：新采建议可承接，待标注建议不给入口但诊断照常显示；
// 2. 两者都有时：待标注承接正文是「额度为正、复采目标 0」，且不带类别字段；
// 3. 两个字段都缺（缺字段=未开启）：两个入口都不出现，只读预览仍可用；
// 4. 人工草稿的标注额度不经过固定提案，不受这两个字段影响。
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import { chromium } from "playwright-core";
import { createServer } from "vite";

const prefix = "/v1/active-learning";
const project = "1".repeat(32);
const planId = "3".repeat(32);
const inventoryId = "4".repeat(32);
const reportId = "eval-01";
const observedAt = "2026-11-25T12:00:00Z";
const artifact = (strPath) => ({ package_id: "5".repeat(32), version: 1,
  manifest_digest: "6".repeat(64), path: strPath, sha256: "7".repeat(64) });
const inputArtifact = artifact("inputs/train-index.json");
const policyArtifact = artifact("policy/recollection-v1.json");
const feedback = { feedback_id: reportId, revision: 1, source_kind: "offline_validation",
  dataset_role: "validation", plannable: true, group_count: 2, gap_count: 0,
  groups: [{ task_id: "pick", scene_id: "table", sample_counts: { episodes: 8 },
    raw_metrics: [{ name: "joint_mae", value: 0.12, unit: "rad" }] }] };
const preview = {
  schema_version: 1, algorithm: "recollection_rules_v1",
  input_digest: "c".repeat(64), observed_state_digest: "d".repeat(64),
  evidence_status: { complete: true, reasons: [] },
  decision: "annotate_existing", reason_codes: [], proposal_digest: "e".repeat(64), proposal_id: "proposal-1",
  evidence_refs: [{ ...inputArtifact, kind: "recollection_input", byte_validation: "passed" }],
  groups: [
    { task_id: "pick", scene_id: "table", decision: "annotate_existing", weak: true,
      can_generate_request: false, reason_codes: ["pending_annotation_inventory"],
      counts: { pending_annotation_sources: 3, suggested_new_qualified_count: 0,
        training_coverage_target: 10, consumed_sources: 6, coverage_gap: 4 },
      inventory: { status: "complete", active_recollection: false, reuse_recommendations: [],
        pending_annotation_candidates: [{ episode_id: "ep-1" }, { episode_id: "ep-2" }, { episode_id: "ep-3" }] },
      input_digest: "c".repeat(64), proposal_digest: "f".repeat(64) },
    { task_id: "place", scene_id: "shelf", decision: "recollect_demo", weak: true,
      can_generate_request: true, reason_codes: ["coverage_gap", "new_collection_required"],
      counts: { suggested_new_qualified_count: 4, pending_annotation_sources: 0, coverage_gap: 4 },
      inventory: { status: "complete", active_recollection: false },
      acquisition_spec: { instruction: "按固定策略新采 4 条", counting_unit: "episode" },
      acceptance_spec: { task_id: "place", scene_id: "shelf", min_success_rate: 0.9 },
      followup_evaluation: { same_protocol: true },
      input_digest: "c".repeat(64), proposal_digest: "a".repeat(64) },
  ],
};
const list = (items) => ({ items, next_cursor: null });

const vite = await createServer({ root: fileURLToPath(new URL(".", import.meta.url)),
  logLevel: "error", server: { host: "127.0.0.1", port: 0 } });
let browser;

async function scenario(capability) {
  const page = await browser.newPage({ viewport: { width: 1440, height: 1200 } });
  page.setDefaultTimeout(20_000);
  const errors = [];
  const writes = [];
  page.on("pageerror", (error) => errors.push(String(error)));
  await page.route("**/v1/**", async (route) => {
    const req = route.request();
    const { pathname } = new URL(req.url());
    const send = (body, status = 200) => route.fulfill({ status,
      contentType: "application/json", body: JSON.stringify(body) });
    if (pathname.startsWith("/v1/auth/")) {
      return send({ user: { id: "2".repeat(32), username: "planner", display_name: "规划员" },
        projects: [{ project_id: project, name: "主动学习测试", can_write: true,
          permissions: ["data.read", "data.manage", "training.deliver"] }],
        current_project_id: project, csrf_token: "csrf-al",
        expires_at: new Date(Date.now() + 900_000).toISOString() });
    }
    if (!pathname.startsWith(prefix)) return send(list([]));
    const suffix = pathname.slice(prefix.length);
    if (req.method() === "GET") {
      if (suffix === "/capability") return send(capability);
      if (suffix === "/feedback") return send(list([feedback]));
      if (suffix === "/inventories") return send(list([{ inventory_id: inventoryId, observed_at: observedAt }]));
      if (suffix === "/plans") return send(list([]));
      return send({ error: { code: "not_found", message: `Unexpected GET ${suffix}` } }, 404);
    }
    writes.push({ suffix, body: req.postDataJSON() });
    if (suffix === "/recollection-preview") return send(preview);
    if (suffix === "/plans") {
      const body = writes.at(-1).body;
      return send({ ...body, plan_id: planId, revision: 1, confirmed_revision: 0, status: "draft",
        selection_digest: "b".repeat(64) }, 201);
    }
    return send({ error: { code: "not_found", message: `Unexpected ${req.method()} ${suffix}` } }, 404);
  });
  await page.goto(`http://127.0.0.1:${vite.httpServer.address().port}/#/active-learning`,
    { waitUntil: "domcontentloaded", timeout: 30_000 });
  return { page, writes, errors };
}

/** 填好预览表单并生成只读预览；预览本身不写任何东西。 */
async function runPreview(page) {
  await page.getByLabel("预览使用的报告").selectOption(`${reportId}|1`);
  await page.getByLabel("预览使用的库存").selectOption(inventoryId);
  await page.getByLabel("训练输入文件固定引用（JSON）").fill(JSON.stringify(inputArtifact));
  await page.getByLabel("复采分析策略文件固定引用（JSON）").fill(JSON.stringify(policyArtifact));
  await page.getByRole("button", { name: "生成复采预览", exact: true }).click();
  await page.getByText("预览已生成（只读计算）：没有创建计划，也没有占用采集额度。", { exact: true }).waitFor();
}

const annotateCard = (page) => page.locator("li").filter({ hasText: "承接待标注建议" });
const recollectCard = (page) => page.locator("li").filter({ hasText: "承接新采建议" });

try {
  await vite.listen();
  browser = await chromium.launch({ channel: "chromium-headless-shell", headless: true,
    args: ["--no-sandbox", "--disable-dev-shm-usage"] });

  // 1) 只有 cv=41：新采可承接，待标注不给入口但诊断照常显示。
  const cv41 = await scenario({ enabled: true, recollection_proposal_enabled: true });
  await runPreview(cv41.page);
  assert.deepEqual(cv41.writes.map(({ suffix }) => suffix), ["/recollection-preview"],
    "预览是只读计算：没有创建计划");
  assert.equal(await recollectCard(cv41.page).getByRole("button", { name: "承接为计划草稿" }).count(), 1,
    "cv=41：新采建议给出承接入口");
  assert.equal(await annotateCard(cv41.page).getByRole("button", { name: "承接为计划草稿" }).count(), 0,
    "缺 cv=43：待标注建议不给承接入口");
  await annotateCard(cv41.page).getByText(/命令版本 43/).first().waitFor();
  // 诊断没有被能力门控藏起来：决策徽标、原因码、计数与待标注候选都还在。
  await annotateCard(cv41.page).getByText("先标注现有库存").first().waitFor();
  await annotateCard(cv41.page).getByText(/存在待标注库存/).first().waitFor();
  await annotateCard(cv41.page).getByText(/待标注来源/).first().waitFor();
  await annotateCard(cv41.page).getByText(/库存候选（复用 0 · 待标注 3/).first().waitFor();
  assert.deepEqual(cv41.errors, []);
  await cv41.page.close();
  console.log("PASS cv=41 only: 新采可承接，待标注无入口且诊断完整");

  // 2) cv=41 + cv=43：待标注承接正文「额度为正、目标 0」，不带类别字段。
  const both = await scenario({ enabled: true, recollection_proposal_enabled: true,
    recollection_annotation_proposal_enabled: true });
  await runPreview(both.page);
  await annotateCard(both.page).getByRole("button", { name: "承接为计划草稿" }).click();
  await both.page.getByLabel("承接的待标注额度").fill("2");
  await both.page.getByLabel("承接理由").fill("已核对三个待标注候选与覆盖缺口");
  await both.page.getByRole("button", { name: "创建草稿", exact: true }).first().click();
  await both.page.getByRole("alertdialog", { name: "承接这份待标注建议为计划草稿？" })
    .getByRole("button", { name: "创建草稿", exact: true }).click();
  await both.page.getByText(/已按固定提案创建草稿（第 1 版）/).waitFor();
  const jsAdopt = both.writes.at(-1);
  assert.equal(jsAdopt.suffix, "/plans");
  assert.equal(jsAdopt.body.groups.length, 1);
  assert.equal(jsAdopt.body.groups[0].task_id, "pick");
  assert.equal(jsAdopt.body.groups[0].annotation_quota, 2, "待标注承接给出标注额度");
  assert.equal(jsAdopt.body.groups[0].recollection_target, 0, "待标注承接复采目标固定 0");
  assert.equal(jsAdopt.body.groups[0].assessment.kind, "weak");
  assert.deepEqual(jsAdopt.body.proposal_ref.preview, {
    feedback_ref: { feedback_id: reportId, revision: 1 },
    input_artifact: inputArtifact, inventory_id: inventoryId, policy_ref: policyArtifact,
  }, "proposal_ref.preview 原样回传四字段请求");
  for (const strKey of Object.keys(jsAdopt.body)) {
    assert.ok(!["recommendation_kind", "proposal_action", "action", "category"].includes(strKey),
      `承接正文不带类别字段（发现 ${strKey}）`);
  }
  assert.deepEqual(both.errors, []);
  await both.page.close();
  console.log("PASS cv=41+cv=43: 待标注承接正文额度为正、目标 0、无类别字段");

  // 3) 两个字段都缺：缺字段=未开启；只读预览仍然可用。
  const none = await scenario({ enabled: true });
  await runPreview(none.page);
  assert.equal(await none.page.getByRole("button", { name: "承接为计划草稿" }).count(), 0,
    "缺字段即未开启：任何承接入口都不出现");
  await annotateCard(none.page).getByText(/命令版本 43/).first().waitFor();
  await recollectCard(none.page).getByText(/命令版本 41/).first().waitFor();
  await annotateCard(none.page).getByText("先标注现有库存").first().waitFor();
  assert.deepEqual(none.writes.map(({ suffix }) => suffix), ["/recollection-preview"]);
  assert.deepEqual(none.errors, []);
  await none.page.close();
  console.log("PASS 能力字段缺失: 入口全部关闭，预览与诊断仍可用");

  // 4) 人工草稿的标注额度不经过固定提案：两个字段都缺时仍可提交。
  const manual = await scenario({ enabled: true });
  const { page } = manual;
  await page.getByLabel("计划使用的库存").selectOption(inventoryId);
  const reportRow = page.getByRole("listitem").filter({ hasText: reportId });
  await reportRow.getByRole("checkbox").check();
  await reportRow.getByRole("button", { name: "展开任务×场景", exact: true }).click();
  await page.getByRole("button", { name: "加入草稿", exact: true }).click();
  await page.getByLabel("判断", { exact: true }).selectOption("weak");
  await page.getByLabel("判断理由").fill("按场景人工核对关节误差");
  await page.getByLabel("标注额度", { exact: true }).fill("2");
  await page.getByLabel("复采目标", { exact: true }).fill("0");
  await page.getByRole("button", { name: "生成计划草稿", exact: true }).click();
  await page.getByRole("alertdialog").getByRole("button", { name: "生成草稿", exact: true }).click();
  const jsManual = manual.writes.at(-1);
  assert.equal(jsManual.suffix, "/plans");
  assert.equal(jsManual.body.groups[0].annotation_quota, 2, "人工标注额度不受提案能力影响");
  assert.equal(jsManual.body.groups[0].recollection_target, 0);
  assert.equal(jsManual.body.proposal_ref, undefined, "人工草稿不带固定提案引用");
  assert.deepEqual(manual.errors, []);
  await manual.page.close();
  console.log("PASS 人工草稿: 标注额度与复采目标照常提交，不受 cv=41/cv=43 影响");
} finally {
  await browser?.close();
  await vite.close();
}
