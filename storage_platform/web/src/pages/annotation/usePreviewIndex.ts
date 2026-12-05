/**
 * 预览索引的读取与当前集帧时间戳。
 *
 * - READY 后先取轻量摘要（不含帧时间戳），再按当前集取帧，内存不保留整包帧表。
 * - 旧服务端无摘要/单集端点（404/405）时回退到整包 index Blob，功能不退化。
 * - 切包、切版本或切集时先清空旧数据，避免新响应返回前用旧帧渲染轨道。
 * - 所有请求带 `AbortController`，卸载或依赖变化即取消，迟到的响应被丢弃。
 */

import { useEffect, useMemo, useState } from "react";

import {
  AnnotationPreviewIndex,
  AnnotationPreviewSummary,
  AnnotationStatus,
  SpApiError,
} from "../../api/client";

export interface EpisodeMeta {
  episode_index: number;
  frame_count: number;
  duration_us: number;
  frame_timestamps_us: number[];
  cameras: Record<string, string>;
  camera_names: string[];
  // 每路相机自己的可播放时长（µs）；缺省的那路用 episode 时长。
  camera_durations_us: Record<string, number>;
}

interface PreviewApi {
  getAnnotationPreviewSummary: (
    packageId: string, version: number, signal?: AbortSignal,
  ) => Promise<AnnotationPreviewSummary>;
  getAnnotationPreviewEpisode: (
    packageId: string, version: number, episode: number, signal?: AbortSignal,
  ) => Promise<{ episode: { frame_timestamps_us?: number[] } }>;
  getAnnotationPreviewIndex: (strBlobId: string) => Promise<AnnotationPreviewIndex>;
}

function toEpisodeMeta(
  jsEpisode: AnnotationPreviewSummary["episodes"][number] | AnnotationPreviewIndex["episodes"][number],
  arrFrames?: number[],
): EpisodeMeta {
  return {
    episode_index: jsEpisode.episode_index,
    frame_count: jsEpisode.frame_count,
    duration_us: jsEpisode.duration_us,
    frame_timestamps_us: arrFrames ?? ("frame_timestamps_us" in jsEpisode
      ? jsEpisode.frame_timestamps_us ?? [] : []),
    cameras: jsEpisode.cameras ?? {},
    camera_names: Object.keys(jsEpisode.cameras ?? {}),
    camera_durations_us: jsEpisode.camera_durations_us ?? {},
  };
}

/**
 * 维护预览索引加载状态并暴露当前集元数据。
 *
 * @param api 预览接口；缺少摘要方法时走整包索引回退。
 * @param status 标注状态；`preparation.state` 为 `READY` 且带 index Blob 才开始读取。
 * @param episode 当前集号，切集时重新取帧。
 * @param packageId 包 ID。
 * @param version 版本号；能力响应的 `source_version` 优先。
 * @param setError 错误出口，成功读取时被清为 null。
 * @returns 全部集元数据、当前集元数据、当前集帧时间戳与时长（µs）。
 */
export function usePreviewIndex(
  api: PreviewApi,
  status: AnnotationStatus | null,
  episode: number,
  packageId: string,
  version: number,
  setError: (strError: string | null) => void,
) {
  const [episodes, setEpisodes] = useState<EpisodeMeta[]>([]);
  const [frames, setFrames] = useState<number[]>([]);
  // 旧服务的整包索引只在摘要方法缺失或摘要端点返回 404/405 时保留；摘要模式不把帧时间戳
  // 留在内存。
  const [optFallbackIndex, setFallbackIndex] = useState<AnnotationPreviewIndex | null>(null);
  const [bSummaryLoaded, setSummaryLoaded] = useState(false);
  // 预览索引属于工作区的来源版本；能力响应给出 source_version 时以它为准。
  const nPreviewVersion = status?.source_version ?? version;

  // 切换包/版本时先清空，避免新索引未返回时沿用旧 episode 列表渲染。
  useEffect(() => {
    setEpisodes([]);
    setFrames([]);
    setFallbackIndex(null);
    setSummaryLoaded(false);
  }, [api, packageId, version, nPreviewVersion]);

  // 切换 episode：先清掉上一集帧，避免新集返回前用旧帧渲染轨道。
  useEffect(() => {
    setFrames([]);
  }, [episode]);

  const bReady = status?.preparation?.state === "READY";
  const strIndexBlob = status?.preparation?.index_blob_id ?? "";

  // 摘要只取 episode 元数据；旧服务端回退到整包 index Blob。
  useEffect(() => {
    if (!bReady || !strIndexBlob) return;
    const hAbort = new AbortController();
    let alive = true;
    void (async () => {
      try {
        // 旧测试夹具/旧客户端对象可能只有整包索引方法：自动走回退分支。
        if (typeof api.getAnnotationPreviewSummary !== "function") {
          const jsIndex = await api.getAnnotationPreviewIndex(strIndexBlob);
          if (!alive) return;
          setEpisodes((jsIndex.episodes ?? []).map((jsEpisode) => toEpisodeMeta(jsEpisode, [])));
          setFallbackIndex(jsIndex);
          setSummaryLoaded(true);
          setError(null);
          return;
        }
        const jsSummary = await api.getAnnotationPreviewSummary(
          packageId, nPreviewVersion, hAbort.signal);
        if (!alive) return;
        setEpisodes((jsSummary.episodes ?? []).map((jsEpisode) => toEpisodeMeta(jsEpisode)));
        setFallbackIndex(null);
        setSummaryLoaded(true);
        setError(null);
      } catch (errSummary) {
        if (!alive) return;
        if (!(errSummary instanceof SpApiError) || ![404, 405].includes(errSummary.status)) {
          setError(`读取预览摘要失败：${
            errSummary instanceof Error ? errSummary.message : String(errSummary)}`);
          setSummaryLoaded(false);
          return;
        }
        try {
          const jsIndex = await api.getAnnotationPreviewIndex(strIndexBlob);
          if (!alive) return;
          setEpisodes((jsIndex.episodes ?? []).map((jsEpisode) => toEpisodeMeta(jsEpisode, [])));
          setFallbackIndex(jsIndex);
          setSummaryLoaded(true);
          setError(null);
        } catch (errIndex) {
          if (!alive) return;
          setError(`读取预览索引失败：${
            errIndex instanceof Error ? errIndex.message : String(errIndex)}`);
          setSummaryLoaded(false);
        }
      }
    })();
    return () => {
      alive = false;
      hAbort.abort();
    };
  }, [api, bReady, strIndexBlob, packageId, nPreviewVersion, setError]);

  // 摘要模式：只请求当前集的完整帧；旧模式直接从已下载的整包索引取当前集。
  useEffect(() => {
    setFrames([]);
    if (!bSummaryLoaded) return;
    if (optFallbackIndex !== null) {
      const optEpisode = (optFallbackIndex.episodes ?? [])
        .find((jsEpisode) => jsEpisode.episode_index === episode);
      setFrames(optEpisode?.frame_timestamps_us ?? []);
      return;
    }
    const hAbort = new AbortController();
    let alive = true;
    void (async () => {
      try {
        const jsResult = await api.getAnnotationPreviewEpisode(
          packageId, nPreviewVersion, episode, hAbort.signal);
        if (!alive) return;
        setFrames(jsResult.episode?.frame_timestamps_us ?? []);
        setError(null);
      } catch (errEpisode) {
        if (!alive) return;
        setError(`读取第 ${episode} 集帧时间戳失败：${
          errEpisode instanceof Error ? errEpisode.message : String(errEpisode)}`);
      }
    })();
    return () => {
      alive = false;
      hAbort.abort();
    };
  }, [api, bSummaryLoaded, optFallbackIndex, episode, packageId, nPreviewVersion, setError]);

  const meta = useMemo(
    () => episodes.find((jsEpisode) => jsEpisode.episode_index === episode) ?? null,
    [episode, episodes],
  );
  const durationUs = meta?.duration_us ?? 0;

  return { episodes, meta, frames, durationUs };
}
