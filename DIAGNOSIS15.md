# Pass 7.0 — the pre-requeue walk gate (Option B)

Device evidence: the gl66–gl69 trial series on the pass 6.9 head `c41cfa74`
(kernel 5.10.236-android12-9-00003, POCO F5 / marble). Two of the four trials
(gl68, gl69) reproduce the pass 6.8 **S9** crash class — a healthy-looking arm
that dies at the walk/fire window — and all four show the pass 6.9 gate firing
*too late* to protect the arm: its verdict line never reaches durable storage,
and the armed `CMP_REQUEUE_PI` is issued ~948 ms **before** the deposit the
verdict describes even lands. This pass moves the walk-safety verdict **before
`CMP_REQUEUE_PI`** and vetoes the arm on UNSAFE.

## 1. Finding — gl69 == gl68: the S9 class, with the gate too late

### 1.1 The requeue/deposit timing gap (all four trials)

The final armed session of each trial shows the same ordering
(`FUTEXOP enter tag=futex_cmp_requeue_pi` → `STAGE:deposit_begin`, trace-local
clock, µs):

| trial | requeue enter | deposit_begin | Δ (ms) | requeue result | WALKGATE lines | end of log |
|---|---|---|---|---|---|---|
| gl66 | t=1524223515 (:10258) | t=1525172464 (:10266) | **948.9** | ret=-1 errno=35 (EDEADLK) | **0** | clean: `W1…exhausted` (:10551) + `STAGE:exit` (:10553) |
| gl67 | t=109499193 (:17218) | t=110449840 (:17226) | **950.6** | ret=-1 errno=35 | **0** | abrupt mid-`SPRAY:reap_begin` (t=111403222), no `STAGE:exit` |
| gl68 | t=1788838419 (:17630) | t=1789786132 (:17638) | **947.7** | ret=-1 errno=35 | **0** | dies at `GUARD arm_id=1 … verdict trail` (:17911) → `CHAINSTATE` (:17912), mid-write |
| gl69 | t=7122739319 (:18068) | t=7123687089 (:18076) | **947.8** | ret=-1 errno=35 | **0** | dies right after `GUARD arm_id=1` (:18349) → `CHAINSTATE` (:18350), torn write |

Three facts follow, and together they are the pass:

1. **The dangerous syscall precedes the data it acts on by ~948 ms.** The
   requeue is issued and returns (EDEADLK — the expected outcome once the
   waiter is already queued) nearly a full second before `deposit_begin`. Any
   verdict computed at or after deposit time — including the pass 6.9
   consumer-side gate — cannot protect *this* requeue; it can only abort the
   fire. The arm decision itself is unguarded.
2. **Zero `WALKGATE` lines in all four logs.** The pass 6.9 verdict stamp is
   buffered (I/O-free critical region, flushed after `[CRITICAL-END]`). In
   gl68/gl69 the process died inside the CHAINSTATE/GUARD window before the
   flush, so the one line that would have recorded the verdict is lost with
   the process. A guard whose record dies with the guarded arm is not a gate.
3. **gl68 and gl69 are the S9 class again.** Both arms look healthy in the
   trace (`parked=1:PASS route_done=0:PASS requeue_errno=35:PASS
   deposit_age_us≈58.6ms:PASS walk_done=0:PASS owner_chain_done=0`) and both
   die at the walk/fire window — the same signature as the pass 6.8 S9 panic
   (DIAGNOSIS14 §1): the buffer-side words are the intact sentinel plant, but
   the walk followed a *hot* node layout (a recycled real node, e.g. prio 200
   leftmost-inserting and arming the `wake_up_process` →
   `sched_class->enqueue_task` image-indexed deref).

### 1.2 The mirror check (why the buffer view is still the only view)

DIAGNOSIS14 §5 restated the constraint: there is no kernel-read primitive
(DIAGNOSIS6 §2). The gate reads `heap.skb_buffer` — the local plant template —
and mirrors it through `rt_mutex_plant_buf_off`. gl68/gl69 are exactly the
mirror case the constraint predicts: buffer says sentinel, kernel-side walk
says hot. What a gate *can* do without a kernel-read primitive is (a) compute
the verdict **before** the dangerous syscall instead of ~948 ms after it, and
(b) **fail closed on every observable anomaly** in the current pre-deposit
bytes — a non-sentinel prio word, an out-of-window slot, a missing chunk, or
any unsafe replay layout — instead of trusting the arm and hoping the buffer
matches the kernel. That is Option B below.

## 2. Option B — the pre-requeue gate in `PiRace::run()`

**Option A** (reorder deposit → verify → requeue) would close the timing gap
by moving the deposit before the requeue. Rejected: the ~948 ms
requeue-then-deposit ordering is the race geometry the three device-verified
routes (Multicast 5.15, TCP, Select) were tuned around; reordering it changes
the PI handshake timing on the hot path and invalidates the device-gate
evidence chain for a verdict-protection goal that does not need it.

**Option B** (chosen): keep the existing sequence untouched and insert a
guard *between* the settle sleep and the armed requeue, inside
`PiRace::run()` (`src/core/race/threads.cpp`):

```
waiter parked; owner started
  → settle usleep (fast_repair ? 5 ms : race_setup_settle_us)
  → [NEW] predeposit walk-gate: read CURRENT buffer bytes at the armed/legacy
           lock+node identity → walkreplay::walk_gate replay ∧ sentinel
           contract → eager durable WALKGATE print
           UNSAFE → print ABORT(reason=walk-replay-unsafe:<field>) + trial
           stage + return Retryable(step 22, EBUSY): NO CMP_REQUEUE_PI
  → pass6.2 trial_futex_snap("pre_requeue") + armed-word stores
  → CMP_REQUEUE_PI (unchanged)
```

Placement details that matter:

- **Before the pass6.2 snapshot**, not after: a vetoed arm must not leave an
  orphan `pre_requeue` FUTEXSNAP line describing a requeue that was never
  issued. The gate still sits immediately before the dangerous syscall, which
  is the requirement.
- **Identity resolution**: `reset()` zeroes `armed_lock_slot`/`armed_lock_node`
  per route (`pi_race.cpp:42-43`) and the deposit stashes them *after* the
  requeue, so at gate time the armed fields always read zero; the gate falls
  back to the legacy fixed pair (`heap.current.fake_lock` /
  `heap.current.fake_w0`) — the same fallback the consumer gate uses
  (`threads.cpp:498-502`, `:523-526`). Nonzero armed fields are still honored
  if a future pass deposits earlier.
- **Verdict rule (conjunction)**: `walk_gate(gin).safe` **AND**
  `gin.node_prio == memory::kRtMutexSentinelPrio`. The healthy planted word is
  u64 `0x00000000FFFFFFFF`; *any* other prio word means the slot region is HOT
  — recycled to a real node — even when the enqueue comparison alone would
  sort it right of every trigger prio (a real nice-0 node at prio 120 beats no
  trigger, yet is not the empty slot the plant contract promises). Fail closed
  on the sentinel word; the replay stays the walk oracle for everything else.
  Fields, in priority order: `chunk` (`skb_buffer` null), `window` (slot±structure
  outside `kPayloadChunkSize`), `node->prio` (sentinel contract), else the
  replay's first unsafe deref (e.g. `sched_class->enqueue_task`).
- **GateIn modeling** mirrors the consumer gate exactly: `task_va=sbase+0x40000`,
  `stack_waiter_va=sbase+0x80000`, `in0_va=sbase+0x100`, image from
  `slide_init_task()`, stack-waiter `{pc=in0_va, right=0, left=in0_va+0x10,
  task=init_task, lock=gate_lock, prio=140}`, trigger `task_prio = 120 +
  PSELECT_CONSUMER_NICE`; lock/node words read from the page image at the
  planter offsets (+0x00/+0x08/+0x10/+0x18 lock header; +0x00/+0x08/+0x10/
  +0x30/+0x38/+0x40 node) through the same `rt_mutex_plant_buf_off` mapping
  the deposit plant-check and the consumer gate use.
- **Eager + durable print**: `WALKGATE arm_id=%d verdict=%s field=%s
  src=predeposit node_prio=%016llx lock_root=%016llx lock_owner=%016llx` via
  `pr_info` — the GUARD-line durability path (stdout + logcat + fsynced trace
  fd + O_SYNC trial log), so the verdict survives even if the process dies
  before the next buffered line. On UNSAFE also
  `pr_warning("TRIGGER-GUARD ABORT arm_id=%d reason=walk-replay-unsafe:%s
  src=predeposit requeue_skipped=1")` + `support::trial_stage(
  "predeposit_walkgate_veto")`. `arm_id` is the monotonic per-run counter;
  this line *precedes* the arm it guards (the consumer's post-deposit WALKGATE
  carries arm_id+1 until another veto intervenes).
- **Critical region untouched**: the gate is main-thread setup *outside* the
  consumer's `[CRITICAL-BEGIN]/[CRITICAL-END]` block, which stays I/O-free
  (`plant_canary_test` asserts this statically and passes).
- **Veto propagation**: `RouteStatus{code=ROUTE_RETRYABLE, step=22,
  error_number=EBUSY}` — deliberately **not** DirtyFailure:
  `run_main_route_threads` only fail-stops on DIRTY_FAILURE
  (`threads.cpp:831-833`), so Retryable flows into `request_stop` + join and
  the backend `retry_write_stage` re-arms with a fresh spray/slot/requeue.
  Step 22 is otherwise unused (19–21 are the PI worker lifecycle failures,
  58+ the credential stages).
- **Waiter thread unchanged** (settled): after a veto the waiter wakes at its
  bounded `FUTEX_WAIT_REQUEUE_PI` timeout (`race_route_wait_ms`), still executes
  its route (the deposit runs under its own fail-closed checks), and the
  consumer fire is suppressed because `request_stop` sets `consumer_stop=1`
  before join; join order waiter→owner→consumer cleans up as usual. Cost: one
  park timeout per vetoed attempt — bounded, and paid only on arms that would
  otherwise have panicked.

## 3. Tests

`src/core/tests/walk_replay_test.cpp` (single TU, no Makefile change) gains a
pass7.0 section pinning the two predeposit verdicts over an S9Store page image,
reading the node prio word back **by offset** — the same extraction the device
`rd` lambda performs over `skb_buffer` — through a counting seam lambda over
`walk_gate`:

- **(a) HOT predeposit slot** (prio 200 where the plant expects the sentinel):
  UNSAFE, field pinned to `sched_class->enqueue_task` (leftmost insert → [703]
  wake → image-indexed deref), plus the non-sentinel-word assertion. The arm is
  vetoed before the requeue.
- **(b) EMPTY predeposit slot** (all-sentinel plant): SAFE, word pinned to
  `0xFFFFFFFF` (right insert → leftmost stays 0 → no wake). The arm proceeds.
- **(c) seam invocation counter**: `assert(gate_calls == 2)` — a refactor that
  stops calling the gate (or flips a verdict) fails here.

Host output (tail):

```
predeposit gate (hot node prio=200): UNSAFE (veto, ok)
predeposit gate (all-sentinel/empty): SAFE (arm, ok)
gate seam calls = 2

ALL WALK-REPLAY CHECKS PASSED
```

## 4. Verification

- Host suite: **32/32 built targets pass**. (2 targets do not build in this
  sandbox, pre-existing and unrelated: `tcp_zerocopy_route_test` — ARM `yield`
  asm under x86 gas; `cpp_link_probe_test` — missing gcc `cc1`.) Targeted:
  `walk_replay_test`, `plant_canary_test` (critical region still I/O-free),
  `pi_race_test`, `select_stack_route_test`, `trigger_guard_test`,
  `route_lifecycle_test`, `backend_contract_test` all OK.
- NDK build (`make -C src ghostlock`, r30.1): exit 0, **zero warnings** under
  `-Wall -Wextra -Wconversion -Wsign-conversion`.
- `lint-tidy` (NDK_ROOT set, host include env unset): **3 findings = baseline**
  (`kernelsnitch/utils.h:152`, `backend.cpp:598`, `backend.cpp:661` — all
  untouched files), **no new findings**; nothing reported against
  `threads.cpp` or the test.
- `cmp_disasm` vs a fresh rebuild of `c41cfa74` (baseline md5 `6d2b35fe…`,
  candidate md5 per build):
  - `owner_thread` 198, `waiter_thread` 1199, `do_kernel5_fake_lock_route`
    174, `do_one_write` 137: **LAYOUT-SHIFT, identical instruction counts** =
    LTO code motion, shape-equal (same verdict class as DIAGNOSIS14 §4).
  - `consumer_thread` 2193→1607: LTO **outlined** `walkreplay::replay` into a
    standalone 494-instruction function. Verified equivalence: the 37 walkreplay
    primitive calls inlined into the base consumer (24 `Mem::load`, 11
    `Mem::store`, 1 `rt_mutex_top_waiter`, 1 `wake_up_process`) appear in the
    candidate's `replay()` **in identical order** (`primitive seq equal:
    True`); the remaining call-sequence deltas are exception-table/libunwind
    metadata renumbering and relocated log blocks. Source untouched; guard
    logic (deposit_age/walk_done/owner_chain_done, GUARD print, abort path)
    preserved.
  - `run_main_route_threads` 718→1068 (+350): the **pass7.0 gate itself**,
    inlined by LTO. Machine-order check confirms the invariant: settle `usleep`
    ×2 → gate block (`__cxa_guard_acquire`/`image_vbase_override` =
    `slide_init_task` static init, `memset` = `GateIn gin{}`, `snprintf`×3 =
    WALKGATE line formatting, `bl walkreplay::replay` = the gate replay per
    `walk_replay.hpp:514`, `gl_log`×2 = pr_info WALKGATE + pr_warning ABORT)
    → `futex_op` (CMP_REQUEUE_PI). `fail_stop_dirty_race` call count preserved
    (4 = 4). The gate strictly precedes the requeue syscall — Option B's whole
    point, verified at the instruction level.
  - `multicast_owner_worker` / `multicast_waiter_worker` MISSING in **both**
    binaries = the known LTO parity (DIAGNOSIS12).
- Resource-lifetime closure (AGENTS.md core review): the gate introduces no new
  owned object — it borrows `skb_buffer` (owned by `ExploitSession`, alive for
  the whole route), reads via the existing `rd` lambda, and returns a value-type
  `RouteStatus`. No pointer outlives the borrow; the veto path joins
  waiter→owner→consumer exactly as the existing Retryable paths do; PI memory
  and waiter回收 positions are untouched (the diff is purely additive:
  +152 lines in `threads.cpp` inside `run()`, +55 in the test, zero deletions).
- **Device gate: pending** — no device in this environment. Per project
  convention the pass ships unmarked-supported; the cold-machine gate
  (fixed CPU pair, single route, KernelSU-unloaded clean start) must confirm
  the `WALKGATE … src=predeposit` line appears for every armed attempt and that
  a vetoed arm produces `requeue_skipped=1` with no subsequent requeue FUTEXOP.

## 5. Residual risk

- **Buffer-only view.** The gate reads the plant template, not the kernel-side
  landing (no kernel-read primitive, DIAGNOSIS14 §5). The exact gl68/gl69
  mirror — buffer sentinel vs kernel hot — remains invisible *if* the kernel
  page diverges while the buffer stays intact. What changes: the verdict is now
  computed at arm time over the *current* bytes and fails closed on every
  observable anomaly (non-sentinel prio, window violation, missing chunk,
  unsafe replay), and the verdict record is durable before the syscall. The
  timing gap that made the pass 6.9 gate structurally unable to protect the
  requeue is closed.
- **Post-veto deposit execution.** After a veto the waiter still runs its route
  and deposits under its own fail-closed checks before the park timeout retires
  it; the consumer fire is suppressed via `consumer_stop=1`. A vetoed attempt
  therefore still touches the page once — bounded, logged, and cleaned up by
  the standard join order.
- **Slot prediction.** The gate judges the legacy/armed identity pair; the
  deposit-time slot pick (`select_stack` slot selection + plant check) remains
  the authority for the slot actually used. A slot that differs from the gated
  pair is still caught by the existing deposit plant-check and the consumer
  gate.
- **One park timeout per veto.** The retry budget (`retry_write_stage` backoff)
  absorbs it; a persistently HOT spray region now degrades to Retryable retries
  instead of panics — the intended failure mode, but it converts some crashes
  into slower attempts, so trace volume will shift toward
  `predeposit_walkgate_veto` lines.