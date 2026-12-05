// 质量流转标签/语气映射的纯逻辑契约（web/src/api/workflow.ts）。
// 这些映射被质检入口、审核台与训练页共用；此处固定状态全集覆盖与回退语义，
// 防止新增 QualityState 时漏配文案或语气（漏配会在 UI 显示原始状态码）。
import { strict as assert } from 'node:assert';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';

const strRoot = new URL('.', import.meta.url).pathname;
const strTemp = mkdtempSync(join(tmpdir(), 'sp-workflow-labels-'));
try {
  const strOutput = join(strTemp, 'workflow-labels.mjs');
  execFileSync('node_modules/.bin/esbuild', [
    '--bundle', '--format=esm', '--platform=node', `--outfile=${strOutput}`,
  ], { cwd: strRoot, stdio: 'pipe', input:
    'export { kQualityText, qualityLabel, qualityTone, workflowActionLabel } from "./src/api/workflow.ts";' });
  const { kQualityText, qualityLabel, qualityTone, workflowActionLabel } =
    await import(pathToFileURL(strOutput).href);

  const vStates = ['UNSUBMITTED', 'QC_QUEUED', 'QC_RUNNING', 'QC_FAILED', 'AWAITING_REVIEW',
    'APPROVED', 'RETURNED', 'NEEDS_CONFIRMATION', 'QUARANTINED'];
  assert.deepEqual(Object.keys(kQualityText).sort(), [...vStates].sort(), '九个流转状态必须全部有文案');
  for (const strState of vStates) {
    assert.ok(kQualityText[strState].length > 0, `状态文案非空：${strState}`);
  }

  const jsFlow = (strState, nRound = 0) => ({ state: strState, round: nRound });
  assert.equal(qualityLabel(jsFlow('UNSUBMITTED')), '未提交／草稿');
  assert.equal(qualityLabel(jsFlow('RETURNED', 3)), '第3轮复检 · 退回修改');
  assert.equal(qualityLabel(jsFlow('RETURNED', 1, ), ), '第1轮 · 退回修改');
  assert.equal(
    qualityLabel({ state: 'RETURNED', round: 2, has_draft: true }),
    '修改中 · 尚未重新提交',
    'has_draft 优先于轮次文案');
  assert.equal(qualityTone('APPROVED'), 'succeeded');
  assert.equal(qualityTone('QC_FAILED'), 'failed');
  assert.equal(qualityTone('QUARANTINED'), 'failed');
  assert.equal(qualityTone('QC_RUNNING'), 'running');
  assert.equal(qualityTone('AWAITING_REVIEW'), 'queued');

  assert.equal(workflowActionLabel('submit'), '提交标注');
  assert.equal(workflowActionLabel('restore'), '解除隔离并复检');
  assert.equal(workflowActionLabel('evidence-confirm'), '确认训练证据');
  assert.equal(workflowActionLabel('QC_FAILED'), kQualityText.QC_FAILED, '状态名可作动作标签回退');
  assert.equal(workflowActionLabel('something-new'), 'something-new', '未知动作回退原字符串');
  console.log('ok 质量流转文案/语气映射：九状态全覆盖、轮次前缀、has_draft 优先、未知回退');
} finally {
  rmSync(strTemp, { recursive: true, force: true });
}
