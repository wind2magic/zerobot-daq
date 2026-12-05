# 血缘首版契约与合成样例

配套[实施规格v1.4 §9–17](../../data-lineage-design.md#9-首版闭环权责与公共规则)和
[JSON Schema](../../contracts/lineage-v1.schema.json)。状态为DESIGNED / SPEC_FROZEN；
本目录全部为人工构造的文档向量，没有运行后端血缘功能、离线CLI、训练、发布或机器人程序。
Schema根对象故意不可直接验证，使用`$defs`中的命名定义；文件与定义的对应见[cases.json](cases.json)。

## 如何阅读和检查

从仓库根目录执行，依赖现有开发环境的`jsonschema`及仓库Python SDK路径规则：

```bash
python3 docs/examples/lineage-v1/validate.py
```

当前可运行的只有上述文档检查器。`sp-admin lineage check/pack`是待开发命令，
文档中的命令调用和预期输出不代表它们已实现；本脚本也不替代这些命令。

检查器验证命名Schema、正反样例、解析器/关系表、清单和真实文件摘要、稳定事实/节点/关系ID、
报告水位、影响路径方向、JSON/CSV对应及关联文档本地文件链接，不访问后端或网络。
2026-11-11文档校验通过：99个定义、66个样例（含17个预期拒绝）、18项解析器、28种关系、
3批交接的19个文件摘要、108节点/189边、2份CSV及关联文档本地文件链接。
影响向量另核对8个可达节点、9条边和12种传播结论的完整性及最短路径；该结果只针对这些合成输入。
新增六类内部适配器的源文件和身份摘要、两组顺序打乱/重复向量、101条关系分片、三类生命周期回执、
五种节点状态和导出下载头检查；Schema与注册表的每种关系scope/角色限制也逐项对应。
它复用当前SDK的相对路径/保留目录/前缀冲突/符号链接规则；不创建文件来探测文件系统。
JCS摘要检查只覆盖本样例的ASCII键、安全整数子集，**不是完整RFC 8785实现**；
未来功能代码必须处理完整的键排序、数值编码和Unicode规则。

## 物理隔离的三次交接

| 目录/文件 | 模拟交付内容 | 应有结论 |
|---|---|---|
| [basic-transfer](basic-transfer/manifest.json) | run、checkpoint、release，以及配置、检查点/模型清单、适配和runtime材料 | 模型能追到声明交付的100条；实际训练使用未知；没有候选批准证据 |
| [usage-transfer](usage-transfer/manifest.json) | 后补截止同一检查点的80条train使用记录，coverage=partial | 只确认所列80条，其余20条未知 |
| [robot-transfer](robot-transfer/manifest.json) | 部署目标、服务实际加载声明和episode会话绑定 | 三种事实分别成立；机器人当前状态仍未知 |
| [native-facts.json](native-facts.json) | 平台内部冻结清单的可信投影向量 | 模拟自动登记100条snapshot_contains；不是外部导入接口的合法输入 |

三个目录各自含lineage-index.json、manifest.json及checksums.sha256。
manifest.files包含索引及元数据，不包含manifest自身或checksums；checksums覆盖manifest及所有files，避免摘要循环。
索引描述必填payload_schema_version；主文档§5.2较早的解释样例未含此字段，应按§10和本目录开发。
source定位支持JSON Pointer及JSONL行号；本批三份实际材料使用整对象JSON Pointer。
文件先通过现有API上传并发布，再按[import-create.json](import-create.json)显式导入，不直接连接隔离机。

[native/snapshot-projection.json](native/snapshot-projection.json)只列出100个固定派生成员，
**不是当前训练导出器可接收的完整snapshot.json**；不包含完整QC/审核、批次及splits.json，
也不证明训练准入或正式划分有效。向量假定这100个成员均属train，用于验证100→80的查询语义。
真实实现必须读取正式冻结清单、逐集证据和固定splits，继续执行既有准入及隔离规则。

## 内部适配器和实施决策向量

[native-adapter-cases.json](native-adapter-cases.json)分别列出package/conversion/annotation/qc/review/snapshot的
完整native_fact、源材料根目录、期望subject node_id、record_sha256和evidence_id；source_ref/native_ref组合按
[决策附录](../../data-lineage-design.md#17-引擎实施决策附录2026-11-11)冻结。
[平台上下文](native-adapters/source-context.json)提供明确的合成入库映射、转换成功和正式提交事实，
不能把这些事实解释为单靠Manifest、文件名或标签就能推导出的结果。
package及review的源副本使用JCS加LF，annotation使用JSONL行，QC使用完整单集对象，snapshot使用原冻结文件。
原有native-facts.json继续服务100→80场景，与这六条小样例分别校验，不混算到同一张图。

[native-normalization-cases.json](native-normalization-cases.json)把未规范化输入与规范结果配对，
证明实时和补登记必须先对links/gaps排序去重，再分片和计算摘要；原始外部payload数组保持不变。
101条分片向量验证100/1及确定part后缀，不代表已实现outbox重启或Raft提交。
[lifecycle-cases.json](lifecycle-cases.json)中的删除、停用、purge只追加审计回执，图水位/节点/边及旧报告不变；
停用后文件仍可读时overlay为available，不能等同deleted。
[node-state-cases.json](node-state-cases.json)区分主体缺失、主体冲突、仅关系冲突及源删除；
[export-response-cases.json](export-response-cases.json)固定JSON/CSV类型、无BOM和下载头。

这些源文件用于身份和引用映射演示，不是完整生产业务输入。六类样例中的平台Manifest摘要和Blob身份是合成断言，
原始HDF5/LeRobot字节未提供；check仅核验实际携带的JSON/JSONL字节。小快照的空val/test不满足正式训练划分要求，
QC和review材料也不提供真实检测、授权或审核通过证据。

## 摘要和材料可读性

随目录携带的所有JSON文件、索引、清单及其size_bytes/SHA-256都对应真实样例字节，检查器会重算。
checkpoint-files.json、model-files.json、runtime-files.json内指向的权重及推理程序没有携带，
其中a/b/c重复组成的文件摘要是合成占位值，**没有核验这些缺席文件的字节**。
external_refs注明保留位置和摘要口径；没有权重也允许登记来源，不能把“清单完整”显示为“权重已核验”。

import-create等API样例中的平台package_id、manifest_digest是模拟固定引用，
不对应本仓库真实服务器上的包或平台Manifest。离线交接manifest和平台Manifest是不同对象，摘要不能替换。
query-export的availability_overlay模拟登记后源证据文件缺失，与权重未回传是两件事。
证据登记副本和旧报告仍保留，当前源文件可能已不可读取。

## 查询、预期和反例

| 向量 | 用途 |
|---|---|
| [parser-registry.json](parser-registry.json)、[relation-registry.json](relation-registry.json) | 18项解析器、28种关系的类型、方向和传播边界 |
| [fact-digests.json](fact-digests.json)、[graph-vectors.json](graph-vectors.json) | 稳定事实摘要/证据ID及108节点、189边的合成图；不代表索引代码已执行 |
| [query-before-usage.json](query-before-usage.json) | 水位9：已交付100条，实际使用unknown，confirmed计数为null |
| [query-after-usage.json](query-after-usage.json) | 水位10：已确认80条，其余20条未知；不改写水位9的旧报告 |
| [query-page.json](query-page.json)、[query-export.json](query-export.json) | 同一报告首屏50条及完整JSON导出；cursor是合成占位字符串，未实现签发/解析 |
| [impact-member.json](impact-member.json)、[impact-member.csv](impact-member.csv) | 单成员的声明来源、确认训练、episode使用路径；不证明失败因果 |
| [empty-impact.csv](empty-impact.csv) | 无impact时仍输出REPORT行，保留水位、缺口和截断说明 |
| [expected-scenarios.json](expected-scenarios.json) | 100条来源、80条确认、旧报告不变、离线机器人状态及无权重回传的断言 |
| invalid-*.json | 17个预期拒绝的文档反例；增加native数组顺序、QC错误摘要对象、非法scope/角色；部分需要语义检查 |

CSV固定14列及注入防护规则见主规格§13.3，结构化列为紧凑JSON，不能将CSV重新导入为源事实。
来源、训练、批准、适配、加载和任务使用分别解释，路径条数不等于模型或机器人数量。
本次检查结果应记录为文档契约检查。JA-LINEAGE-001至021的真实浏览器、分布式恢复及真实隔离
交接验收仍保持NOT_EXECUTED；引擎/HTTP与离线工具已实现（2026-11-24 回填），CAP-LINEAGE
能力状态为CURRENT，验收未闭环。
