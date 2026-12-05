// 质检转运的纯函数契约：请求体身份、问题分页补齐与审核作用域比对。
//
// 用 esbuild 把 TS 纯函数编译成 ESM 后直接调用，不依赖浏览器；问题分页还需要验证
// `ApiClient.qualityIssues` 真正组出的请求行，故 client.ts 用 tsc 单独编译一份。
// 运行：node web/test_quality_action_payload.mjs
import { build } from "esbuild";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = dirname(fileURLToPath(import.meta.url));
const result = await build({
  entryPoints: [join(kRoot, "src/quality/actionPayload.ts")],
  bundle: true, write: false, format: "esm", platform: "neutral",
});
const code = result.outputFiles[0].text;
const modUrl = "data:text/javascript;base64," + Buffer.from(code).toString("base64");
const {
  buildQualityActionPayload, collectCompleteness, collectMustHandlePage, createMustHandleCollect,
  filterFlowActions, finishMustHandleCollect, isFlowNotRetryable, issuesQcRefQuery,
  mustHandleDecl, nextIssuesCursor, reviewScopeKey, stableQcRefText,
  selectInlineMustHandle, validateInlineMustRows,
} = await import(modUrl);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

console.log("质检动作请求体");
const jsFlow = { revision: 7, round: 2, generation: 3,
                 qc_ref: { package_id: "qc", version: 1, report_sha256: "a".repeat(64) } };
const jsPayload = buildQualityActionPayload(jsFlow, "lease-1", "原因",
                                            { decision: "ACCEPT", issue_resolutions: [] });
check(jsPayload.generation === 3, "新版 payload 带 generation");
check(jsPayload.expected_revision === 7 && jsPayload.round === 2,
      "expected_revision/round 原样透传");
check(jsPayload.lease_token === "lease-1" && jsPayload.reason === "原因",
      "租约与原因原样透传");
check(JSON.stringify(jsPayload.qc_ref) === JSON.stringify(jsFlow.qc_ref),
      "qc_ref 不被前端改写");
check(jsPayload.decision === "ACCEPT" && Array.isArray(jsPayload.issue_resolutions),
      "动作 body 合并且不丢字段");
const jsLegacy = buildQualityActionPayload({ revision: 1, round: 1 }, null, "");
check(!("generation" in jsLegacy), "旧流转没有 generation 时不伪造字段");
check(jsLegacy.lease_token === "" && jsLegacy.qc_ref !== undefined,
      "缺省租约/报告身份给空值，不抛错");
check(buildQualityActionPayload(jsFlow, null, "", { generation: 99 }).generation === 3,
      "generation 以流转身份为准，body 不能覆盖");

console.log("问题分页的 qc_ref 与游标");
const strSha = "b".repeat(64);
check(issuesQcRefQuery({ report_sha256: strSha }) === strSha,
      "只取 64 位十六进制摘要作为查询值");
check(issuesQcRefQuery({ report_sha256: "B".repeat(64) }) === null, "大写摘要不合法");
check(issuesQcRefQuery({ report_sha256: "b".repeat(63) }) === null, "长度不符不合法");
check(issuesQcRefQuery({ package_id: "qc", version: 1 }) === null,
      "缺摘要返回 null，不退回整个对象");
check(issuesQcRefQuery(undefined) === null, "无 qc_ref 返回 null");
check(nextIssuesCursor({ next_cursor: "C2" }) === "C2", "非空游标继续翻页");
check(nextIssuesCursor({ next_cursor: null }) === null, "null 视为末页");
check(nextIssuesCursor({}) === null, "缺字段视为末页");
check(nextIssuesCursor({ next_cursor: "" }) === null, "空串视为末页（不是合法游标）");
check(nextIssuesCursor({ next_cursor: 7 }) === null, "非字符串视为末页");

console.log("审核作用域：任一身份字段变化都必须换身份");
const jsScopeFlow = { revision: 3, round: 1, package_id: "p".repeat(32), episode_index: 0,
                      generation: 2, qc_ref: { package_id: "qc", version: 1,
                                              report_sha256: strSha } };
const strScope = "https://storage.test|proj|user";
const strBase = reviewScopeKey(strScope, jsScopeFlow);
check(strBase === reviewScopeKey(strScope, { ...jsScopeFlow }), "内容相同得到同一身份");
check(strBase === reviewScopeKey(strScope,
        { ...jsScopeFlow, qc_ref: { version: 1, report_sha256: strSha, package_id: "qc" } }),
      "qc_ref 键序不同不影响身份");
check(strBase !== reviewScopeKey("https://other.test|proj|user", jsScopeFlow),
      "换端点/项目/用户 → 身份变化");
check(strBase !== reviewScopeKey(strScope, { ...jsScopeFlow, package_id: "q".repeat(32) }),
      "换数据包 → 身份变化");
check(strBase !== reviewScopeKey(strScope, { ...jsScopeFlow, episode_index: 1 }),
      "换集号 → 身份变化");
check(strBase !== reviewScopeKey(strScope, { ...jsScopeFlow, round: 2 }),
      "换轮次 → 身份变化");
check(strBase !== reviewScopeKey(strScope, { ...jsScopeFlow, generation: 3 }),
      "换代次 → 身份变化");
check(strBase !== reviewScopeKey(strScope, { ...jsScopeFlow,
        qc_ref: { ...jsScopeFlow.qc_ref, report_sha256: "c".repeat(64) } }),
      "换报告摘要 → 身份变化");
check(strBase !== reviewScopeKey(strScope,
        { ...jsScopeFlow, qc_ref: { ...jsScopeFlow.qc_ref, task_id: "t1" } }),
      "qc_ref 其它字段变化（任务/标注摘要）也算身份变化");
check(reviewScopeKey(strScope, { revision: 1, round: 1 })
        !== reviewScopeKey(strScope, { revision: 1, round: 1, generation: 0 }),
      "legacy 与 generation=0 区分（0 是真实代次）");
check(stableQcRefText(undefined) === "{}" && stableQcRefText({}) === "{}",
      "缺省 qc_ref 归一为 {}");

console.log("问题分页补齐：合法重叠、跨页去重与 fail-closed");
const mkIssue = (strId, jsExtra = {}) => ({ issue_id: strId, must_handle: true, ...jsExtra });
// 首分页与内联 200 条完全重叠是服务端合法行为，不能当跨页重复。
{
  const vInline = Array.from({ length: 200 }, (_, n) => mkIssue(`IS-${n}`));
  const jsState = createMustHandleCollect(vInline);
  const res1 = collectMustHandlePage(jsState, { items: vInline.map((js) => ({ ...js })),
                                                next_cursor: "C2", total: 201 }, null);
  check(res1.ok && !jsState.bDone, "首分页与内联合法重叠时继续翻页");
  const res2 = collectMustHandlePage(jsState, { items: [mkIssue("IS-201")], next_cursor: null },
                                     "C2");
  check(res2.ok && jsState.bDone && jsState.items.length === 201,
        `末页补齐到 201 条（实际 ${jsState.items.length}）`);
  const jsFin = finishMustHandleCollect(jsState,
    { revision: 1, round: 1, must_handle_ids: [...vInline.map((js) => js.issue_id), "IS-201"],
      issue_summary: { count: 201, must_handle_count: 201 } });
  check(jsFin.ok && jsFin.nExpected === 201, "期望数与 ID 集合一致时通过");
}
{
  const jsState = createMustHandleCollect([mkIssue("IS-0")]);
  const jsPage1 = collectMustHandlePage(jsState, { items: [mkIssue("IS-0"), mkIssue("IS-1")],
                                                   next_cursor: "C2" }, null);
  check(jsPage1.ok, "跨页只追加未见过的编号");
  const jsAgain = collectMustHandlePage(jsState, { items: [mkIssue("IS-1")], next_cursor: "C3" },
                                        "C2");
  check(!jsAgain.ok && /新进展/.test(jsAgain.reason), "后续页零新增 → 无进展失败");
}
{
  const jsState = createMustHandleCollect([]);
  const jsDup = collectMustHandlePage(jsState, { items: [mkIssue("IS-1"), mkIssue("IS-1")],
                                                 next_cursor: null }, null);
  check(!jsDup.ok && /重复/.test(jsDup.reason), "同一页内编号重复失败");
}
{
  const jsState = createMustHandleCollect([]);
  const jsNoId = collectMustHandlePage(jsState, { items: [{ reason: "无编号" }], next_cursor: null },
                                       null);
  check(!jsNoId.ok && /缺少问题编号/.test(jsNoId.reason), "缺 issue_id 失败");
  const jsState2 = createMustHandleCollect([]);
  const jsCursor = collectMustHandlePage(jsState2, { items: [mkIssue("IS-1")],
                                                     next_cursor: "C2" }, null);
  check(jsCursor.ok, "首分页带下一页游标");
  const jsRepeat = collectMustHandlePage(jsState2, { items: [mkIssue("IS-2")],
                                                     next_cursor: "C2" }, "C2");
  check(!jsRepeat.ok && /游标/.test(jsRepeat.reason), "服务端重复给出同一游标失败");
}
{
  const jsState = createMustHandleCollect([]);
  collectMustHandlePage(jsState, { items: [mkIssue("IS-1")], next_cursor: "C2" }, null);
  const jsDone = collectMustHandlePage(jsState, { items: [mkIssue("IS-2")], next_cursor: null },
                                       "C2");
  check(jsDone.ok && jsState.bDone, "末页（next_cursor=null）结束分页");
  const jsAfter = collectMustHandlePage(jsState, { items: [mkIssue("IS-3")], next_cursor: null },
                                        "C3");
  check(!jsAfter.ok, "已结束后再收到页判失败");
}
{
  const jsState = createMustHandleCollect([mkIssue("IS-0")]);
  collectMustHandlePage(jsState, { items: [mkIssue("IS-1")], next_cursor: null }, null);
  const jsShort = finishMustHandleCollect(jsState,
    { revision: 1, round: 1, issue_summary: { count: 5, must_handle_count: 5 } });
  check(!jsShort.ok && jsShort.nExpected === 5, "数量与摘要不符失败");
  // 分页未结束：collector 从未收到末页。
  const jsUnfinished = finishMustHandleCollect(createMustHandleCollect([]),
    { revision: 1, round: 1, issue_summary: { count: 1, must_handle_count: 1 } });
  check(!jsUnfinished.ok && jsUnfinished.nExpected === -1, "分页未结束失败");
  const jsNoCount = finishMustHandleCollect(jsState, { revision: 1, round: 1 });
  check(!jsNoCount.ok, "没有声明任何期望数量时失败（不按 0 处理）");
  const jsDupState = createMustHandleCollect([mkIssue("IS-0"), mkIssue("IS-1")]);
  collectMustHandlePage(jsDupState, { items: [], next_cursor: null }, null);
  // 同长对照：数量检查通过后才走到 ID 列表校验。
  const jsDupIds = finishMustHandleCollect(jsDupState,
    { revision: 1, round: 1, must_handle_ids: ["IS-1", "IS-1"],
      issue_summary: { count: 2, must_handle_count: 2 } });
  check(!jsDupIds.ok && /重复/.test(jsDupIds.reason), "期望 ID 列表自身重复失败");
  const jsMissingState = createMustHandleCollect([mkIssue("IS-0"), mkIssue("IS-1")]);
  collectMustHandlePage(jsMissingState, { items: [], next_cursor: null }, null);
  const jsMissing = finishMustHandleCollect(jsMissingState,
    { revision: 1, round: 1, must_handle_ids: ["IS-0", "IS-9"],
      issue_summary: { count: 2, must_handle_count: 2 } });
  check(!jsMissing.ok && /缺少必须处理的问题编号 IS-9/.test(jsMissing.reason),
        "期望 ID 未被收集到失败");
  const jsFloatState = createMustHandleCollect([mkIssue("IS-0")]);
  collectMustHandlePage(jsFloatState, { items: [], next_cursor: null }, null);
  const jsFloat = finishMustHandleCollect(jsFloatState,
    { revision: 1, round: 1, issue_summary: { count: 2, must_handle_count: 1.5 } });
  check(!jsFloat.ok, "非安全整数的期望数失败");
}
{
  // 非 must_handle 条目不并入：否则集合条数与摘要口径不符。
  const jsState = createMustHandleCollect([mkIssue("IS-0")]);
  collectMustHandlePage(jsState, { items: [mkIssue("IS-1", { must_handle: false }),
                                           mkIssue("IS-2")], next_cursor: null }, null);
  check(jsState.items.length === 2 && jsState.setSeen.has("IS-2"),
        "must_handle=false 的条目被跳过");
}

console.log("分页响应形状：null 条目/非数组 items 不得崩、也不得静默接受");
{
  // JSON 数组可以包含 null：Array.isArray 通过不代表元素合法。
  const jsState = createMustHandleCollect([mkIssue("IS-0")]);
  const jsNullRow = collectMustHandlePage(jsState, { items: [null, mkIssue("IS-1")],
                                                     next_cursor: null }, null);
  check(!jsNullRow.ok && /空条目/.test(jsNullRow.reason), "items 含 null 条目判失败而不是抛错");
  check(jsState.items.length === 1, "null 条目失败后不注入半截集合");
  const jsState2 = createMustHandleCollect([]);
  const jsBadItems = collectMustHandlePage(jsState2, { items: null, next_cursor: null }, null);
  check(!jsBadItems.ok && /缺少问题列表/.test(jsBadItems.reason), "items 为 null 判失败");
  const jsObjItems = collectMustHandlePage(createMustHandleCollect([]),
    { items: { 0: mkIssue("IS-0") }, next_cursor: null }, null);
  check(!jsObjItems.ok, "items 为对象不是数组时判失败");
}

console.log("跨页重复：合法重叠保留，重复混新增必须失败");
{
  // 第 1 页给 IS-1、IS-2；第 2 页把已读的 IS-2 和新增 IS-3 混在一起：游标不稳定，不能静默接受。
  const jsState = createMustHandleCollect([mkIssue("IS-0")]);
  const jsP1 = collectMustHandlePage(jsState, { items: [mkIssue("IS-0"), mkIssue("IS-1")],
                                                 next_cursor: "C2" }, null);
  check(jsP1.ok, "首页与内联重叠（IS-0）仍继续翻页");
  const jsP2 = collectMustHandlePage(jsState, { items: [mkIssue("IS-1"), mkIssue("IS-2")],
                                                 next_cursor: "C3" }, "C2");
  check(!jsP2.ok && /分页/.test(jsP2.reason) && /游标可能不稳定/.test(jsP2.reason),
        "后续页把分页已读编号与新增混排 → 判失败");
  const jsClean = createMustHandleCollect([mkIssue("IS-0")]);
  collectMustHandlePage(jsClean, { items: [mkIssue("IS-0"), mkIssue("IS-1")],
                                    next_cursor: "C2" }, null);
  const jsOnlyNew = collectMustHandlePage(jsClean, { items: [mkIssue("IS-2")],
                                                        next_cursor: null }, "C2");
  check(jsOnlyNew.ok && jsClean.bDone && jsClean.items.length === 3,
        "只含新增的后续页照常通过（不以去重替代源校验）");
}

console.log("内联投影横跨多页：首次出现在任一页合法，只有分页重复才算跨页重复");
{
  // 内联给了 IS-0/IS-1/IS-2；分页第 1 页只给 IS-0，第 2 页才第一次给出 IS-2（内联已收但分页未给）。
  // 这是合法补齐（内联投影可能横跨多页），不能判跨页重复，也不能判"零新增"。
  const vInline = [mkIssue("IS-0"), mkIssue("IS-1"), mkIssue("IS-2")];
  const jsState = createMustHandleCollect(vInline);
  const jsP1 = collectMustHandlePage(jsState, { items: [mkIssue("IS-0")], next_cursor: "C2" },
                                      null);
  check(jsP1.ok, "首页只给内联已收编号时照常继续翻页");
  const jsP2 = collectMustHandlePage(jsState, { items: [mkIssue("IS-2")], next_cursor: "C3" },
                                      "C2");
  check(jsP2.ok, "内联已收、分页首次给出的编号不算跨页重复");
  check(jsState.setPageIds.has("IS-2") && jsState.setSeen.has("IS-1")
        && !jsState.setPageIds.has("IS-1"),
        "分页见过的编号记录在 setPageIds；内联已收编号仍在 setSeen 里");
  const jsP3 = collectMustHandlePage(jsState, { items: [mkIssue("IS-2")], next_cursor: null },
                                      "C3");
  check(!jsP3.ok && /新进展/.test(jsP3.reason), "同一编号在分页里第二次出现 → 零进展失败");
}

console.log("内联首次整页：只含内联首次编号的后续页仍算进展，且后面还能接新编号页");
{
  // 关键回归：第 2 页**只**含内联首次编号（IS-1），同页绝不掺新编号——否则用例会因
  // "重复混新增"规则提前失败而误绿，测不到"零进展只数 nAdded"这个缺陷。
  // 第 2 页通过后，第 3 页给出全新编号 IS-3，证明补齐链路没被误判中断。
  const vInline = [mkIssue("IS-0"), mkIssue("IS-1")];
  const jsState = createMustHandleCollect(vInline);
  const jsP1 = collectMustHandlePage(jsState, { items: [mkIssue("IS-0")], next_cursor: "C2" },
                                      null);
  check(jsP1.ok, "第 1 页只含内联已收编号 → 合法");
  const jsP2 = collectMustHandlePage(jsState, { items: [mkIssue("IS-1")], next_cursor: "C3" },
                                      "C2");
  check(jsP2.ok, "第 2 页整页只有内联首次编号 → 算进展，不能判无进展");
  check(jsState.setPageIds.has("IS-1") && jsState.items.length === 2,
        "内联首次编号并入补齐状态，不重复入表");
  const jsP3 = collectMustHandlePage(jsState, { items: [mkIssue("IS-3")], next_cursor: null },
                                      "C3");
  check(jsP3.ok && jsState.bDone && jsState.setSeen.has("IS-3"),
        "第 3 页的新编号照常并入并正常结束分页");
  // 对照：整页是真跨页重复（分页已给过）时仍必须拒绝。
  const jsAgain = collectMustHandlePage(jsState, { items: [mkIssue("IS-1")], next_cursor: null },
                                        "C4");
  check(!jsAgain.ok, "分页已给出的编号再出现仍是失败（不以内联首次为由放行）");
}

console.log("跨页重复混新增：分页已读 + 内联首次 + 新编号同页出现也判失败");
{
  const jsState = createMustHandleCollect([mkIssue("IS-0"), mkIssue("IS-9")]);
  const jsP1 = collectMustHandlePage(jsState, { items: [mkIssue("IS-0")], next_cursor: "C2" },
                                      null);
  check(jsP1.ok, "首页与内联重叠合法");
  // 第 2 页同时含：分页已读的 IS-0（重复）、内联首次出现的 IS-9（合法）、全新的 IS-1。
  const jsP2 = collectMustHandlePage(jsState,
    { items: [mkIssue("IS-0"), mkIssue("IS-9"), mkIssue("IS-1")], next_cursor: "C3" }, "C2");
  check(!jsP2.ok && /游标可能不稳定/.test(jsP2.reason),
        "分页已读编号混在含新增的页里 → 判失败（不靠去重掩盖）");
}

console.log("必须处理声明：legacy 只认\"两份声明都缺\"，畸形声明不得被当成 legacy");
{
  const jsLegacy = mustHandleDecl({ revision: 1, round: 1 });
  check(jsLegacy.legacy && !jsLegacy.ok, "两份声明都缺才算 legacy");
  // JSON 里 null 是合法值：字段存在但为 null 不是缺省，更不是旧格式。
  const jsNullIds = mustHandleDecl({ revision: 1, round: 1, must_handle_ids: null });
  check(!jsNullIds.legacy && !jsNullIds.ok,
        "must_handle_ids=null 且无摘要 → 非 legacy、判失败（不被当成未声明而放行）");
  // 服务端生产字段恒为数组：null 是畸形声明，旁边有合法摘要也**不能**放行。
  const jsNullIdsWithSummary = mustHandleDecl({ revision: 1, round: 1, must_handle_ids: null,
                                                issue_summary: { count: 2, must_handle_count: 2 } });
  check(!jsNullIdsWithSummary.legacy && !jsNullIdsWithSummary.ok,
        "must_handle_ids=null 且有合法摘要 → 仍判畸形失败（不因摘要放行）");
  for (const [strCase, vIds] of [["字符串", "IS-1"], ["对象", { 0: "IS-1" }],
                                 ["非字符串元素", ["IS-1", 7]], ["null 元素", ["IS-1", null]],
                                 ["空串元素", ["IS-1", ""]], ["重复元素", ["IS-1", "IS-1"]]]) {
    const jsDecl = mustHandleDecl({ revision: 1, round: 1, must_handle_ids: vIds });
    check(!jsDecl.legacy && !jsDecl.ok, `must_handle_ids 为${strCase} → 判失败且不是 legacy`);
  }
  const jsMismatch = mustHandleDecl({ revision: 1, round: 1, must_handle_ids: ["IS-1", "IS-2"],
                                      issue_summary: { count: 2, must_handle_count: 1 } });
  check(!jsMismatch.legacy && !jsMismatch.ok && /不符/.test(jsMismatch.reason),
        "ids 长度与 must_handle_count 不一致判失败（不任取其一）");
  const jsNoIds = mustHandleDecl({ revision: 1, round: 1, must_handle_ids: ["IS-1", "IS-2"] });
  check(jsNoIds.ok && jsNoIds.nExpected === 2, "只有 ids 时按其长度核对");
  const jsOnlySummaryNoCount = mustHandleDecl({ revision: 1, round: 1,
                                                issue_summary: { count: 2 } });
  check(!jsOnlySummaryNoCount.legacy && !jsOnlySummaryNoCount.ok,
        "只有 issue_summary 而没有数量 → 判失败（不按 0 处理）");
  const jsBadCount = mustHandleDecl({ revision: 1, round: 1, must_handle_ids: ["IS-1"],
                                      issue_summary: { count: 1, must_handle_count: -1 } });
  check(!jsBadCount.ok, "负数期望数判失败");
}

console.log("ACCEPT 齐备校验：畸形声明 fail closed，真正 legacy 仍不适用");
{
  const mk = (strId) => ({ issue_id: strId, must_handle: true });
  const jsLegacy = collectCompleteness([mk("IS-0")], { revision: 1, round: 1 });
  check(jsLegacy.applicable === false, "两份声明都缺 → applicable=false（由旧逐项逻辑处理）");
  const jsNullIds = collectCompleteness([mk("IS-0")],
    { revision: 1, round: 1, must_handle_ids: null });
  check(jsNullIds.applicable === true && !jsNullIds.ok,
        "must_handle_ids=null 不是 legacy：applicable=true 且 ok=false");
  const jsMismatch = collectCompleteness([mk("IS-0"), mk("IS-1")],
    { revision: 1, round: 1, must_handle_ids: ["IS-0", "IS-1"],
      issue_summary: { count: 2, must_handle_count: 3 } });
  check(jsMismatch.applicable === true && !jsMismatch.ok, "ids 与摘要口径不一致 fail closed");
  const jsOk = collectCompleteness([mk("IS-0"), mk("IS-1")],
    { revision: 1, round: 1, must_handle_ids: ["IS-0", "IS-1"],
      issue_summary: { count: 2, must_handle_count: 2 } });
  check(jsOk.ok && jsOk.applicable && jsOk.nExpected === 2, "口径一致且集合齐备时通过");
  // 源集合里的 null 行：不能被去重洗成"恰好 N 条"。
  const jsNullRow = collectCompleteness([mk("IS-0"), null],
    { revision: 1, round: 1, must_handle_ids: ["IS-0"],
      issue_summary: { count: 1, must_handle_count: 1 } });
  check(!jsNullRow.ok && jsNullRow.applicable, "源集合含 null 行判失败");
  const jsNoCount = collectCompleteness([mk("IS-0")],
    { revision: 1, round: 1, issue_summary: { count: 1 } });
  check(!jsNoCount.ok, "没有声明数量时 fail closed");
}

console.log("内联待处理清单：先验形再清洗，畸形声明不得退回 flow.issues");
{
  const mk = (strId) => ({ issue_id: strId, must_handle: true });
  // 合法内联：原样返回，不做过滤/去重（坏行必须留到逐项校验判失败）。
  const jsRaw = [mk("IS-0"), null, 7, "x", { reason: "无编号" }];
  const jsSel = selectInlineMustHandle({ must_handle_issues: jsRaw, issues: [mk("OTHER")] });
  check(jsSel.rows.length === 5 && jsSel.rawLength === 5 && !jsSel.fromFlowIssues
        && !jsSel.malformed, "合法内联原样保留全部元素（含 null/原始值）");
  check(jsSel.rows[2] === 7 && jsSel.rows[3] === "x", "原始值不被过滤，留给逐项校验");
  // 显式 null / 非数组：声明了但畸形，绝不退回 flow.issues。
  for (const [strCase, vInline] of [["null", null], ["字符串", "IS-1"],
                                    ["对象", { 0: mk("IS-0") }], ["数字", 3]]) {
    const jsBad = selectInlineMustHandle({ must_handle_issues: vInline, issues: [mk("IS-0")] });
    check(jsBad.malformed && jsBad.rows.length === 0 && !jsBad.fromFlowIssues
          && typeof jsBad.reason === "string" && jsBad.reason.length > 0,
          `must_handle_issues 为${strCase} → 判畸形且不回落 flow.issues`);
  }
  // 两份都缺：回落 flow.issues（旧投影）；flow.issues 非数组按空集合。
  const jsLegacySel = selectInlineMustHandle({ issues: [mk("IS-0"), mk("IS-1")] });
  check(jsLegacySel.fromFlowIssues && jsLegacySel.rows.length === 2
        && !jsLegacySel.malformed, "内联两份都缺 → 回落 flow.issues");
  const jsNoIssues = selectInlineMustHandle({});
  check(jsNoIssues.fromFlowIssues && jsNoIssues.rows.length === 0,
        "flow.issues 缺省 → 空集合，不抛错");
  const jsBadFlowIssues = selectInlineMustHandle({ issues: "not-array" });
  check(jsBadFlowIssues.rows.length === 0, "flow.issues 非数组 → 空集合");

  // 原始行校验：null/undefined/原始值/缺编号/空串/非字符串/重复一律失败。
  const vBadRows = [["null 行", [mk("IS-0"), null]], ["undefined 行", [mk("IS-0"), undefined]],
                    ["数字行", [mk("IS-0"), 1]], ["字符串行", [mk("IS-0"), "IS-1"]],
                    ["缺编号", [mk("IS-0"), { reason: "x" }]],
                    ["空串编号", [mk("IS-0"), { issue_id: "" }]],
                    ["非字符串编号", [mk("IS-0"), { issue_id: 7 }]],
                    ["重复编号", [mk("IS-0"), mk("IS-0")]]];
  for (const [strCase, vRows] of vBadRows) {
    check(validateInlineMustRows(vRows) !== null, `原始内联含${strCase} → 判失败`);
  }
  check(validateInlineMustRows([mk("IS-0"), mk("IS-1")]) === null, "原始内联干净 → 通过");
  const setSeen = new Set(["IS-0"]);
  check(/重复编号 IS-0/.test(String(validateInlineMustRows([mk("IS-0")], setSeen))),
        "与调用方已见编号重复同样判失败（内联/分页共用一个已见集合）");

  // 洗白场景：过滤后"原数恰好"或 [合法行, null] 都不得变成"恰好 N 条"。
  const mkFlow = (jsExtra) => ({ revision: 1, round: 1, must_handle_ids: ["IS-0"],
                                 issue_summary: { count: 1, must_handle_count: 1 }, ...jsExtra });
  const jsFilteredExactly = [mk("IS-0"), null];
  check(validateInlineMustRows(jsFilteredExactly) !== null,
        "[合法行, null] 原数 2 ≠ 期望 1：先验形就失败，不靠数量比对");
  const jsExactAfterFilter = [null, null, mk("IS-0")];
  check(validateInlineMustRows(jsExactAfterFilter) !== null,
        "过滤后长度恰好等于期望数也会被原始校验拦下");
  // 对照：collectCompleteness 只看过滤后的输入时确实会"通过"，说明必须先验形。
  const jsWashed = collectCompleteness([mk("IS-0")], mkFlow({}));
  check(jsWashed.ok, "对照：传入已过滤集合时 collectCompleteness 误判通过（故必须先验形）");
  const jsNowCaught = collectCompleteness(jsFilteredExactly, mkFlow({}));
  check(!jsNowCaught.ok && jsNowCaught.applicable,
        "原始含 null 的行交给 collectCompleteness 也判失败（双保险）");

  // 合法 legacy：两份声明都缺时保持 applicable=false，不伪称已核对。
  const jsLegacyFull = collectCompleteness([mk("IS-0")], { revision: 1, round: 1 });
  check(!jsLegacyFull.ok && jsLegacyFull.applicable === false,
        "合法 legacy 仍 applicable=false，由旧逐项逻辑处理且不声称已核对");

  // 内联/分页重叠的真实语义由 collectMustHandlePage 承担：合法补齐只入表一次，
  // 分页内部重复、跨页重复则判失败（内联内重复另由 validateInlineMustRows 判失败）。
  {
    const jsState = createMustHandleCollect([mk("IS-0")]);
    const jsP1 = collectMustHandlePage(jsState, { items: [mk("IS-0"), mk("IS-1")],
                                                  next_cursor: "C2" }, null);
    check(jsP1.ok && jsState.items.length === 2,
          "内联与分页同一编号是合法补齐，只入表一次");
    check(jsState.setPageIds.has("IS-0") && jsState.setSeen.has("IS-0"),
          "重叠编号同时记在已见与分页编号集合里");
    const jsDupPage = collectMustHandlePage(jsState, { items: [mk("IS-2"), mk("IS-2")],
                                                       next_cursor: "C3" }, "C2");
    check(!jsDupPage.ok && /分页内问题编号重复/.test(jsDupPage.reason),
          "分页内部重复判失败（不算重叠去重）");
    const jsState2 = createMustHandleCollect([mk("IS-0")]);
    collectMustHandlePage(jsState2, { items: [mk("IS-1")], next_cursor: "C2" }, null);
    const jsBack = collectMustHandlePage(jsState2, { items: [mk("IS-1")], next_cursor: null }, "C2");
    check(!jsBack.ok && /新进展/.test(jsBack.reason),
          "跨页重复判失败（不以内联/分页去重掩盖）");
  }
  // 回落的 flow.issues 显式 null/非数组同样不可当严格空集合（M=0 会假过）。
  const jsNullIssues = selectInlineMustHandle({ issues: null });
  check(jsNullIssues.malformed && jsNullIssues.rows.length === 0,
        "flow.issues 显式为 null → 判畸形，不当空集合");
  const jsObjIssues = selectInlineMustHandle({ issues: { 0: mk("IS-0") } });
  check(jsObjIssues.malformed, "flow.issues 为对象 → 判畸形，不当空集合");
  const jsExplicitUndefined = selectInlineMustHandle({ issues: undefined });
  check(!jsExplicitUndefined.malformed && jsExplicitUndefined.fromFlowIssues,
        "issues 为 undefined 视同缺省（允许只靠分页补齐）");
  // M=0 的假过场景：畸形空集合 + 期望 0 条，绝不能变成"已核对完整"。
  const jsZeroExpected = { revision: 1, round: 1, must_handle_ids: [],
                           issue_summary: { count: 0, must_handle_count: 0 } };
  const jsZeroDecl = mustHandleDecl(jsZeroExpected);
  check(jsZeroDecl.ok && jsZeroDecl.nExpected === 0, "期望 0 条本身是合法声明");
  const jsMalformedZero = selectInlineMustHandle({ must_handle_issues: null });
  check(jsMalformedZero.malformed, "M=0 时畸形内联仍判畸形（不会因期望为 0 而假过）");
}

console.log("不可重试：只隐藏 retry/restore，不新增动作");
const vAll = ["review", "assign", "retry", "restore", "escalate"];
check(JSON.stringify(filterFlowActions(vAll, false)) === JSON.stringify(vAll),
      "未标记时动作列表不变");
check(JSON.stringify(filterFlowActions(vAll, true)) ===
      JSON.stringify(["review", "assign", "escalate"]),
      "标记后只隐藏 retry 与 restore");
check(filterFlowActions(undefined, true).length === 0, "缺 actions 时为空，不抛错");
check(isFlowNotRetryable({ quality_issue_set_not_retryable: true }), "标记字段为 true 生效");
check(isFlowNotRetryable({ error_code: "quality_issue_set_not_retryable" }), "错误码同名字段生效");
check(!isFlowNotRetryable({}), "无标记不生效");
check(!isFlowNotRetryable({ quality_issue_set_not_retryable: "false" }), "字符串不是标记");

// ------------------------------------------------ 客户端请求行（真实 ApiClient）
console.log("现代流转：内联批量处置项不计入必须处理集合");
{
  const vInline = [{ issue_id: "IS-0", must_handle: true },
                   { issue_id: "IS-1", must_handle: false }];
  const jsFlow = { revision: 1, round: 1, must_handle_ids: ["IS-0"],
                   issue_summary: { count: 2, must_handle_count: 1 } };
  const jsFull = collectCompleteness(vInline, jsFlow);
  check(jsFull.ok && jsFull.nActual === 1, "只核对须逐项处理的 IS-0");
  check(!collectCompleteness([...vInline, vInline[1]], jsFlow).ok,
        "过滤批量处置项前仍检查源集合的重复编号");
}

console.log("客户端：问题分页请求带 qc_ref 与 must_handle=1");
const dir = mkdtempSync(join(tmpdir(), "sp-web-qc-"));
execFileSync(process.execPath, [
  join(kRoot, "node_modules/typescript/bin/tsc"), join(kRoot, "src/api/client.ts"),
  "--outDir", dir, "--module", "esnext", "--target", "es2022",
  "--moduleResolution", "bundler", "--skipLibCheck",
], { cwd: kRoot, stdio: "inherit" });
const fnPatch = (strDir) => {
  for (const strEntry of readdirSync(strDir)) {
    const strPath = join(strDir, strEntry);
    if (statSync(strPath).isDirectory()) { fnPatch(strPath); continue; }
    if (!strEntry.endsWith(".js")) continue;
    const strSrc = readFileSync(strPath, "utf8");
    // node ESM 要求相对说明符带扩展名。
    const strOut = strSrc.replace(/(from\s+|import\()(['"])(\.\.?\/[^'"]+?)(['"])/g,
      (m, p1, q1, spec, q2) => (spec.endsWith(".js") ? m : `${p1}${q1}${spec}.js${q2}`));
    if (strOut !== strSrc) writeFileSync(strPath, strOut);
  }
};
fnPatch(dir);
const fnFind = (strDir, strName) => {
  for (const strEntry of readdirSync(strDir)) {
    const strPath = join(strDir, strEntry);
    if (statSync(strPath).isDirectory()) {
      const strFound = fnFind(strPath, strName);
      if (strFound !== null) return strFound;
    } else if (strEntry === strName) return strPath;
  }
  return null;
};
const strClient = fnFind(dir, "client.js");
const { ApiClient } = await import(pathToFileURL(strClient).href);
const vUrls = [];
globalThis.fetch = async (strUrl) => {
  vUrls.push(String(strUrl));
  return { ok: true, status: 200,
           json: async () => ({ items: [{ issue_id: "IS-201", must_handle: true }],
                                next_cursor: null, total: 201 }) };
};
const clientQc = new ApiClient({ endpoint: "http://127.0.0.1:1", project: "p", user: "u",
                                 onUnauthorized: () => {} });
await clientQc.qualityIssues("a".repeat(32), 0,
  { limit: 999, qcRef: { report_sha256: strSha }, mustHandle: true, cursor: "C2" });
const strQcUrl = new URL(vUrls[0]);
check(strQcUrl.searchParams.get("qc_ref") === strSha, "qc_ref 发送紧凑摘要");
check(strQcUrl.searchParams.get("must_handle") === "1", "must_handle=1");
check(strQcUrl.searchParams.get("cursor") === "C2", "翻页带游标");
check(strQcUrl.searchParams.get("limit") === "200", "limit 上限夹到 200");
await clientQc.qualityIssues("a".repeat(32), 0,
  { qcRef: { report_sha256: strSha }, mustHandle: true });
check(new URL(vUrls[1]).searchParams.get("offset") === "0", "首页用偏移 0");
let strReject = null;
try {
  await clientQc.qualityIssues("a".repeat(32), 0, { qcRef: { package_id: "qc" } });
} catch (err) { strReject = String(err.message ?? err); }
check(strReject !== null && /report_sha256/.test(strReject),
      "缺摘要时本地拒绝，不发必然 409 的请求");
check(vUrls.length === 2, `缺摘要不产生请求（实际 ${vUrls.length} 次）`);

if (nFailed > 0) {
  console.error(`\n动作请求体：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n动作请求体全部通过");
