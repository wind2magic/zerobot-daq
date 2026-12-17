# AI v1.1 合成契约示例

这些文件配套 [实施规格](../../ai-annotation-qc-design.md) 和 [Schema](../../contracts/ai-v1.schema.json)。
所有 ID、地址、模型、摘要、时间、用量、图像和判断均为合成数据；不是模型运行、端点批准或真实标注质量证据。
域名使用 `.invalid`，不会请求模型；JSON 请求体不含 Authorization 值。

## 文件与用途

- `cases.json`：平台请求、任务记录、模型输出、错误及有意不合法示例的 Schema 定义和预期结果。
- `wire-cases.json`：8 组模型请求/响应；标注覆盖两协议×三种输出模式，QC 覆盖两协议的严格 Schema。
- `profile-*.json`、`prompt-create.json`、`endpoint-public.json`：管理员配置；预算值只是示例，部署时必须显式填写。
- `task-create-*.json`：手动创建任务；示例 consent/Manifest 摘要是占位，实际请求需按实施规格复算。
- `task-queued.json`：任务详情包装与可执行动作；其输入清单大小、摘要和窗口 ID 按本地合成清单计算。
- `input-manifest.json`：JCS UTF-8 字节示例，无末尾换行；文件描述中的源视频和标签 Blob 为合成引用。
- `materialization.json`：单图物料化记录的结构示例；图像大小和摘要对应 synthetic-frame.jpg，采样数、请求大小和摘要为合成值，不是提取器实际输出。
- `profile-check-*.json`：合成连通性检查领取/回报；`formal-event.json` 展示导入时省略 null 属性的规范化。
- `worker-*.json`：领取、续租、调用授权、成功或失败窗口回报；示例令牌不能认证。
- `draft-import.json`、`finding-ack.json`：导入草稿和人工证据确认，均不直接产生正式质量结论。
- `model-*.json`：适配器读取的统一 envelope；`model-empty.json` 是合法空候选，不能用于表示调用失败。
- `synthetic-frame.jpg`：生成的 1×1 灰色 JPEG，仅证明示例编码一致；不是效果测试画面。

Schema 是 `$defs` 注册表，根对象故意不可直接实例化。每个文件用 `cases.json` 指定的定义校验；
语义条件（时间先后、目标类型、输出完整性等）由校验脚本补查。权限、Raft、并发、真实源文件摘要、
远程服务、训练准入和页面状态必须由实施规格的后续测试验证，脚本不证明这些功能已经实现。

模型 wire 请求中的 Schema 已展开，并将标签与 evidence ID 固定为本合成上下文的枚举；实际适配器必须
从当前任务和窗口生成，不复用示例枚举。`chat_token_field=max_tokens` 的配置分支由主规格定义，
示例采用 `max_completion_tokens`；不能遇到错误后自动切换。

## 标注候选的 `note`

标注候选（`ANNOTATION_CANDIDATE`）的每个条目带一个自由文本标注词 `note`；QC 候选不接受该键。
服务端把它当作**可选**：缺省表示旧结果未提供，校验只要求合法 UTF-8 且不超过 512 字节，不拒绝控制字符；
Worker 侧把它当作**必填**：去空白后必须非空，超限或非法直接 fail closed，不截断、不重试。
导入时 `note` 写入事件的 `note` 字段并参与溯源摘要；时间轴框体显示的就是这段文字。

## 校验

从仓库根目录执行（仅依赖 Python 和 jsonschema，不需要 API key 或服务端）：

```bash
python3 docs/examples/ai-v1/validate.py
```

脚本检查 Schema 本身、平台/模型正反例、八组 wire 字段与输出一致性、严格输出 Schema、JPEG data URL，
并检查相关文档的本地文件链接。期望为零退出，打印用例、wire 和链接计数。
它不会连接模型、修改示例或更新任何运行验收状态。
