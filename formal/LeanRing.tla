---- MODULE LeanRing ----
(*
  Abstract model of the lean-ring session, completion queue and reader-slot
  protocol in bpu_hw_io_x5.c.

  This is a finite model of the software protocol, not a model of the BPU
  hardware or of CPU memory ordering. Queue entries are generations rather
  than task payloads. Two reader threads ("a" and "b") share the session
  owned by file "w"; the other files can detach and re-attach the session.

  A reader holds slotOwner from snapshot through copy_to_user() and commit.
  It releases the slot while waiting for data or for another reader's slot.
  Nonblocking/error early returns change no shared state (TLA stuttering).
  The driver assumes one hardware completion per reserved signaled task; the
  hardware overrun failsafe (queue-full drop) is outside this model. The
  generation counter is bounded to keep the state space finite.
*)
EXTENDS Integers, Sequences

Depth == 2
MaxRead == 2
GenLimit == 4

Files == {"r", "w", "o"}
Readers == {"a", "b"}
Modes == {"read", "write"}
Owners == {"r", "w", "o", "none"}
OwnerModes == {"read", "write", "none"}
SlotOwners == {"none"} \cup Readers
ReaderStates == {"idle", "waitData", "waitSlot", "copying"}
NONE == "none"

ReadFile(r) == "w"

VARIABLES attached, owner, ownerMode, generation, queue, outstanding,
          slotOwner, slotGen, slotCount, readerState, waitGen

vars == <<attached, owner, ownerMode, generation, queue, outstanding,
          slotOwner, slotGen, slotCount, readerState, waitGen>>

Init ==
  attached = FALSE /\ owner = NONE /\ ownerMode = NONE /\ generation = 1 /\
  queue = <<>> /\ outstanding = 0 /\
  slotOwner = NONE /\ slotGen = 0 /\ slotCount = 0 /\
  readerState = [r \in Readers |-> "idle"] /\
  waitGen = [r \in Readers |-> 0]

(* A read-only attach attempt is a stuttering step. A writable attach starts
   a new session and resets the queue, but does not cancel an older copy: its
   slot and reader state stay in place until the copy finishes and sees the
   generation mismatch. *)
Attach(f, m) ==
  ~attached /\ f \in Files /\ m \in Modes /\ generation < GenLimit /\
  IF m = "write" THEN
    attached' = TRUE /\ owner' = f /\ ownerMode' = m /\
    generation' = generation + 1 /\ queue' = <<>> /\ outstanding' = 0 /\
    UNCHANGED <<slotOwner, slotGen, slotCount, readerState, waitGen>>
  ELSE
    UNCHANGED vars

Detach ==
  attached /\ generation < GenLimit /\
  attached' = FALSE /\ owner' = NONE /\ ownerMode' = NONE /\
  generation' = generation + 1 /\
  UNCHANGED <<queue, outstanding, slotOwner, slotGen, slotCount,
              readerState, waitGen>>

Submit(f, n) ==
  attached /\ owner = f /\ ownerMode = "write" /\ n \in 1..Depth /\
  outstanding + n <= Depth /\
  outstanding' = outstanding + n /\
  UNCHANGED <<attached, owner, ownerMode, generation, queue,
              slotOwner, slotGen, slotCount, readerState, waitGen>>

(* Complete models a hardware completion for a task that was submitted and
   has not yet completed: outstanding > Len(queue) means at least one
   reserved task is still in flight. A stale generation is ignored. *)
Complete(gen) ==
  attached /\ gen \in 1..GenLimit /\
  IF gen = generation /\ outstanding > Len(queue) THEN
    queue' = Append(queue, gen) /\
    UNCHANGED <<attached, owner, ownerMode, generation, outstanding,
                slotOwner, slotGen, slotCount, readerState, waitGen>>
  ELSE
    UNCHANGED vars

(* Reader-slot transitions. A transaction can start only when the queue is
   nonempty; empty reads never claim the slot. *)
ReadClaim(r) ==
  readerState[r] = "idle" /\ attached /\ owner = ReadFile(r) /\
  Len(queue) > 0 /\ slotOwner = NONE /\
  readerState' = [readerState EXCEPT ![r] = "copying"] /\
  slotOwner' = r /\ slotGen' = generation /\
  slotCount' = (IF Len(queue) < MaxRead THEN Len(queue) ELSE MaxRead) /\
  UNCHANGED <<attached, owner, ownerMode, generation, queue, outstanding,
              waitGen>>

ReadWaitData(r) ==
  readerState[r] = "idle" /\ attached /\ owner = ReadFile(r) /\
  Len(queue) = 0 /\
  readerState' = [readerState EXCEPT ![r] = "waitData"] /\
  waitGen' = [waitGen EXCEPT ![r] = generation] /\
  UNCHANGED <<attached, owner, ownerMode, generation, queue, outstanding,
              slotOwner, slotGen, slotCount>>

ReadWaitSlot(r) ==
  readerState[r] = "idle" /\ attached /\ owner = ReadFile(r) /\
  Len(queue) > 0 /\ slotOwner /= NONE /\
  readerState' = [readerState EXCEPT ![r] = "waitSlot"] /\
  waitGen' = [waitGen EXCEPT ![r] = generation] /\
  UNCHANGED <<attached, owner, ownerMode, generation, queue, outstanding,
              slotOwner, slotGen, slotCount>>

(* A sleeping reader is woken by data / slot release or by a session change,
   then loops back to the idle state to re-check the session and slot. *)
WakeData(r) ==
  readerState[r] = "waitData" /\
  (Len(queue) > 0 \/ ~attached \/ owner /= ReadFile(r) \/
   generation /= waitGen[r]) /\
  readerState' = [readerState EXCEPT ![r] = "idle"] /\
  waitGen' = [waitGen EXCEPT ![r] = 0] /\
  UNCHANGED <<attached, owner, ownerMode, generation, queue, outstanding,
              slotOwner, slotGen, slotCount>>

WakeSlot(r) ==
  readerState[r] = "waitSlot" /\
  (slotOwner = NONE \/ ~attached \/ owner /= ReadFile(r) \/
   generation /= waitGen[r]) /\
  readerState' = [readerState EXCEPT ![r] = "idle"] /\
  waitGen' = [waitGen EXCEPT ![r] = 0] /\
  UNCHANGED <<attached, owner, ownerMode, generation, queue, outstanding,
              slotOwner, slotGen, slotCount>>

SessionMatchesSlot(r) ==
  attached /\ owner = ReadFile(r) /\ generation = slotGen

DropFirst(q, n) ==
  IF n = Len(q) THEN <<>> ELSE SubSeq(q, n + 1, Len(q))

Consumed(o, n) == IF o >= n THEN o - n ELSE 0

CopyFail(r) ==
  slotOwner = r /\ readerState[r] = "copying" /\
  slotOwner' = NONE /\ slotGen' = 0 /\ slotCount' = 0 /\
  readerState' = [readerState EXCEPT ![r] = "idle"] /\
  UNCHANGED <<attached, owner, ownerMode, generation, queue, outstanding,
              waitGen>>

(* A stale copy may return its copied records, but must not commit them and
   must still release the slot. A matching copy consumes exactly the
   snapshot's entry count. *)
CopySucceed(r) ==
  slotOwner = r /\ readerState[r] = "copying" /\
  slotOwner' = NONE /\ slotGen' = 0 /\ slotCount' = 0 /\
  readerState' = [readerState EXCEPT ![r] = "idle"] /\
  IF SessionMatchesSlot(r) THEN
    queue' = DropFirst(queue, slotCount) /\
    outstanding' = Consumed(outstanding, slotCount) /\
    UNCHANGED <<attached, owner, ownerMode, generation, waitGen>>
  ELSE
    UNCHANGED <<attached, owner, ownerMode, generation, queue, outstanding,
                waitGen>>

AttachAny == \E f \in Files, m \in Modes : Attach(f, m)
SubmitAny == \E f \in Files, n \in 1..Depth : Submit(f, n)
CompleteAny == \E gen \in 1..GenLimit : Complete(gen)
ReadClaimAny == \E r \in Readers : ReadClaim(r)
ReadWaitDataAny == \E r \in Readers : ReadWaitData(r)
ReadWaitSlotAny == \E r \in Readers : ReadWaitSlot(r)
WakeDataAny == \E r \in Readers : WakeData(r)
WakeSlotAny == \E r \in Readers : WakeSlot(r)
CopyFailAny == \E r \in Readers : CopyFail(r)
CopySucceedAny == \E r \in Readers : CopySucceed(r)
StaleCopySucceed ==
  \E r \in Readers : CopySucceed(r) /\ ~SessionMatchesSlot(r)
MatchingCopySucceed ==
  \E r \in Readers : CopySucceed(r) /\ SessionMatchesSlot(r)

Next ==
  AttachAny \/ Detach \/ SubmitAny \/ CompleteAny \/
  ReadClaimAny \/ ReadWaitDataAny \/ ReadWaitSlotAny \/
  WakeDataAny \/ WakeSlotAny \/ CopyFailAny \/ CopySucceedAny

Spec == Init /\ [][Next]_vars

TypeOK ==
  attached \in BOOLEAN /\ owner \in Owners /\
  ownerMode \in OwnerModes /\ generation \in 1..GenLimit /\
  queue \in Seq(1..GenLimit) /\ outstanding \in 0..Depth /\
  slotOwner \in SlotOwners /\ slotGen \in 0..GenLimit /\
  slotCount \in 0..MaxRead /\
  \A r \in Readers :
    readerState[r] \in ReaderStates /\ waitGen[r] \in 0..GenLimit

CapacityOK ==
  Len(queue) <= Depth /\ outstanding \in 0..Depth /\
  Len(queue) <= outstanding

OwnerOK == ~attached \/ (owner \in Files /\ ownerMode = "write")

QueueGenOK ==
  ~attached \/ \A i \in 1..Len(queue) : queue[i] = generation

SlotOK ==
  /\ (slotOwner = NONE => slotGen = 0 /\ slotCount = 0)
  /\ (slotOwner /= NONE =>
        slotGen \in 1..GenLimit /\ slotCount \in 1..MaxRead)
  /\ \A r \in Readers :
       (readerState[r] = "copying") <=> (slotOwner = r)

WaitGenOK ==
  \A r \in Readers :
    /\ (readerState[r] \in {"waitData", "waitSlot"} =>
          waitGen[r] \in 1..GenLimit)
    /\ (readerState[r] \in {"idle", "copying"} => waitGen[r] = 0)

(* Temporal safety properties for the read transaction. *)
NoLostOnFault ==
  [][CopyFailAny =>
       UNCHANGED <<attached, owner, ownerMode, generation, queue,
                   outstanding>>]_vars

NoStaleCommit ==
  [][StaleCopySucceed => UNCHANGED <<queue, outstanding>>]_vars

ReadCommitOK ==
  [][MatchingCopySucceed =>
       queue' = DropFirst(queue, slotCount) /\
       outstanding' = Consumed(outstanding, slotCount)]_vars

====
