// 主动学习固定提案承接门控的源码契约（cv=41 复采 / cv=43 待标注分开判断）。
//
// 背景：待标注提案承接是独立命令版本（cv=43），与复采提案（cv=41）互不依赖。这里固定
// 「能力字段读取方式、承接入口门控、承接正文形状、诊断不被隐藏」四件事，防止后续改动
// 把两个能力混成一个开关、或把能力缺失渲染成「没有诊断」。
// 行为层面的断言在 smoke_active_learning_proposal_gating.mjs（真实浏览器）。
import { strict as assert } from 'node:assert';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

const strRoot = fileURLToPath(new URL('.', import.meta.url));
const strPage = readFileSync(`${strRoot}src/pages/ActiveLearning.tsx`, 'utf8');
const strPanel = readFileSync(`${strRoot}src/activeLearning/RecollectionPreviewPanel.tsx`, 'utf8');

let nChecks = 0;
const check = (bOk, strMessage) => {
  assert.ok(bOk, strMessage);
  nChecks += 1;
  console.log(`ok ${strMessage}`);
};

// ---- 能力字段：两个开关分开读，缺字段一律按未开启 ----

check(/recollection_proposal_enabled\?: boolean/.test(strPage),
  '页面能力形状保留 recollection_proposal_enabled（cv=41）');
check(/recollection_annotation_proposal_enabled\?: boolean/.test(strPage),
  '页面能力形状新增 recollection_annotation_proposal_enabled（cv=43）');
check(/const bProposalEnabled = optCap\?\.recollection_proposal_enabled === true;/.test(strPage),
  '复采承接能力只认严格 true');
check(/const bAnnotationProposalEnabled = optCap\?\.recollection_annotation_proposal_enabled === true;/.test(strPage),
  '待标注承接能力只认严格 true：缺字段即未开启，不把未知当已开启');
check(/bAnnotationProposalEnabled=\{bAnnotationProposalEnabled\}/.test(strPage),
  '页面把待标注能力作为独立 prop 传给预览面板');
check(!/recollection_annotation_proposal_enabled[^;]*\?\?/.test(strPage),
  '待标注能力没有默认值兜底（不把缺字段补成开启）');

// ---- 面板 props：两个能力各自独立 ----

check(/bProposalEnabled: boolean;/.test(strPanel) && /bAnnotationProposalEnabled: boolean;/.test(strPanel),
  '面板 props 同时声明两个能力');
check(/bProposalEnabled, bAnnotationProposalEnabled,\s*\n\s*bPlanBusy, onCreatePlan/.test(strPanel),
  '面板从 props 解构两个能力');

// ---- 承接入口：按 decision 分别门控 ----

check(/const bRecollect = strDecision === "recollect_demo";/.test(strPanel)
  && /const bAnnotate = strDecision === "annotate_existing";/.test(strPanel),
  '面板按服务端 decision 区分新采与待标注两类建议');
check(/const bCapability = bRecollect \? bProposalEnabled : bAnnotate \? bAnnotationProposalEnabled : false;/.test(strPanel),
  '承接能力按类别取对应开关：新采 cv=41、待标注 cv=43、其它决策一律不可承接');
check(/bRecollect \? !bProposalEnabled : !bAnnotationProposalEnabled\) return;/.test(strPanel),
  '提交前再按类别拦一次能力，避免入口缺失时仍发出写请求');
check(/nPending !== null && nPending >= 1/.test(strPanel),
  '待标注承接依据只读服务端待标注候选数量，未知或 0 不给入口');
check(/bCanRequest && nSuggested !== null && nSuggested >= 1/.test(strPanel),
  '新采承接依据仍是 can_generate_request 与建议数量');

// ---- 承接正文：不自报类别，额度与目标互斥 ----

check(/annotation_quota: bAnnotate \? nValue : 0,/.test(strPanel),
  '待标注承接只给标注额度，新采承接额度固定 0');
check(/recollection_target: bAnnotate \? 0 : nValue,/.test(strPanel),
  '待标注承接复采目标固定 0，新采承接给目标');
check(!/recommendation_kind|proposal_action|"action"|category:/.test(strPanel),
  '承接正文不带类别字段：类别由服务端重跑预览的 decision 复核');
check(/proposal_ref: \{ preview: optRequest, proposal_digest: strDigest \}/.test(strPanel),
  'proposal_ref.preview 仍原样回传本次四字段请求');

// ---- 诊断不被能力门控隐藏 ----

check(/\{optPreview !== null && \(/.test(strPanel),
  '预览结果渲染只看是否已有预览，不看承接能力');
check(/\{\(bRecollect \|\| bAnnotate\) && \(/.test(strPanel),
  '承接区块只决定入口与说明，不包住决策/原因码/计数');
check(!/bProposalEnabled && \(/.test(strPanel) && !/bAnnotationProposalEnabled && \(/.test(strPanel),
  '没有任何以能力开关为条件的整块渲染（避免把能力缺失显示成没有诊断）');
check(/当前集群未报告该能力，因此这里不提供承接入口。预览与诊断照常显示/.test(strPanel),
  '能力缺失时明确说明「不提供入口」且诊断照常显示');

// ---- 只读预览入口不受影响 ----

check(/"\/v1\/active-learning\/recollection-preview"/.test(strPanel),
  '只读预览入口路径不变');
check(/disabled=\{bBusy \|\| bPlanBusy \|\| arrFeedback\.length === 0 \|\| arrInventory\.length === 0\}/.test(strPanel),
  '生成预览按钮只受在途状态与列表是否为空影响，不受两个承接能力影响');

console.log(`\n固定提案承接门控契约：${nChecks} 项全部通过`);
