# Pass 6.8 — correct the arm gate + instrument every case (one big bang)

Device evidence: trial-67 trace `/home/node/.openclaw/workspace-main/artifacts/gl67-trace.log`
(append-only across boots/builds). Pass 6.7 head `34104065`. Kernel
5.10.236-android12-9-00003-gfb24cf99ad97 (POCO F5 / marble, SM7475, arm64 4K,
39-bit VA). The trace is segmented: **S8 = the pass 6.7 build** (aborted cleanly,
no reboot), **S7 = the reboot = the pass 6.6 build** still running before install
(the disclosed foreign-page class — NOT this build).

Owner instruction: "Spec something that covers ALL cases, then I decide the final
solution. Print every log line needed to decide. One big bang, then trim." So this
pass does **(1)** the high-confidence gate fix and **(2)** the instrumentation that
makes ONE device trace — win, recycled, or new-failure — complete enough to settle
the final arm policy with zero further round-trips.

## 1. The evidence table — `owner_chain_done` is refuted

`owner_chain_done` is set by the OWNER thread after it acquires `chain_futex` — a
different thread/timing than the consumer's arm. Every healthy arm in history
fired with `owner_chain_done=0`; `owner_chain_done=1` has **never** occurred at
arm time.

| segment | build | W1 outcome | `owner_chain_done` at arm | verdict |
|---|---|---|---|---|
| S1 | pass 6.5 | **W1 VERIFIED** (`SELinux permissive` + `Write 1 complete`, trace:258-259) | **0** (every `trigger_diag`/`requeue_diag` in the segment) | healthy |
| S3 | pass 6.6 | armed | **0** | healthy |
| S4 | pass 6.6 | armed | **0** | healthy |
| S8 | pass 6.7 | **ABORT** `reason=owner-chain-not-done` (trace:17499) | **0** (CHAINSTATE `owner_chain_done=0 deposit_age_us=59419 walk_done=0`) | wrongly aborted |

Whole-trace tallies (17 514 lines): `owner_chain_done=1` → **0** occurrences;
`owner_chain_done=0` → **128** occurrences. S8's CHAINSTATE shows every OTHER
precondition passing (`parked=1 requeue_errno=35 requeue_ret=-1
deposit_age_us=59419 walk_done=0`) — the sole blocker was the
`owner_chain_done==1` gate. **Gate refuted.**

**Mechanism (source-line proof it is not a chain-settled signal):**

- `threads.cpp` `waiter_thread`: `chain_futex` is taken by the waiter
  (`FUTEX_LOCK_PI`), and released only AFTER `route_done.store(1)` — i.e.
  `route_done.store(1)` THEN `FUTEX_UNLOCK_PI`.
- `threads.cpp` `owner_thread`: `owner_chain_done.store(1)` runs only after the
  owner's `FUTEX_LOCK_PI(&chain_futex)` returns, which cannot happen until the
  waiter releases it (post-`route_done`).
- `trigger_guard.hpp` `trigger_guard_check` requires `route_done == 0` (the
  parked state) to arm.

Therefore `owner_chain_done==1` is **mutually exclusive** with `route_done==0`:
the gate aborted EVERY healthy arm. This is the same failure mode as the pass6.3
word-identity check (DIAGNOSIS9 §guard, trigger_guard.hpp header): a field that
legitimately mutates DURING PI chain processing is not a settled-signal. The
chain is mid-processing at arm time BY DESIGN (that IS the write mechanism), so
there is **no** chain-settled signal that is 1 on healthy arms. No substitute
gate is introduced (the brief's default): drop it and rely on the proven contract.

## 2. The corrected arm contract (with source-line citations)

`trigger_guard.hpp` `trigger_guard_check` now enforces exactly the contract the
healthy arms (S1 W1-verified, S3, S4) actually satisfied:

| precondition | field | source | healthy value |
|---|---|---|---|
| waiter parked | `waiter_waiting != 0` AND `route_done == 0` | `waiter_thread` sets `waiter_waiting` before `FUTEX_WAIT_REQUEUE_PI` | 1 / 0 |
| requeue armed | `requeue_errno == 35` (EDEADLK) | `PiRace::run` `CMP_REQUEUE_PI` return; `kRequeueArmedErrno` | 35 |
| single walk per slot | `walk_done == 0` | one armed `sched_setattr` consumes the W1 shape | 0 |
| deposit fresh | `0 <= deposit_age_us <= kMaxDepositToArmUs` (250 ms) | `t_guard - armed_deposit_us` | ≈59 ms |

The `owner_chain_done==1` gate (former `trigger_guard.hpp:70-73`) is **removed**;
`owner_chain_done` remains a reported field (`REFUTED(ignored)`), not a gate. The
walk-safe layout, atomic zero-syscall arm, 250 ms freshness ceiling,
one-walk-per-slot, canary + `rt_mutex_plant_diffs`/`PLANT_DIVERGE`, `ARM_TIMING`,
and `trigger_diag` are all preserved from pass 6.7.

## 3. The instrumentation manifest (what each new line proves / decides)

All new lines are flushed as pure-memory-stamped lines (buffered, then flushed —
the zero-syscall critical-section contract is unchanged; `plant_canary_test`
enforces it). Every line carries `attempt=` (the route seq) + `arm_id=`
(monotonic per run, not reset per route).

1. **Owner timeline** (`owner_thread`): `owner start t=…`, `owner chain_acquired
   t=…`, `owner chain_done store t=… requeue_to_done_us=… route_done_at_store=…`.
   *Proves* whether `owner_chain_done` was 0 at arm because it was slow or because
   it never comes in-window: `route_done_at_store=1` + a large
   `requeue_to_done_us` puts the store AFTER every healthy arm window. **Decides:**
   the gate stays dead (confirmed live) — no future pass re-adds it.
2. **Guard decision table** (`GUARD arm_id=… attempt=… parked=…:PASS/FAIL
   route_done=…:PASS/FAIL requeue_errno=…:PASS/FAIL deposit_age_us=…:PASS/FAIL
   walk_done=…:PASS/FAIL owner_chain_done=…:REFUTED(ignored) verdict=…`): ONE line
   = the whole decision, healthy or not. **Decides:** which precondition blocked a
   given arm (if any) without re-reading the code; the final policy trims or
   tightens any single field from one trace.
3. **Page-liveness snapshot** (`PAGELIVE arm_id=… attempt=… rb_leftmost=… empty=…
   canary=… check=… diffs=…`) at the re-read, plus the full `PLANT_DIVERGE` list
   when any word diverged. `rb_leftmost==0` + `canary=ok` is the healthy pass6.7
   signature. **Decides:** whether a failure is the foreign-page/dangle class
   (`rb_leftmost` non-zero on a canary-OK page) BEFORE the walk — the on-device
   substitute for the kernel-read we do not have (see §5). One trace separates H1
   (foreign page: scattered non-canary words) from H2 (planter/verifier
   disagreement: one systematic word, e.g. the old `off=3721` class).
4. **Post-arm outcome** (`SYSPOST tag=sched_setattr arm_id=… attempt=… ret=…
   errno=…`) then the W1 verify tied to the same `arm_id`
   (`W1VERIFY attempt=… arm_id=… verify_call=… outcome=achieved|not_achieved
   check=selinux_enforce observed=X expected=0`) and, on flip,
   `W1 ACHIEVED arm_id=… selinux_enforce observed=…`. **Decides:** the clean win
   signature (the success signal never cleanly tied to an attempt before) —
   fire → survived syscall → enforce=0 on ONE `arm_id`.
5. **Attempt correlation**: `arm_id` on every arm-decision / fire / outcome line
   makes a multi-attempt / multi-route trace unambiguous. **Decides:** which arm
   produced which outcome without guesswork.

## 4. Gate record

| gate | result |
|---|---|
| host suite | **31/31 pass** (clean rebuild). 2 targets do not build in this sandbox (pre-existing, documented, not failures): `tcp_zerocopy_route_test` (production `yield` asm under x86 gas), `cpp_link_probe_test` (missing gcc `cc1`) |
| lint-tidy | **3 findings = baseline** (`kernelsnitch/utils.h:152`, `backend.cpp:598`, `backend.cpp:661`) — no new findings |
| NDK build | **exit 0**, 0 errors, 0 touched-TU warnings (the 2 pre-existing `-Wsign-conversion` warnings are in untouched `tcp_zerocopy_route.cpp`) |
| walk-sim | vector (g) models the corrected guard (owner_chain_done both values pass; requeue/freshness/walk still fail closed); **vector (h) = the false-positive regression** (S1/S3/S4 snapshot → guard PASS + W1 one-shot + clean [9] exit) |
| attack path (`cmp_disasm` vs `34104065`) | see review below |

**cmp_disasm review (attack-critical change).** `owner_thread` 154→198,
`consumer_thread` 1113→1315, `run_main_route_threads` 695→718 = **instrumentation
growth** (the timeline/decision/page-live/arm_id logging + the `requeue_issued_us`
stamp). `waiter_thread`/`do_kernel5_fake_lock_route`/`do_one_write` =
**LAYOUT-SHIFT, identical instruction counts** (1199/174/137) = LTO code motion
(shape-equal). `multicast_*_worker` MISSING both = known LTO parity. The gate's
strict-IDMAL is unattainable for an instrumentation pass (counts must grow); the
required **reviewed-diff** invariant holds: the attack sequence is byte-for-byte
unchanged in order — guard check → CHAINSTATE → [CRITICAL-BEGIN] → re-read
(`check_rt_mutex_plant`) → buffered stamp → **`sched_setattr_raw` (the trigger)** →
`t_after` → [CRITICAL-END] → flush. The new `PAGELIVE` buffer is pure memory
(`snprintf` into a stack buffer + `rt_mutex_plant_rb_leftmost`, no syscall) inside
the critical section; every `pr_info` flush is after [CRITICAL-END]. The W1 plant
layout and the dequeue-splice primitive are untouched. `plant_canary_test`
statically asserts the critical section stays zero-syscall.

**Red→green evidence (the regression that would have caught pass 6.7).** With the
refuted `owner_chain_done==1` gate temporarily re-added, `walk_sim_test` fails at
`core/tests/walk_sim_test.cpp:632: Assertion 'trigger_guard_check(s).ok' failed`
(the `owner_chain_done=0` healthy-snapshot case) — vector (h)/(g) catches the bug.
Restored fix: `walk_sim_test` exit=0. (The re-added gate was removed and the file
md5-verified identical to the pre-red-repro state.)

## 5. Residual risk (restated)

**The foreign-page-at-walk-time class is still accepted.** The walk must read
`rb_leftmost` (rtmutex.c:660) before the W1 write (663), and the value lives on a
page whose liveness no code can prove — there is **no kernel-read primitive**
(hard constraint). The Part-2.3 `PAGELIVE` line is the first on-device early
warning for it, but it reads the local plant template (`heap.skb_buffer` — the
only readable buffer; the kernel-side landing is per-4K-page and unverified, see
DIAGNOSIS6 §2), so it detects template/plant divergence and establishes the
healthy signature in the trace; it cannot read the live kernel page. If the
kernel page diverges from an intact-looking template, that remains invisible until
the walk. The mitigation is unchanged and now measured: the atomic zero-syscall
arm, one walk per slot, the 250 ms freshness ceiling, and the corrected (non-
false-positive) guard. What this pass adds is observability: a win, a recycle, or a
new failure now all leave a complete, correlated trace (§3) that settles the final
arm policy without another round-trip.
