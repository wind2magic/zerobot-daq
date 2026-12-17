/**
 * 标签预设的读取、保存与冲突刷新。
 *
 * - 保存携带读到的 `revision`；服务端返回 `label_conflict` 时重新读取，
 *   界面提示他人已修改，不覆盖对方内容。
 * - 错误统一经 `setNote` 交给工作台提示，hook 自身不渲染。
 */

import { useCallback, useEffect, useState } from "react";

import { AnnotationLabel, SpApiError } from "../../api/client";

export interface LabelSetView {
  labels: AnnotationLabel[];
  revision: number;
}

/**
 * 维护当前包版本的标签预设与版本号。
 *
 * @param api     标签读写接口，由调用方注入以便替换。
 * @param setNote 提示文案出口。
 * @returns 标签列表、版本号、保存函数，以及外部编排写入标签集合的入口。
 */
export function useLabels(
  api: { listAnnotationLabels: () => Promise<{ labels: AnnotationLabel[]; revision: number }>;
         putAnnotationLabels: (revision: number, labels: AnnotationLabel[]) =>
           Promise<{ labels: AnnotationLabel[]; revision: number }> },
  setNote: (strNote: string) => void,
) {
  const [labels, setLabels] = useState<AnnotationLabel[]>([]);
  const [labelRevision, setLabelRevision] = useState(0);

  const loadLabels = useCallback(async () => {
    try {
      const res = await api.listAnnotationLabels();
      setLabels(res.labels);
      setLabelRevision(res.revision);
    } catch (e) {
      setNote(`读取标签预设失败：${e instanceof Error ? e.message : String(e)}`);
    }
  }, [api, setNote]);

  useEffect(() => {
    void loadLabels();
  }, [loadLabels]);

  /** 外部编排（如 promoteClipLabel）已写入标签集合：同步本地状态，不再发 PUT。 */
  const applyLabelSet = useCallback((res: LabelSetView) => {
    setLabels(res.labels);
    setLabelRevision(res.revision);
  }, []);

  const saveLabels = useCallback(
    async (next: AnnotationLabel[]) => {
      try {
        const res = await api.putAnnotationLabels(labelRevision, next);
        setLabels(res.labels);
        setLabelRevision(res.revision);
        setNote("标签预设已更新。");
      } catch (e) {
        if (e instanceof SpApiError && e.code === "label_conflict") {
          setNote("标签预设已被他人修改，请刷新后重试。");
          await loadLabels();
        } else {
          setNote(`保存标签失败：${e instanceof Error ? e.message : String(e)}`);
        }
      }
    },
    [api, labelRevision, loadLabels, setNote],
  );

  return { labels, labelRevision, saveLabels, applyLabelSet, refreshLabels: loadLabels };
}
