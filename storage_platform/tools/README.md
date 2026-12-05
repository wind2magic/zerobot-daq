# tools/ — 离线数据准备与端到端驱动

这两个脚本不属于服务端运行时，是**给运维/数据准备用**的离线工具：

| 脚本 | 作用 |
| --- | --- |
| `hdf5_to_lerobot.py` | 把单个 episode 的 HDF5（chatou 遥操作录制）转成 **LeRobot v3 数据集目录**，供上传/发布/标注准备使用 |
| `annotation_e2e_real.py` | 真实链路端到端驱动：离线引导 → 起服务端 → 上传发布数据集 → 能力识别 → 标注准备 → **真实 Worker 预览转换** → 领取/草稿/提交 → 历史与媒体 Range 校验 |

## 1. 前置：LeRobot 环境

转换与预览都依赖官方 `lerobot`。本机（离线/内网、无 sudo）实测可用的做法是独立 venv：

```bash
python3 -m venv ~/opt/lerobot-venv
~/opt/lerobot-venv/bin/pip install -U pip
~/opt/lerobot-venv/bin/pip install "lerobot[dataset]==0.6.1" torch torchvision h5py Pillow requests scipy \
  --index-url https://pypi.mirrors.ustc.edu.cn/simple/     # 换成本环境可用的镜像
```

版本约束（**实测踩过的坑**）：

- 必须 **lerobot 0.6.x**：0.3.x 写出的是 v2.1 布局（`data/chunk-000/episode_000000.parquet`），
  平台与 `lerobot-v3-preview` 都要求 `codebase_version` 以 `v3` 开头。
- 0.6.x 的 `LeRobotDataset.create()` 用 `rgb_encoder=RGBEncoderConfig(...)`（**默认编码器是 AV1**），
  没有 `vcodec` 参数；旧版才有 `vcodec`。工具里已做双签名适配。
- `video_files_size_in_mb` **必须是正数**：写 0 会在*读回*时抛
  `video_files_size_in_mb must be positive`（0.3.x 时代"写 0 保证单视频"的做法已失效）。
- 需要 `ffmpeg`（本机 6.1.1 已装）：转码与预览裁切都用它。

## 2. 转换 HDF5 → LeRobot v3

```bash
cd <repo>
~/opt/lerobot-venv/bin/python tools/hdf5_to_lerobot.py \
  --input data/episode_386.hdf5 \
  --output-dir ~/sp-e2e/lerobot --repo-id chatou_ep386 \
  --task "Plug the plug into the socket" \
  --include-force \
  --emit-manifest ~/sp-e2e/ep386-raw-entries.json
```

要点（详见脚本 docstring）：

- 输出即数据集根（`~/sp-e2e/lerobot/chatou_ep386`），结构满足
  `src/common/annotation.cpp::detectLeRobotV3DatasetRoot` 的全部硬性要求，脚本末尾会**自检**；
- 相机 → 特征名：`cam_d435→observation.images.base_0_rgb`、
  `cam_d405_left→…left_wrist_0_rgb`、`cam_d405_right→…right_wrist_0_rgb`
  （真机 `videos/` 目录名是**完整特征键**，平台按段名判定且允许 `.`，两种都接受）；
- 力传感器是 100 Hz（`/force_sensor_100hz/*`），按 `time_ms` 最近邻对齐到 30 fps，
  不是按帧号直接索引（那会错位 ~3.3 倍）；
- 深度默认不写：`(478,480,640) uint16` 展开成 float32 ≈ 587 MB/路，用 `--include-depth` 才打开；
- `--emit-manifest` 给出可直接用于建包清单的 `{path, role}` 列表（路径相对数据集根）。

## 3. 真实链路端到端

```bash
# 驱动本身只用系统 python3（需要 requests）；转换/预览用装有 lerobot 的 python
python3 tools/annotation_e2e_real.py \
  --dataset-dir ~/sp-e2e/lerobot/chatou_ep386 \
  --worker-python ~/opt/lerobot-venv/bin/python \
  --keep --workdir ~/sp-e2e/e2e-run
```

它会：离线引导项目/账号 → 起 `build/storage-server`（单节点）→ 上传发布数据集 →
查能力（`enabled=true`）→ 写标签 → `prepare` 建 `lerobot-v3-preview` 任务 →
**启动真实 sp-worker**（环境变量 `SP_*`，密码走 0600 文件）→ 轮询 `READY` →
校验预览包（`previews/index.json` + 每路相机 mp4）→ 领取/草稿/提交 →
校验历史与媒体 Range（200/206/HEAD/404）。成功打印 `全链路通过`，并把结果摘要写到
`<workdir>/e2e-summary.json`。

## 4. 平台侧配套（本次一并修的兼容缺陷）

`worker/sp_worker/converters.py` 在真实数据集上原本有两处会直接让准备任务 FAILED：

1. `options_rows()` 不认 HuggingFace `datasets.Dataset`（`ds.meta.episodes` 的真实形态），
   会报"episodes 元数据形态不受支持"——现在先归一成 DataFrame；
2. 视频目录按裸相机键 `videos/<相机>/` 查找，而真实 v3 是
   `videos/observation.images.<相机>/`——现在两种布局都支持（`_video_prefix_for`）；
3. `select_required_inputs()` 原本只下载 `meta/info.json` + `meta/episodes/`，
   而 LeRobot 的元数据加载还要 `meta/tasks.parquet` 与 `meta/stats.json`，缺了就会
   回退访问 HuggingFace Hub（离线环境 SSL 失败）——现在整个 `meta/` 都下载。

对应的回归用例在 `worker/tests/test_converters.py`（不需要 lerobot 即可运行）
