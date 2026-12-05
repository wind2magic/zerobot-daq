# 历史版本启动水位保护回移

这两个补丁仅补充启动时的命令版本水位检查，不提高旧版本支持的命令版本，也不修改
已应用的数据、快照或日志。检查在恢复前和恢复后、RPC/选举线程启动前执行；水位高于
二进制支持版本时记录 `engine.command_version_rejected` 并使启动失败。

| 补丁 | 历史源码基线 | 支持的 command_version |
| --- | --- | --- |
| `n-1-command-watermark-startup.patch` | `c3a359fdaee64cf3ddd470e2c9f8460439345bb0` | 5 |
| `n-2-command-watermark-startup.patch` | `48f66f3a643776dd45b1c293eafcdabe2dcdd62d` | 4 |

在对应源码的独立目录中应用，例如：

```bash
patch --dry-run -p1 < /path/to/n-1-command-watermark-startup.patch
patch -p1 < /path/to/n-1-command-watermark-startup.patch
```

仅修改当前版本不能让已经发布的旧二进制获得这项保护。没有启动保护的旧版本不能
直接指向已应用更高 cv 的数据目录；应恢复其升级前冷备，或发布带该修复的旧分支补丁版。
回移构建须使用新的版本标识，保留原始 commit、补丁 SHA256、构建/依赖版本和二进制
SHA256。不能覆盖历史发布归档，也不能把本地补丁构建标为原始发布物。

两个补丁已在所列源码上完成实际应用和独立构建。2026-10-26 本机最终实跑：
N-1/N-2→current、snapshot-format、cv-watermark、cold-rollback 五组合 5/5 通过
（303.226 秒）；额外 N-2 cv-watermark 的六项校验全部通过（32.298 秒）。
两种旧包均在高于自身支持的水位 7 下于 startup 拒绝启动，不暴露 ready。

新包位于 `/tmp/sp-release-backports`，均明确标记
`source_kind=historical-source-backport-build`、`published_release_evidence=false`，
保留独立依赖、SHA256、构建版本、父二进制与补丁摘要。原历史包未覆盖。
正式发布物目录 `/home/user/zerobot/daq/test` 仍为空；正式来源及其五组合验收仍未闭合，
缺输入入口保持 exit 2，不得用本地回移结果改为通过或跳过。
完整运行证据见 `scripts/existing_checks_evidence.md` 文末与
`/tmp/sp-nonci-20261026/closure/upgrade-backport-final.json`。
