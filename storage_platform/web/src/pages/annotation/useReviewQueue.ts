/**
 * 审核决策提交，以及审核意图的幂等键管理。
 *
 * 约束：
 * - 不改事件内容的决策（ACCEPT / REJECT_DATA / ESCALATE）走 POST …/reviews（§11.5）；
 *   失败向上抛出，由 QcPanel 展示服务端返回的错误码（如 409 qc_stale）。
 * - 自动质检证据始终可见，本模块不加载抽样名单。
 * - 幂等键由 makeEventId() 生成随机值，不拼业务字段：长度恒定且小于 128。
 * - 只有同一意图的可重试失败（网络 / 5xx）复用同一键；成功或输入变化即丢弃，
 *   跨审核人、跨意图各自成键，服务端不会把重试误判为回放。
 */

import { useCallback, useRef } from "react";

import { AnnotationReviewDecisionRequest, SpApiError } from "../../api/client";
import { isEditingFrozen } from "../../annotation/navGuard";
import { resolveReviewKey, type ReviewKeyState } from "../../annotation/model";

interface ReviewApi {
  recordAnnotationReview: (
    packageId: string,
    episode: number,
    leaseToken: string,
    review: AnnotationReviewDecisionRequest,
    strIdempotencyKey: string,
  ) => Promise<unknown>;
}

/**
 * 提供提交审核决策的入口，并按审核意图维护幂等键。
 *
 * @param api          审核接口实现；测试可注入桩。
 * @param packageId    目标包 ID。
 * @param episode      目标集号。
 * @param leaseToken   当前租约；为 null 时 `doReview` 直接返回，不发请求。
 * @param submitLockRef 提交互斥标记的引用；为 true 期间拒绝新决策。
 * @returns `doReview` 提交一条决策，`resetReview` 丢弃当前意图。
 */
export function useReviewQueue(
  api: ReviewApi,
  packageId: string,
  episode: number,
  leaseToken: string | null,
  submitLockRef: { current: boolean },
) {
  const reviewKeyRef = useRef<ReviewKeyState | null>(null);
  // 切换 episode/版本时丢弃未完成的审核意图（键含随机段，但意图语义已变）。
  const resetReview = useCallback(() => {
    reviewKeyRef.current = null;
  }, []);

  const doReview = useCallback(
    async (jsReview: AnnotationReviewDecisionRequest) => {
      if (leaseToken === null) return;
      // 提交进行中或导航冻结期间拒绝新决策：不再写入任何状态。
      // 判据同步读取，能拦住同一 tick 内的调用。
      if (submitLockRef.current || isEditingFrozen()) return;
      const jsIntent = resolveReviewKey(reviewKeyRef.current, jsReview);
      reviewKeyRef.current = jsIntent;
      try {
        await api.recordAnnotationReview(packageId, episode, leaseToken, jsReview,
                                         jsIntent.strKey);
        // 成功即意图结束：丢弃键，下次同决策按新意图取新键。
        reviewKeyRef.current = null;
      } catch (e) {
        // 网络（status 0）与 5xx 可重试：保留键与指纹，重试同一意图复用同一键。
        // 4xx 是确定答复（如 409 qc_stale）；换 reason 已是新意图，用新键以免被判回放。
        const nStatus = e instanceof SpApiError ? e.status : 0;
        reviewKeyRef.current = { ...jsIntent, bRetriable: nStatus === 0 || nStatus >= 500 };
        throw e;
      }
    },
    [api, episode, leaseToken, packageId, submitLockRef],
  );

  return { doReview, resetReview };
}
