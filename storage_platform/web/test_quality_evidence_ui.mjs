// 新版证据/候选/事件语义确认面板的源码契约。
//
// 这些断言防止：改动审核面板时静默丢掉 event_confirmations、证据索引读取，
// 或把空事件集依据当成可选项（服务端会拒绝）。不启动浏览器。
import { readFileSync } from "node:fs";
import { join } from "node:path";

const kRoot = new URL(".", import.meta.url).pathname;
const strSource = readFileSync(join(kRoot, "src/quality/WorkflowEpisodePanel.tsx"), "utf8");
const strPayload = readFileSync(join(kRoot, "src/quality/actionPayload.ts"), "utf8");
let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

console.log("新版质检证据与事件确认面板");
check(/quality_mode === "annotated_multimodal_v1"/.test(strSource)
      && /quality_report_schema_version === "2"/.test(strSource),
      "按质量模式/报告格式识别 schema=2");
check(/api\.readQcEntry<QcReportView>/.test(strSource)
      && /evidence_index/.test(strSource),
      "读取当前报告 evidence_index");
check(/fnShowEvidence/.test(strSource) && /readQcEntry<unknown>/.test(strSource),
      "证据附件按需读取并预览");
check(/candidates_ref/.test(strSource) && /fnLoadCandidates/.test(strSource),
      "候选索引读取入口");
check(/event_confirmations: vConfirmations/.test(strSource)
      && /empty_event_basis/.test(strSource),
      "人工审核决定提交逐事件确认与空集依据");
check(/查看自动检查提示/.test(strSource)
      && /不是人工审核结论/.test(strSource)
      && /逐段标注审核/.test(strSource),
      "界面区分自动 findings，并提供逐段人工审核");
check(/vEvents\.length === 0 && !strEmptyBasis\.trim\(\)/.test(strSource),
      "空事件集必须填写依据");
check(/semantic_status: jsConf\.semantic/.test(strSource)
      && /start_status: jsConf\.start/.test(strSource)
      && /end_status: jsConf\.end/.test(strSource)
      && /arm_status: jsConf\.arm/.test(strSource)
      && /evidence_ids: jsConf\.evidence/.test(strSource),
      "确认项包含语义/起止/手臂/证据 ID");
check(/setMapEventConf\(\{\}\)/.test(strSource)
      && /setStrEmptyBasis\(""\)/.test(strSource),
      "提交成功后清空确认草稿");
check(/strEmptyBasis\.trim\(\) !== ""/.test(strSource),
      "确认草稿纳入未保存状态");
check(/buildQualityActionPayload/.test(strSource)
      && /generation/.test(strSource),
      "审核动作请求带 generation（由纯函数组装）");
check(/must_handle_issues/.test(strSource) && /issue_summary/.test(strSource),
      "流转只渲染 must_handle 与规则摘要");
check(/rule_resolutions: vRuleResolutions/.test(strSource),
      "其余问题按规则批量提交 rule_resolutions");
check(/accepted_limitation/.test(strSource) && /window_us/.test(strSource)
      && /confirmed_facts/.test(strSource) && /training_impact/.test(strSource),
      "接受限制表单含区间/事实/训练影响");
// reviewScopeKey 实现在 actionPayload.ts；面板只消费它。断言按真实实现位置与字段核对。
check(/reviewScopeKey\(api\.scopeId, flow\)/.test(strSource)
      && /report_sha256/.test(strSource),
      "面板按 api 作用域 + 流转身份计算审核作用域键");
check(/jsFlow\.generation \?\? "legacy", stableQcRefText\(jsFlow\.qc_ref\)\]\.join\("\|"\)/.test(strPayload)
      && /const strReviewScope = reviewScopeKey\(api\.scopeId, flow\);/.test(strSource),
      "作用域键包含 generation 与完整 qc_ref（实现见 actionPayload.reviewScopeKey）");

// 问题分页补齐与审核作用域：这些分支一旦被删，审核会回到"看不见就通过"。
check(/nextIssuesCursor\(jsPage\)/.test(strSource)
      && /strCursor = nextIssuesCursor/.test(strSource),
      "按 next_cursor 一路读到末页（不按页数截断）");
check(/mustHandle: true/.test(strSource) && /qcRef: flow\.qc_ref/.test(strSource),
      "每页带 must_handle=1 与当前 qc_ref");
// 声明口径：分页 effect 与 ACCEPT 必须共用同一个 mustHandleDecl，legacy 只认两份声明都缺。
check(/const jsDecl = mustHandleDecl\(flow\);/.test(strSource)
      && /if \(jsDecl\.legacy\) \{/.test(strSource)
      && /if \(!jsDecl\.ok\) \{/.test(strSource),
      "分页 effect 用 mustHandleDecl 判定 legacy / 畸形声明");
check(/if \(!jsDecl\.legacy && !jsDecl\.ok\) \{/.test(strSource)
      && /问题集合未校验通过，不能确认合格/.test(strSource),
      "ACCEPT 在源集合扫描前先按同一 mustHandleDecl 判失败");
// 逐项展示和提交共用同一集合，现代流转的右支只取本轮必须处理的行。
const strIssueDecl = strSource.match(/^\s*const arrIssues = (.*);$/m)?.[1];
check(strIssueDecl === "jsDecl.legacy ? [...arrMust, ...arrPrevious] : arrMust",
      "只有 legacy 逐项显示上一轮问题");
check(!/Array\.isArray\(flow\.must_handle_ids\) \? flow\.must_handle_ids\.length : -1/.test(strSource),
      "不再用 Array.isArray 把畸形 must_handle_ids 当缺省（?）");
// JSON 数组可含 null：数组本身的类型守卫不足以证明元素是对象。
// 原始行必须**原样保留**（不再有"只留对象"的过滤：那会把 [合法行, null] 洗成恰好 N 条），
// 改由共享纯函数验形，并把结果同时用作分页 effect 与 ACCEPT 的门槛。
check(!/fnObjectRows/.test(strSource)
      && /validateInlineMustRows\(arrRawInline\)/.test(strSource),
      "内联原始行交给 validateInlineMustRows 验形，不再静默过滤");
check(/const strInlineRowError = jsInlineSel\.malformed/.test(strSource)
      && /if \(!jsDecl\.legacy && strInlineRowError !== null\) \{/.test(strSource),
      "当前 render 的验形结果就是 ACCEPT 门槛");
check(/if \(jsDecl\.ok && strInlineRowError !== null\) \{/.test(strSource)
      && /setStrIssuePageState\("idle"\)/.test(strSource),
      "现代声明且可核对时，effect 入口遇坏项先记失败并返回（不发请求、不标 complete）");
check(/if \(jsDecl\.legacy\) \{/.test(strSource)
      && /这里刻意\*\*不\*\*套用严格源校验/.test(strSource),
      "legacy 两份声明真缺时保留原逐项路径，不机械套严格源校验");
check(/const setInlineIds = new Set\(jsState\.setSeen\);/.test(strSource)
      && !/arrMustInline\.some\(\(jsIn\) => jsIn\.issue_id/.test(strSource),
      "分页回填用编号集合比对，不再直接解引用原始行");
check(/collectCompleteness\(\[\.\.\.arrRawInline, \.\.\.vFetchedIssues\], flow\)/.test(strSource),
      "ACCEPT 核对原始内联与分页补齐的完整集合");
check(/strCursor = nextIssuesCursor\(jsPage\);\s*\n\s*if \(strCursor === null\) \{/.test(strSource)
      && /分页未结束但没有下一页游标/.test(strSource),
      "未读到末页却没有游标时 fail closed（不停在半截集合）");
check(/issuesQcRefQuery\(flow\.qc_ref\) === null/.test(strSource)
      && !/qc_ref: flow\.qc_ref \?\? \{\}, mustHandle/.test(strSource),
      "缺报告摘要时本地判失败，不退回空对象发请求");
check(/setVFetchedIssues\(res\.ok \? fnSplit\(res\.items\) : \[\]\)/.test(strSource),
      "分页失败时清空补齐结果（不注入半截集合）");
check(/if \(strIssuePageError !== null\) \{/.test(strSource)
      && /问题集合未校验通过，不能确认合格/.test(strSource),
      "分页失败阻断 ACCEPT 并说明原因");
check(/role="alert">\s*\n\s*待处理问题集合未校验通过/.test(strSource),
      "分页失败在界面上可见（role=alert）");
// 只比较两个闭包变量恒等：确认框返回后必须与"最近一次渲染的身份"（ref）比较。
check(/await act\("review", jsBody, strReviewScope\)/.test(strSource)
      && /strExpectScope !== reviewScopeRef\.current/.test(strSource),
      "确认框返回后与最新审核身份 ref 比对，不一致不提交");
check(/reviewScopeRef\.current = strReviewScope/.test(strSource),
      "每次渲染同步审核身份到 ref");
check(/fnStale = \(\) => bCancelled \|\| strPageScope !== reviewScopeRef\.current/.test(strSource),
      "在途分页返回时同样与最新身份比对");
// 分页随审核身份、集合声明或内联来源更新。
check(/flow\.issue_summary\?\.must_handle_count,\s*\n\s*flow\.must_handle_ids, strReviewScope, flow\.must_handle_issues, flow\.issues, strInlineRowError\]\)/.test(strSource),
      "分页 effect 以完整审核身份为依赖（不只报告摘要）");
check(/filterFlowActions\(flow\.actions, isFlowNotRetryable\(flow\)\)/.test(strSource)
      && /vActions\.includes\("retry"\)/.test(strSource)
      && /vActions\.includes\("restore"\)/.test(strSource),
      "不可重试时只隐藏 retry/restore");
check(!/recheck/.test(strSource), "不新增原本没有的 recheck 入口");

if (nFailed > 0) {
  console.error(`\n证据面板契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n证据面板契约全部通过");
