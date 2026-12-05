--------------------------- MODULE RaftSafety ---------------------------
EXTENDS Naturals, Sequences, FiniteSets, TLC
CONSTANTS Nodes, Values, MaxTerm, MaxLen
VARIABLES term, role, voted, logs, voters, votes, decided
vars == <<term, role, voted, logs, voters, votes, decided>>
Quorum(S, C) == Cardinality(S \cap C) * 2 > Cardinality(C)
LastTerm(s) == IF Len(s) = 0 THEN 0 ELSE s[Len(s)].term
UpToDate(a, b) == LastTerm(a) > LastTerm(b) \/
                 (LastTerm(a) = LastTerm(b) /\ Len(a) >= Len(b))
Init == /\ term = [n \in Nodes |-> 0]
        /\ role = [n \in Nodes |-> "follower"]
        /\ voted = [n \in Nodes |-> [t \in 0..MaxTerm |-> {}]]
        /\ logs = [n \in Nodes |-> <<>>]
        /\ voters = Nodes
        /\ votes = [n \in Nodes |-> {}]
        /\ decided = {}
Campaign(n) == /\ n \in voters /\ term[n] < MaxTerm
    /\ term' = [term EXCEPT ![n] = @ + 1]
    /\ role' = [role EXCEPT ![n] = "candidate"]
    /\ voted' = [voted EXCEPT ![n][term[n]+1] = {n}]
    /\ votes' = [votes EXCEPT ![n] = {n}]
    /\ UNCHANGED <<logs, voters, decided>>
Vote(a,b) == /\ a \in voters /\ b \in voters /\ role[a] = "candidate"
    /\ term[a] >= term[b] /\ voted[b][term[a]] \in {{}, {a}}
    /\ UpToDate(logs[a],logs[b])
    /\ term' = [term EXCEPT ![b] = term[a]]
    /\ voted' = [voted EXCEPT ![b][term[a]] = {a}]
    /\ votes' = [votes EXCEPT ![a] = @ \cup {b}]
    /\ role' = IF a = b THEN role ELSE [role EXCEPT ![b] = "follower"]
    /\ UNCHANGED <<logs, voters, decided>>
Elect(n) == /\ role[n] = "candidate" /\ n \in voters /\ Quorum(votes[n],voters)
    /\ role' = [role EXCEPT ![n] = "leader"]
    /\ UNCHANGED <<term, voted, logs, voters, votes, decided>>
Propose(n,v) == /\ role[n] = "leader" /\ n \in voters /\ Len(logs[n]) < MaxLen
    /\ logs' = [logs EXCEPT ![n] = Append(@,[term |-> term[n], value |-> v])]
    /\ UNCHANGED <<term, role, voted, voters, votes, decided>>
Replicate(a,b,k) == /\ a # b /\ role[a] = "leader" /\ a \in voters
    /\ term[a] >= term[b] /\ k \in 0..Len(logs[a]) /\ k <= Len(logs[b])
    /\ (k = 0 \/ logs[a][k].term = logs[b][k].term)
    /\ logs' = [logs EXCEPT ![b] = logs[a]]
    /\ term' = [term EXCEPT ![b] = term[a]]
    /\ role' = [role EXCEPT ![b] = "follower"]
    /\ UNCHANGED <<voted, voters, votes, decided>>
Commit(n,i) == /\ n \in voters /\ role[n] = "leader" /\ i \in 1..Len(logs[n])
    /\ logs[n][i].term = term[n]
    /\ Quorum({m \in voters : Len(logs[m]) >= i /\ SubSeq(logs[m],1,i) = SubSeq(logs[n],1,i)},voters)
    /\ decided' = decided \cup {<<j,logs[n][j]>> : j \in 1..i}
    /\ UNCHANGED <<term, role, voted, logs, voters, votes>>
(* 单成员变更抽象为：旧集合全体日志相同后切换。此强前置不覆盖真实配置日志复制。 *)
ChangeMembers(n,C) == /\ n \in voters /\ role[n] = "leader" /\ C \subseteq Nodes
    /\ Cardinality(C) >= 2 /\ Cardinality((C \ voters) \cup (voters \ C)) = 1
    /\ \A m \in voters \cup C : logs[m] = logs[n]
    /\ voters' = C
    /\ votes' = [m \in Nodes |-> {}]
    /\ role' = [m \in Nodes |-> "follower"]
    /\ UNCHANGED <<term, voted, logs, decided>>
Next == (\E n \in Nodes : Campaign(n) \/ Elect(n))
    \/ (\E a,b \in Nodes : Vote(a,b) \/ (\E k \in 0..MaxLen : Replicate(a,b,k)))
    \/ (\E n \in Nodes,v \in Values : Propose(n,v))
    \/ (\E n \in Nodes,i \in 1..MaxLen : Commit(n,i))
    \/ (\E n \in Nodes,C \in SUBSET Nodes : ChangeMembers(n,C))
ElectionSafety == \A a,b \in Nodes :
    (role[a] = "leader" /\ role[b] = "leader" /\ term[a] = term[b]) => a = b
LogMatching == \A a,b \in Nodes,i \in 1..MaxLen :
    (i <= Len(logs[a]) /\ i <= Len(logs[b]) /\ logs[a][i].term = logs[b][i].term)
    => SubSeq(logs[a],1,i) = SubSeq(logs[b],1,i)
CommitSafety == \A x,y \in decided : x[1] = y[1] => x[2] = y[2]
Spec == Init /\ [][Next]_vars
=============================================================================
