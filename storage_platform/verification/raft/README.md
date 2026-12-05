# Raft 有界 safety 模型（尚未运行 TLC）

运行入口：`java -cp /path/to/tla2tools.jar tlc2.TLC -config verification/raft/RaftSafety.cfg verification/raft/RaftSafety.tla`。
记录工具版本、提交、状态数、耗时和退出码；任何反例必须保存轨迹并映射到实现回归。

覆盖投票单任期唯一、选举日志新旧判定、AppendEntries 前缀/截断、当前任期多数提交。
不假设网络及时性，不声明 liveness。重启抽象为保留持久 term/voted/log 后继续运行。
`decided` 是历史见证，CommitSafety 检查同索引没有两个已提交值。

成员变更当前采用“日志全体一致后一次切换一个成员”的强前置抽象，不能证明真实实现的
未提交配置、joint consensus、配置日志丢失、快照配置安装安全。实际代码采用自身的单步
成员协议，必须继续细化逐消息/配置日志模型并对照永久回归；本模型不能关闭 P1-2 的成员
子集验收。磁盘 torn write、快照安装、时钟和资源约束也由实现级故障注入补充。

未运行 TLC，不记录无反例结论；三节点 72h 混沌亦未执行。

`MembershipLog.tla/.cfg` 补充逐节点配置日志模型：raft_conf随日志复制，追加即改变本地
active voters，截断随日志回滚，一次一条待提交配置，提交历史保留见证；引擎入口的
ReadIndex本任期已提交前置显式建模。它不再要求全体日志一致，可以搜索配置分歧下的
反例。运行时将上面命令的文件名改为MembershipLog，保存原始轨迹，不预设检查必过。
仍抽象掉learner追平、逐段AppendEntries、快照安装、驱逐窗口和真实消息队列；移除自身的
退位细节也须继续对照实现。四节点/三任期/三条目的有界无反例也不能推广为无限状态证明。
本轮未运行TLC，完整成员子集验收与第三方审计均保持待执行。
