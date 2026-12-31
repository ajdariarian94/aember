-------------------------- MODULE AddedContainers --------------------------
(***************************************************************************)
(* aember-containerd adding a container to a running device and removing   *)
(* it again (control.h: "add", "remove"), with power losses at any step.   *)
(*                                                                         *)
(* Disk: the installed directory (dir), the version before it (prev) and   *)
(* the entry in /var/lib/aember/containers.json (listed). At boot         *)
(* containerd starts exactly what is listed; Recover() (install.cpp) turns *)
(* a <name>.prev without a <name> back into <name>.                        *)
(*                                                                         *)
(* The client (the fleet agent) wants the container there or not, changes  *)
(* its mind, and asks again until the device agrees.                       *)
(*                                                                         *)
(* ListFirst = TRUE is the wrong order for an add (list, then install).    *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS MaxLosses, MaxChanges, ListFirst

ASSUME MaxLosses \in Nat /\ MaxChanges \in Nat /\ ListFirst \in BOOLEAN

VARIABLES
    dir, prev, listed,  \* on disk
    running,            \* the container runs
    pc,                 \* containerd: between steps of a request
    want,               \* the client wants it there
    losses, changes

vars == <<dir, prev, listed, running, pc, want, losses, changes>>

PCs == {"boot", "idle", "add_install", "add_list", "add_start",
        "rm_unlist", "rm_prev", "rm_dir"}

TypeOK ==
    /\ dir \in BOOLEAN /\ prev \in BOOLEAN /\ listed \in BOOLEAN
    /\ running \in BOOLEAN /\ pc \in PCs /\ want \in BOOLEAN
    /\ losses \in 0..MaxLosses /\ changes \in 0..MaxChanges

Init ==
    /\ dir = FALSE /\ prev = FALSE /\ listed = FALSE /\ running = FALSE
    /\ pc = "boot" /\ want = FALSE /\ losses = 0 /\ changes = 0

Env == <<want, losses, changes>>

(* Recover, then start what is listed. *)
Boot ==
    /\ pc = "boot"
    /\ dir' = (dir \/ prev)
    /\ prev' = (prev /\ dir)
    /\ running' = (listed /\ dir')
    /\ pc' = "idle"
    /\ UNCHANGED <<listed, Env>>

(* "add": refused when it is listed already. *)
AskAdd ==
    /\ pc = "idle" /\ want /\ ~listed
    /\ pc' = IF ListFirst THEN "add_list" ELSE "add_install"
    /\ UNCHANGED <<dir, prev, listed, running, Env>>

(* pkg::Install: atomic; what was left there becomes prev. *)
AddInstall ==
    /\ pc = "add_install"
    /\ prev' = (prev \/ dir) /\ dir' = TRUE
    /\ pc' = IF ListFirst THEN "add_start" ELSE "add_list"
    /\ UNCHANGED <<listed, running, Env>>

AddList ==
    /\ pc = "add_list"
    /\ listed' = TRUE
    /\ pc' = IF ListFirst THEN "add_install" ELSE "add_start"
    /\ UNCHANGED <<dir, prev, running, Env>>

AddStart ==
    /\ pc = "add_start"
    /\ running' = TRUE /\ pc' = "idle"
    /\ UNCHANGED <<dir, prev, listed, Env>>

(* A later update keeps the version before. *)
Update ==
    /\ pc = "idle" /\ listed /\ dir
    /\ prev' = TRUE
    /\ UNCHANGED <<dir, listed, running, pc, Env>>

(* "remove": also for one that isn't listed any more but left something   *)
(* behind (a remove that was cut off). Stopped before anything goes.       *)
AskRemove ==
    /\ pc = "idle" /\ ~want /\ (listed \/ dir \/ prev)
    /\ running' = FALSE /\ pc' = "rm_unlist"
    /\ UNCHANGED <<dir, prev, listed, Env>>

RmUnlist ==
    /\ pc = "rm_unlist"
    /\ listed' = FALSE /\ pc' = "rm_prev"
    /\ UNCHANGED <<dir, prev, running, Env>>

(* prev first: Recover would bring it back as <name>. *)
RmPrev ==
    /\ pc = "rm_prev"
    /\ prev' = FALSE /\ pc' = "rm_dir"
    /\ UNCHANGED <<dir, listed, running, Env>>

RmDir ==
    /\ pc = "rm_dir"
    /\ dir' = FALSE /\ pc' = "idle"
    /\ UNCHANGED <<prev, listed, running, Env>>

PowerLoss ==
    /\ losses < MaxLosses
    /\ losses' = losses + 1
    /\ running' = FALSE /\ pc' = "boot"
    /\ UNCHANGED <<dir, prev, listed, want, changes>>

ChangeMind ==
    /\ changes < MaxChanges
    /\ want' = ~want /\ changes' = changes + 1
    /\ UNCHANGED <<dir, prev, listed, running, pc, losses>>

Containerd == Boot \/ AskAdd \/ AddInstall \/ AddList \/ AddStart
              \/ AskRemove \/ RmUnlist \/ RmPrev \/ RmDir

Next == Containerd \/ Update \/ PowerLoss \/ ChangeMind

Spec == Init /\ [][Next]_vars /\ WF_vars(Containerd)

---------------------------------------------------------------------------
(* A listed container can be started: a boot never finds one without its  *)
(* directory.                                                              *)
ListedIsInstalled == listed => dir

(* Nothing runs whose files are gone, or that a boot wouldn't start. *)
RunningIsListed == running => (listed /\ dir)

(* Once the client's mind and the power stay put, the device agrees; a    *)
(* removed container leaves nothing behind.                                *)
Settles ==
    <>[](IF want THEN listed /\ dir /\ running
                 ELSE ~listed /\ ~dir /\ ~prev /\ ~running)

=============================================================================
