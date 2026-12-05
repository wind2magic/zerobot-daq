-------------------------- MODULE MembershipLog --------------------------
EXTENDS Naturals, Sequences, FiniteSets, TLC
CONSTANTS Nodes, InitialVoters, Values, MaxTerm, MaxLen
VARIABLES term, role, voted, votes, logs, committed, decided
vars == <<term, role, voted, votes, logs, committed, decided>>
LastTerm(s) == IF Len(s) = 0 THEN 0 ELSE s[Len(s)].term
LastConf(s) == CHOOSE i \in 0..Len(s) :
    (IF i = 0 THEN TRUE ELSE s[i].kind = "conf") /\
    (\A j \in (i+1)..Len(s) : s[j].kind # "conf")
Active(n) == IF LastConf(logs[n]) = 0 THEN InitialVoters
             ELSE logs[n][LastConf(logs[n])].members
Quorum(S,C) == Cardinality(S \cap C)*2 > Cardinality(C)
UpToDate(a,b) == LastTerm(a) > LastTerm(b) \/
    (LastTerm(a) = LastTerm(b) /\ Len(a) >= Len(b))
Witness(s,i) == {<<j,s[j]>> : j \in 1..i}
Init == /\ term = [n \in Nodes |-> 0]
    /\ role = [n \in Nodes |-> "follower"]
    /\ voted = [n \in Nodes |-> [t \in 0..MaxTerm |-> {}]]
    /\ votes = [n \in Nodes |-> {}]
    /\ logs = [n \in Nodes |-> <<>>]
    /\ committed = [n \in Nodes |-> 0]
    /\ decided = {}
Campaign(n) == /\ n \in Active(n) /\ term[n] < MaxTerm
    /\ term' = [term EXCEPT ![n] = @+1]
    /\ role' = [role EXCEPT ![n] = "candidate"]
    /\ voted' = [voted EXCEPT ![n][term[n]+1] = {n}]
    /\ votes' = [votes EXCEPT ![n] = {n}]
    /\ UNCHANGED <<logs,committed,decided>>
Vote(a,b) == /\ a \in Active(b) /\ b \in Active(b)
    /\ role[a] = "candidate" /\ term[a] >= term[b]
    /\ voted[b][term[a]] \in {{},{a}} /\ UpToDate(logs[a],logs[b])
    /\ term' = [term EXCEPT ![b] = term[a]]
    /\ voted' = [voted EXCEPT ![b][term[a]] = {a}]
    /\ votes' = [votes EXCEPT ![a] = @ \cup {b}]
    /\ role' = IF a=b THEN role ELSE [role EXCEPT ![b] = "follower"]
    /\ UNCHANGED <<logs,committed,decided>>
Elect(n) == /\ role[n] = "candidate" /\ n \in Active(n)
    /\ Quorum(votes[n],Active(n))
    /\ role' = [role EXCEPT ![n] = "leader"]
    /\ UNCHANGED <<term,voted,votes,logs,committed,decided>>
Propose(n,v) == /\ role[n] = "leader" /\ n \in Active(n) /\ Len(logs[n]) < MaxLen
    /\ logs' = [logs EXCEPT ![n] = Append(@,
        [term |-> term[n],kind |-> "data",value |-> v,members |-> {}])]
    /\ UNCHANGED <<term,role,voted,votes,committed,decided>>
(* 配置作为真实日志条目；追加即影响本地多数派，不要求全体日志一致。 *)
ProposeConf(n,C) == /\ role[n] = "leader" /\ n \in Active(n)
    /\ C \subseteq Nodes /\ Cardinality(C) >= 2 /\ Len(logs[n]) < MaxLen
    /\ Cardinality((C \ Active(n)) \cup (Active(n) \ C)) = 1
    /\ LastConf(logs[n]) <= committed[n]
    (* 对应引擎入口 ReadIndex 的本任期已提交前置，非全体一致的假设。 *)
    /\ committed[n] > 0 /\ logs[n][committed[n]].term = term[n]
    /\ logs' = [logs EXCEPT ![n] = Append(@,
        [term |-> term[n],kind |-> "conf",value |-> 0,members |-> C])]
    /\ UNCHANGED <<term,role,voted,votes,committed,decided>>
(* 整个后缀一次复制是消息合并；k为AppendEntries前缀核对点，截断同步回滚Active。 *)
Replicate(a,b,k) == /\ a # b /\ role[a] = "leader" /\ a \in Active(b)
    /\ term[a] >= term[b] /\ k \in 0..Len(logs[a]) /\ k <= Len(logs[b])
    /\ (IF k=0 THEN TRUE ELSE logs[a][k].term = logs[b][k].term)
    /\ logs' = [logs EXCEPT ![b] = logs[a]]
    /\ term' = [term EXCEPT ![b] = term[a]]
    /\ role' = [role EXCEPT ![b] = "follower"]
    /\ committed' = [committed EXCEPT ![b] =
        IF committed[a] > @ THEN committed[a] ELSE @]
    /\ decided' = decided \cup Witness(logs[a],committed[a])
    /\ UNCHANGED <<voted,votes>>
Commit(n,i) == /\ role[n] = "leader"
    /\ i \in (committed[n]+1)..Len(logs[n]) /\ logs[n][i].term = term[n]
    /\ Quorum({m \in Nodes : Len(logs[m]) >= i /\
        SubSeq(logs[m],1,i) = SubSeq(logs[n],1,i)},Active(n))
    /\ committed' = [committed EXCEPT ![n] = i]
    /\ decided' = decided \cup Witness(logs[n],i)
    /\ role' = IF n \in Active(n) THEN role ELSE [role EXCEPT ![n] = "follower"]
    /\ UNCHANGED <<term,voted,votes,logs>>
Next == (\E n \in Nodes : Campaign(n) \/ Elect(n))
    \/ (\E n \in Nodes,v \in Values : Propose(n,v))
    \/ (\E n \in Nodes,C \in SUBSET Nodes : ProposeConf(n,C))
    \/ (\E a,b \in Nodes : Vote(a,b) \/ (\E k \in 0..MaxLen : Replicate(a,b,k)))
    \/ (\E n \in Nodes,i \in 1..MaxLen : Commit(n,i))
ElectionSafety == \A a,b \in Nodes :
    (role[a]="leader" /\ role[b]="leader" /\ term[a]=term[b]) => a=b
LogMatching == \A a,b \in Nodes,i \in 1..MaxLen :
    (i<=Len(logs[a]) /\ i<=Len(logs[b]) /\ logs[a][i].term=logs[b][i].term)
    => SubSeq(logs[a],1,i)=SubSeq(logs[b],1,i)
CommitSafety == \A x,y \in decided : x[1]=y[1] => x[2]=y[2]
CommittedPresent == \A n \in Nodes : committed[n] <= Len(logs[n])
Spec == Init /\ [][Next]_vars
=============================================================================
