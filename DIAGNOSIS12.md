# Pass 6.7 — walk-safe ARM for the REAL sched_setattr prio-chain walk

## 1. The pass6.6 evidence (device, `/tmp/br66/`)

Two armed `sched_setattr` walks, two kernel panics, W1 never landed.

**Panic A** (`stab_kmsg_-1_ke_207f377dc851365c77.txt:1835`, 878 s,
`libghostlock.so` PID 27604 — the consumer's own trigger):

```
Unable to handle kernel read from unreadable memory at virtual address
  00000059c15ea198
  ESR = 0x9600000f  EC = 0x25: DABT (current EL), WnR = 0
  user pgtable: 4k pages, 39-bit VAs, pgdp=000000080c3d2000
  [00000059c15ea198] pgd=... pte=0020000891ae1fc3   <- a PRESENT pte in our mm
pc : rt_mutex_adjust_prio_chain+0x3f0/0x1948
     rt_mutex_adjust_pi+0x174 -> __sched_setscheduler+0xee8
     -> __do_sys_sched_setattr+0x25c
x27: ffffff883f1d2000  x24: ffffff883f1d2000        <- our armed lock (slot 0)
x8 : 00000059c15ea160                               <- the stale rb_leftmost
x19: ffffff87dd8cca00  x20: ffffff87dd8cdc98  x21..x23: 0
Code: 3600013a f9400b68 f9000bec b4000588 (f9401d09)
```

**Panic B** (`...fc6c129fc38baf2cbd.txt:10219`, 1392 s, `rcub/0`):
`rt_mutex_adjust_prio_chain+0x188` via `task_blocks_on_rt_mutex ->
rt_mutex_slowlock`, x27 = `a34296ff8dc37600` (garbage) — a third-party chain
walk through our leftover state.

Trial65 (pass6.5) showed the same value class twice (x8 = `0x5ce0802310`,
"an fd_set user pointer") plus minidump #12's `BUG_ON(w->lock != lock)`.

## 2. The decode — the field the walk consumed (the brief's `#0xd0` is wrong)

`f9400b68` = `LDR X8,[X27,#0x10]`; `b4000588` = `CBZ X8,+0xB0` (the
`if (leftmost)` guard); `f9401d09` = **`LDR X9,[X8,#0x38]`** (imm12=7 -> 0x38,
not 0xd0). Arithmetic proof: `x8 + 0x38 = 0x59c15ea160 + 0x38 =
0x59c15ea198` = the fault VA to the byte.

That pair is `rt_mutex_top_waiter` (rtmutex_common.h:53-62), called at
**rtmutex.c:660** (`prerequeue_top_waiter = rt_mutex_top_waiter(lock);`) —
one step *before* the W1 delivery at [7] (`rt_mutex_dequeue`, rtmutex.c:663).
So the walk consumed `lock->waiters.rb_leftmost` (rt_mutex+0x10) as a waiter
pointer and read its `->lock` (rt_mutex_waiter+0x38) one step before the write
that the same walk exists to deliver.

```mermaid
flowchart LR
  A["task->pi_blocked_on<br/>rtmutex.c:507"] --> B["waiter->lock (+0x38)<br/>rtmutex.c:580"]
  B --> C["lock (our slot)<br/>+0x00 trylock / +0x18 owner"]
  C --> D["[660] rb_leftmost (+0x10)<br/>= THE stale word"]
  D --> E["w->lock (+0x38)<br/>BUG_ON deref = PANIC A"]
  C --> F["[663] dequeue<br/>the W1 write"]
  F --> G["*(TARGET) = VALUE"]
```

## 3. Hypothesis ranking

**H1 (live page ≠ template) WINS.** The value `0x00000059c15ea160` is a
*user-space pointer of our own mm* — decisive, three ways:
1. the oops walked OUR user page tables and found a present PTE
   (`pte=0020000891ae1fc3`); `+PAN` turned the kernel read into
   "unreadable memory" — the value is a mapped address of the faulting task;
2. the complete write set of everything in scope cannot produce it: the plant
   writes kernel VAs and `0xCA66…` canaries; the deposit writes kernel VAs /
   small ints; every walk write (`rb_link_node`, `rb_insert_color_cached`,
   `rb_erase_cached` case 2, `__rb_change_child`, `RB_CLEAR_NODE`, the prio
   store) writes a node/stack/VALUE/TARGET kernel VA or 0;
3. trial65's `0x5ce0802310` is the same class ("an fd_set user pointer") —
   two boots, two user pointers, no kernel value in the family.
The corrupted word is therefore *foreign content*: the live page at the armed
lock was not our payload image at walk time (the per-4K-page landing miss or
recycling class DIAGNOSIS6 §2.3 predicted — "the walk then follows garbage at
slot+0x10 (rb_leftmost)"). The verifier cannot see it: `check_rt_mutex_plant`
compares `heap.skb_buffer` (the local template) against the expected image —
it proves the IMAGE, never the PAGE. No kernel-read primitive exists (a hard
constraint), so **no layout or arm policy can make a foreign page safe**.

**H2 (layout) LOSES as the writer of the corrupted value** — the write-set
proof above rules it out — **but exposes a real, fixable hazard** the pass6.5/
6.6 sims never modeled: the walk mutates `waiter->prio = task->prio`
(rtmutex.c:681) *before* re-enqueueing (684). With the sentinel node's prio at
140 (the pass6.6 encoding), the trigger's prio (121..139 — the nice rotation)
sorts LEFT, `rb_insert_color_cached` (rbtree.h:135-140) installs the
**kernel-stack node** as `rb_leftmost`, and every later `rt_mutex_top_waiter`
consumes a dangling stack pointer once the pselect frame dies — the
minidump-#12 `BUG_ON` class. The old sims enqueued with the deposit prio (140)
and saw "right insert, leftmost untouched" — the real walk re-sorts first.

**H3 (task side) LOSES as the writer** (task state cannot write page content)
and is the *entry* mechanism by design (`pi_blocked_on` is the dangling
EDEADLK leave-behind the trigger needs). Its re-entry shield is the [3] gate
`next_lock != waiter->lock` (rtmutex.c:537).

**The pass6.6 aborts decoded.** `PLANT_RECYCLED field=lock_header off=3721`
×13: 3721 = chunk offset 0xE89 = the legacy window (0xE80) + 9 = **byte 1 of
the `rb_root.rb_node` word**. The route-side legacy check
(`plant_spec_for(fake_lock, 0)` → `header_node = 0`) expected 0 where the
planter wrote `fake_w0` (util.cpp `legacy_header{fake_w0, 0}`); `fake_w0 =
base + 0x300` matches zero at byte 0 and differs at byte 1 → first mismatch at
0xE89 = 3721, deterministic 13/13. **A verifier-vs-planter spec disagreement
(H2-class), not staleness.** Fixed: the legacy spec now expects `fake_w0`
(matching both the planter and the consumer-side check).

## 4. The fix

### 4.1 The plant layout (the walk-stable tree)

| field | pass6.6 | pass6.7 | why |
|---|---|---|---|
| header +0x08 `rb_root` | the sentinel | the sentinel | the sort anchor every requeue descends |
| header +0x10 `rb_leftmost` | the sentinel | **0 (empty cache)** | `rt_mutex_top_waiter` returns NULL with ZERO derefs — the `if (leftmost)` CBZ the oops skipped (Code `b4000588`). The crash-site follow (`rb_leftmost` → `w->lock`) never executes on a healthy page |
| header +0x18 `owner` | 0 | 0 | the verified [9] exit (rtmutex.c:697) |
| node +0x40 `prio` | 140 | **`kRtMutexSentinelPrio` = -1** | below every task->prio incl. dl -1: `rt_mutex_waiter_less` (rtmutex.c:234-247) then always sorts the requeue RIGHT, so `rb_leftmost` never moves onto the kernel-stack node |

The W1 primitive is untouched: the dequeue's case-2 splice still writes
`*(TARGET) = VALUE` then `*(VALUE+8) = TARGET` (rbtree_augmented.h:214-224),
`rebalance = NULL`, and the walk still exits at [9] (owner = 0). The prio word
of the *deposit* stays 140 (the `> 120` erase gate); only the sentinel node's
prio changed.

### 4.2 The walk-sim (`src/core/tests/walk_sim_test.cpp`)

A faithful port of `rt_mutex_adjust_prio_chain` [1]-[13] at the exact offsets
(including the prio mutation, the rb_leftmost maintenance, the [9] wake, the
[10]-[13] owner/pi_waiters hop and the pi-tree ops the pass6.5 sim skipped),
with a fault-recording memory model. Vectors: (a) the Panic A reproduction,
(b) the layout invariant (red→green), (c) the end-to-end burst, (d) the
dead-frame shield, (e) every documented early exit (rtmutex.c:511/537/569/599),
(f) the owner/pi_waiters hop proven unreachable with owner=0, (g) the arm
contract.

**RED** (the pass6.6 encoding restored: `rb_leftmost = waiter_node`,
sentinel prio 140):

```
walk_sim_test: core/tests/walk_sim_test.cpp:522: Assertion
  `m.peek(lock + 0x10) == leftmost_before' failed.
```
— the walk's requeue moved `rb_leftmost` onto the kernel-stack node (the
dangle), exactly as the mutation analysis predicts.

**GREEN** (the fix): `walk_sim_test exit=0` — the invariant holds, W1 lands
exactly once over a 3-walk burst, the dead-frame re-walk exits at [3]
(rtmutex.c:537) with zero page-sourced follows, and the [9] wake never fires.

Vector (a) is the disclosure vector: with `rb_leftmost = 0x00000059c15ea160`
(the oops word) the sim faults at **0x59c15ea198** (x8+0x38 — the exact oops
VA) and W1 does not land. The arm is marked **UNSAFE** for that page state and
ships only with this written disclosure (§6).

### 4.3 The arm-side mitigation (H1 exposure control)

| policy | where | effect |
|---|---|---|
| one armed walk per slot | threads.cpp | a successful `sched_setattr` IS the prio change — the walk ran and consumed the W1 shape; further calls are pure exposure (the tightest possible arm window) |
| the requeue-state precondition | trigger_guard.hpp | `owner_chain_done == 1` (the chain settled) alongside `requeue_errno == 35` |
| the freshness ceiling | trigger_guard.hpp | `deposit_age_us <= kMaxDepositToArmUs` (250 ms) — the healthy path is ms-scale (the route's own deposit→settle(50 ms)→requeue→guard handshake) |
| the atomic zero-syscall arm | kept (pass6.6) | the re-read→arm gap stays ~29 µs |

### 4.4 The divergence diagnostic (the H1/H2 discriminator)

`memory::rt_mutex_plant_diffs` enumerates EVERY divergent 8-byte word (field +
chunk offset + want/got) across the lock header, node and canary surfaces;
the `PLANT_RECYCLED` abort now logs the full list (`PLANT_DIVERGE field=…
off=… want=… got=…`). One trace now separates the classes: a planter/verifier
disagreement is ONE systematic word (the 3721 class); foreign page content is
scattered words whose values no plant can produce. The collection runs inside
the critical section as pure memory and is flushed after it (the zero-syscall
contract unchanged).

## 5. Gate record

| gate | result |
|---|---|
| host suite | **31/31 pass** (the 30-test pass6.6 baseline + `walk_sim_test`). Two targets do not build in this sandbox toolchain (pre-existing, same in the pass6.6 logs): `tcp_zerocopy_route_test` (the production `yield` asm under x86 gas) and `cpp_link_probe_test` (the gcc `cc1` is not installed) |
| lint-tidy | **3 findings = the baseline**: `kernelsnitch/utils.h:152` ArrayBound, `backend.cpp:598` FixedAddressDereference, `backend.cpp:661` NullPassedToNonnull. No new findings |
| NDK build | exit 0, zero warnings in touched TUs (2 pre-existing sign-conversion warnings in untouched `tcp_zerocopy_route.cpp`) |
| cmp_disasm vs 68c77ac6 | `owner_thread`, `waiter_thread`, `run_main_route_threads`, `do_kernel5_fake_lock_route`, `do_one_write`: **LAYOUT-SHIFT / shape-equal** (identical instruction counts 154/1199/695/174/137; only annotated address operands differ = LTO code motion). `consumer_thread` 647→1114: the guard inputs (`deposit_age_us`, `walk_done`), the inlined `rt_mutex_plant_diffs` scan on the abort path, the PLANT_DIVERGE flush and the single-walk policy; the trigger path keeps every pass6.6 step in order and removes exactly one behavior (the `max_calls` burst loop — the documented policy). `multicast_*_worker` MISSING in both = the known LTO parity |
| CI | workflow 456870031 dispatched on the pushed head (run id recorded with the delivery) |

## 6. Residual risk (written disclosure)

**The walk-sim marks an arm over a foreign page UNSAFE, and that arm ships.**
The walk must read `rb_leftmost` (rtmutex.c:660) before the write
(rtmutex.c:663); the value lives on a page whose liveness no code can prove —
no kernel-read primitive exists (hard constraint) — and the only alternative
is to never arm at all. This pass therefore reduces the exposure to the
minimum (one armed walk per slot, the requeue-state precondition, the 250 ms
freshness ceiling, the atomic re-read→arm) and makes the next occurrence
classifiable from one trace (§4.4), but it does not and cannot close it. Every
pointer the walk dereferences *given an intact page* is now either 0 (the
empty `rb_leftmost`), our verified plant (the sentinel/VALUE node), the live
kernel-stack deposit, or a real task_struct (`init_task`); the W1 write lands
before any post-write access and the walk exits cleanly at [9]. The single
remaining failure class is exactly the observed one — **the page is not ours at
walk time** — and it is accepted here in writing with the mitigation above.
