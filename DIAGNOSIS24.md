# Pass 12 — PR#960 android12-5.10.236 fix port (DIAGNOSIS24)

Branch `codex/pass12-pr960-port`, base `b27594e6` (pass 11 head).
Kernel source of record: `/tmp/glk-src/aosp510/include/linux/sched.h` +
`/tmp/glk-src/aosp510/kernel/locking/rtmutex.c` +
`/tmp/glk-src/v510236_rtmutex_common.h` (android12-5.10.236, the device
kernel). Reference patch: upstream PR #960 (`/tmp/gl-path2/pr960.diff`,
native section lines 1573-2516). Spec: `/tmp/gl-path2/specs/pass12-spec.md`.
Evidence: trial 77 field log
`/home/node/.openclaw/workspace-main/artifacts/gl-trace77.log`
(lines 37809-46696).

Outcome in two sentences. **All five PR#960 logical fixes are ported** into
the pass-11 tree as logic (not blind `git apply`; the tree diverged through
passes 1-11 plus filipnavara ad5521a7), with every pass-11 structure kept
intact (WALKGATE stamps, DIAGNOSIS20/21/23 gates, `task_side_gate`,
fail-closed unknown-veto). **The expected post-port behavior**: with the
owner-chain queue handshake + CLOCK_REALTIME chain deadline in place, the PI
cycle owner→chain→waiter exists at requeue time, the -EDEADLK cleanup path
leaves the stale `pi_blocked_on` at the planted DEAD stack waiter, and the
walk resolves the planted dead-waiter identity instead of the phone's live
init task - so the gate proceeds instead of vetoing every arm.

## 1. Trial-77 decode (why the gate vetoed everything pre-port)

| Fact | Value | Note |
| --- | --- | --- |
| Arms attempted | 14 | all within one boot session |
| Verdicts | 14/14 `VETO why=unknown-ffffff802a79c86c` | pass-11 fail-closed veto fired correctly |
| WAKETASK | `task=ffffff802a79be80` constant | `slide_init_task` - the LIVE init record |
| CMP_REQUEUE_PI fires | 0 | the gate blocked issuance every time |
| Exit | clean | no panic; KERNEL-PANIC-01 not involved |

The gate did its job: it detected that the planted image's wake target
resolves to the live init task (a word the walk must not touch) and refused
to fire. The ROOT CAUSE is upstream of the gate, in the race ordering:

* Pre-port `owner_thread` took `chain_futex` with a bare `FUTEX_LOCK_PI`
  (no deadline) and `run()` waited only a fixed settle-usleep before the
  requeue. Nothing guaranteed the owner had actually entered the kernel's
  FUTEX_LOCK_PI sleep when the requeue ran - the owner can be descheduled
  between `owner_started.store(1)` and syscall entry.
* Without the owner queued on the chain at requeue time, the intended PI
  cycle owner→chain→waiter does not form; `task_blocks_on_rt_mutex()` does
  not return -EDEADLK and the requeue proceeds down the normal path, where
  cleanup performs `remove_waiter()` against the proxied task. The result:
  no stale `pi_blocked_on` pointing at the planted dead stack waiter; the
  walked state anchors on the live init record instead (`WAKETASK =
  slide_init_task`, constant across all 14 arms).

Post-port causal chain (code-verified per spec item 5):

1. `owner_thread` stores `race.owner_tid = syscall(SYS_gettid)` then blocks
   on `chain_futex` with an ABSOLUTE `CLOCK_REALTIME` deadline derived by
   `chain_timeout_us()` (threads.cpp ~L290-L317). PR#960's core finding: on
   the target 5.10 kernel a monotonic-derived deadline is interpreted as
   already past and silently prevents the PI cycle.
2. `PiRace::run()` calls `wait_for_owner_chain_queue(*this)` (threads.cpp
   ~L1191): polls `/proc/self/task/<tid>/syscall` for `FUTEX_LOCK_PI`
   (`FUTEX_CMD_MASK` match), falling back to `wchan` (rt_mutex/futex) and
   `stat` state S/D, bounded by `kOwnerQueueDeadlineMs` = 200 ms. Failure →
   `ROUTE_DIRTY_FAILURE step=22 ETIMEDOUT` (fail-stop, never a blind fire).
3. Only after confirmed queueing + `route_settle_us()` + an owner-still-present
   recheck does the existing pass-7 gate block run and the unchanged
   `FUTEX_CMP_REQUEUE_PI` issue.
4. The owner releases `target_futex` IMMEDIATELY after its chain attempt
   (threads.cpp ~L319-L326): when the waiter's timeout cleanup runs,
   `rt_mutex_cleanup_proxy_lock()` takes the lock itself and SKIPS
   `remove_waiter()`, leaving the stale `pi_blocked_on` in place - the
   trigger walk's primitive. The exit-time unlock (and its `GL_KEEP_LOCK`
   debug gate) is removed with it; the backend unwind override is untouched.

## 2. Port map (fix → files → adaptation notes)

### Fix 1 — trigger handshake + CLOCK_REALTIME chain timeout (CORE)

| Site | Change |
| --- | --- |
| `race/pi_race.h` | `std::atomic<int32_t> owner_tid` member after `route_done` |
| `race/pi_race.cpp` | `reset()` stores `owner_tid = 0` |
| `race/threads.cpp` anon-ns helpers | `route_settle_us()`, `route_waiter_timeout_us()`, `chain_timeout_us()` (floor 10 ms, `waiter/2` clamp, 0 = impossible ordering), `read_proc_line()`, `owner_queued_on_chain()`, `wait_for_owner_chain_queue()` |
| `waiter_thread` | timeout from `route_waiter_timeout_us()` (single source); park call `errno = 0; (void) futex_op(...)` |
| `owner_thread` | `owner_tid` store; CLOCK_REALTIME absolute chain deadline; immediate target release; exit-time unlock + `GL_KEEP_LOCK` gate removed |
| `consumer_thread` | pin retry loop kept; `pin_to_core` rejection → `fail_stop_dirty_race("consumer cpu affinity", pin_error)` |
| `reset_main_route_state` | `chain_timeout_us() == 0` → `fail_stop_dirty_race(EINVAL)` before workers start |
| `PiRace::run()` | queue handshake replaces plain settle-usleep; post-settle owner-presence recheck; both failures = DIRTY step 22 ETIMEDOUT |

Adaptations vs the PR text: our consumer pin has a pass-era verify/retry loop
(`GL_CONSUMER_CPU` override kept) - the fail-stop wraps the loop rather than
replacing it; our `reset_main_route_state` passes `select_enter_delay_us()`
as the initial delay (pass-era choice, kept); the PR's `lock_target = -1`
sentinel becomes a comment (dead store here - see §4 lint note).

### Fix 2 — SelectPolicy W2b fast repair

| Site | Change |
| --- | --- |
| `route/route_policy.hpp` | `SelectPolicy`: `#if defined(__ANDROID__)` `w2_fast_repair = true` + `[[gnu::noinline]]` hook declarations (host builds keep the neutral default; `route_policy_test.cpp` still asserts false off-Android) |
| `route/select_stack_route.cpp` | definitions inside the existing `__ANDROID__` region tail; includes `route/route_policy.hpp` + `race/threads.hpp` |

The select `activate` keeps this tree's pass5 invariant the PR text lacks:
the directly-fired repair request goes through `classify_write` (proof-free
verdict must be `image`) and carries its own `W2b repair va=... class=...`
instrument line, exactly mirroring `MulticastPolicy`'s definition. Logs carry
the `(select)` suffix.

### Fix 3 — victim fd placement + dead-victim handling

| Site | Change |
| --- | --- |
| `session/victim_process.cpp` | `move_above_select_route(fd)` = `fcntl(fd, F_DUPFD, kernel::PSELECT_ROUTE_NFDS)` + close old; `spawn_child` rewritten: `{-1,-1}` pipe arrays, `close_pipes` cleanup lambda, per-pipe failure paths, parent-side ends `cmd_write`(p2[1]) and `uid_read`(p3[0]) relocated above the route window, fork-failure resets all six UniqueFds |
| `verify_w2_stage` | tri-state contract: pre-write `waitpid(WNOHANG)` liveness check (exited/ECHILD → `mark_child_exited()` + return -1); cmd-write failure classifies EBADF/EPIPE/ESRCH as terminal (-1); uid read becomes a bounded 200×10 ms non-blocking poll (dead victim no longer parks the stage) |
| `session/victim_process.hpp` | contract comment: 1 success / 0 retryable / negative terminal |
| `backend/cve_2026_43499_backend.cpp` | `retry_write_stage` loop-top + post-write + tail verifies become tri-state (negative = terminal `return false`, staged as `"terminal"` at the tail); W2-fail path guards the `"X"` write and `waitpid` with `pipes.child() > 0` |

### Fix 4 — credential promotes LIVE init_cred

This tree ALREADY promotes `init_cred_alias` in `payload_builder.cpp`
(`preserve_child` + Credential mode). The PR hunk is comment-only; ported as
the documenting contract comment (compact erase stores child-8; only live
init_cred carries the SELinux security blob; the init_cred+8 side effect is
repaired by the W2b prebuilt route - fix 2). No behavioral change.

### Fix 5 — profile fidelity + hardening

| Site | Change |
| --- | --- |
| `kernel/constants.hpp` | `#ifdef PAGE_SIZE #undef PAGE_SIZE #endif` guard (bionic NDK r26+ macro collision); `MM_PARTIALS` 5 → 9 |
| `kernelsnitch/utils.h` | `pin_to_core` void → `[[nodiscard]] bool`, explicit `sched_setaffinity` error path (pr_error + errno restore); CPP02 comment updated |
| `kernelsnitch/kernelsnitch.h` | `(void)` cast at the init call site |
| `support/util.cpp` | two `(void)` casts (clone_child, spray release); `fill_profile_cred_copy` optional credential tail: presence pairing, copy-size bound, overlap checks vs usage/caps/refs, else skip |
| `profile/model.h` / `profile/binary.cpp` | `std::optional<uint32_t> tail_offset` / `std::optional<uint64_t> tail_value` + OPT entries in `kCred` |
| `tests/profile_binary_test.cpp` | round-trip vectors: present (0x80/2) and absent cases |
| `attack/ops.cpp` | `com.sukisu.ultra*` libksud.so find path (between weishu and resukisu, per diff order); `--allow-shell` removed from late-load |
| `backend setup` | main-thread pin rejection → `StageResult::Failed` before the race |

**Spec-vs-diff reconciliation (pin fallback):** the spec's "pin_to_core()
falls back to cpu0 when sched_setaffinity returns EINVAL" describes nothing
in pr960.diff - grep-verified. The actual mechanism is report-and-decide:
`pin_to_core` returns false, the backend/consumer/reset callers stop dirty,
the non-critical callers `(void)`-ignore. Ported per the diff.

**Profile assets:** marble 5.10 `.conf` files NOT modified. Their cred block
has `copy_size = 168`, which leaves no room for an eight-byte word at 0xa8
(the PR's old hardcoded tail offset); the new fields are OPT/presence-by-key
and absence degrades gracefully (`nullopt` ⇒ skip), so no config change is
needed or safe. Kotlin side untouched per spec (v2 format unchanged; no
version bump anywhere).

## 3. Core-code review: ownership & lifecycle tracking

Scope: the touched attack-path code and its resource closure (AGENTS.md core
review rules). Key objects:

| Object | Created | Owner/borrowers | Accessed until | Terminator | UAF check |
| --- | --- | --- | --- | --- | --- |
| waiter/owner/consumer threads | `run_main_route_threads` | `PiRace` PthreadOwners | route window + join | `request_stop` + join in `run_main_route_threads` (unchanged) | none introduced; thread fns only borrow `PiRace*` which outlives them (joined before reset) |
| `owner_tid` atomic | `reset()` = 0; owner stores tid | borrowed by `wait_for_owner_chain_queue` (main thread) | queue handshake window | next `reset()` | int32 scalar; no pointer lifetime |
| wait/target/chain futex words | process memory (race struct + payload page) | kernel rt_mutex state references them during the race | through owner cleanup + walk | page reclaimed by next spray (unchanged boundary) | the planted dead waiter word is the INTENTIONALLY exploited object (documented exception, confined to the plant/walk path); all auxiliary words stay process-owned |
| `target_futex` lock | owner `FUTEX_LOCK_PI` at thread start | released by owner immediately after chain attempt (fix 1) | - | release before waiter cleanup runs (ordering REQUIRED by the fix) | ordering preserved: release happens while owner thread alive; waiter cleanup then takes/skips per design |
| `chain_futex` lock | waiter locks first | owner queues behind it (deadline-bounded); waiter unlocks after `route_done` + `owner_chain_done` wait (existing sequence untouched) | route window | waiter unlock → owner exit-release (pass5 dead-owner-word fix kept, unconditional) | unchanged from pass-11 |
| victim pipes p1/p2/p3 | `spawn_child` | parent holds UniqueFds in `VictimContext`; child gets fork copies | W2 rounds | `close_pipes` on any setup failure; UniqueFd destructors; `mark_child_exited()` on terminal verify | NEW guards: writes/waitpid skipped when `child() <= 0`; verify returns terminal instead of writing through a dead fd - closes the UAF-on-reaped-victim hole the PR identified |
| prebuilt repair page | `prepare_good_kernel_page` + `stash_prebuilt_page` (prebuild hook) | session heap stash | until activate or discard | backend discards on route failure / activate failure paths (existing, unchanged semantics; select now shares multicast's exact contract) | single-owner stash; no double-activation path added |
| planted image / walk gate data | deposit + `walk_replay` structures | predeposit + consumer gates (pass 7-11 machinery) | arm decision | unchanged | gate code untouched; `plant_canary_test` green (forbidden-I/O scan intact) |

Endpoint/cleanup-order conclusion: every termination point above keeps its
pass-11 ordering (participants stop → synchronize → reclaim). Fix 1 adds one
new ordering REQUIREMENT (target release strictly before waiter timeout
cleanup) which the port implements literally; fix 3 adds terminal-state
detection that STRICTLY reduces write-after-death exposure. No refactor moved
a free/join/store relative to another.

## 4. Verification battery

### 4.1 Host suite

`make -C src native-host-tests` minus `cpp_link_probe_test` (known env
issue, ignored per spec): **34/34 PASS, ALL-GREEN** — re-run after the
final dead-store fix (§4.3), so the number reflects the exact committed
tree. Notable green members: `pi_race_test`, `select_stack_route_test`,
`tcp_zerocopy_route_test`, `route_lifecycle_test`, `backend_contract_test`,
`route_policy_test` (host `!SelectPolicy::w2_fast_repair` assert holds
under the `__ANDROID__` guard), `plant_canary_test` (forbidden-I/O scan
intact), `profile_binary_test` (tail-field round-trip present+absent).

### 4.2 NDK build

`make -C src ghostlock` exit 0. Zero warnings from any translation unit
this port touches. The build log carries exactly two warnings, both in
`core/route/tcp_zerocopy_route.cpp:354/:381` (`-Wsign-conversion`) — a
file untouched by this port, with the identical warnings present in the
pass-10 build log (`/tmp/ndk-pass10.log`) and `/tmp/build77.log`:
pre-existing, not new. Final binary md5
`6046f74eb7491faacc2fa97a2fc96be5`.

### 4.3 lint-tidy

Exactly the 3 documented baseline findings, line-drift only:

| Baseline finding | Pass-12 location | Drift cause |
| --- | --- | --- |
| `kernelsnitch/utils.h` ArrayBound | `utils.h:157` (was :152) | `pin_to_core` rewrite added lines above |
| `cve_2026_43499_backend.cpp` FixedAddressDereference | `:617` (was :598) | fix-3 edits above |
| `cve_2026_43499_backend.cpp` NullPassedToNonnull | `:680` (was :661) | fix-3 edits above |

One genuine NEW finding appeared mid-port and was fixed before commit:
clang-analyzer DeadStores on `lock_target = -1` in `owner_thread`
(threads.cpp:323). In the PR text that sentinel was READ by the
exit-time unlock; this port removes that unlock (per PR), making the
store dead here — the store was replaced by an explanatory comment.
Re-run after the fix: 3 errors, all baseline.

### 4.4 cmp_disasm vs pass-11 baseline

Baseline `/tmp/gl-baseline-pass11` (md5 `10b7b774a14095a263611e77b911afa2`).
`tools/cmp_disasm.py` RESULT: FAIL — EXPECTED and documented: the tool's
tolerances cover layout-shift/missing-worker classes but not the four
fully-DIFF'd functions, which are precisely the ones fix-1 rewrote.
Changed-function list (= the DIFF set + symbol delta):

* `owner_thread` 198→271 insns (fix-1: owner_tid store, CLOCK_REALTIME
  absolute chain deadline, immediate target release, exit-unlock/GL_KEEP_LOCK
  removal) + anon-namespace helpers folded into the body.
* `waiter_thread` 1199→1157 insns (timeout from `route_waiter_timeout_us()`;
  errno-zeroed park call).
* `consumer_thread` 2096→2095 insns (pin error tracking wrapped around the
  existing verify/retry loop; −1 insn net).
* `run_main_route_threads` 1402→1524 insns (queue handshake + settle +
  owner-presence recheck; strcmp pair removed = GL_KEEP_LOCK gate gone).
* LAYOUT-SHIFT (shape identical, annotated operands differ):
  `do_kernel5_fake_lock_route` (9 operands), `do_one_write` (5 operands) —
  propagation of `MM_PARTIALS` 5→9 into allocation-sizing constants.
* MISSING multicast workers: absent on BOTH sides (kernel-side names, never
  emitted in a userland binary) — tolerated class.
* Symbol delta additions: `SelectPolicy::w2_fast_repair_prebuild/activate`
  (fix-2), `verify_w2_stage` now an independent symbol, `spawn_child`
  cleanup lambda, `activate_prebuilt_page` independent symbol; GCC_except_table
  renumbering (codegen artifact). No unexpected deletions (see 4.5).

### 4.5 Attack-primitive preservation (spec requirement)

* **CMP_REQUEUE_PI issue site survives post-gate**: `mov w1, #0xc`
  (=FUTEX_CMP_REQUEUE_PI) present in `run_main_route_threads` in both
  binaries (base @0x39940, pass-12 @0x3c9f8). Source order verified:
  the gate VETO return (threads.cpp:1499) strictly precedes the sole issue
  (:1547) — the pass-11 fail-closed layer still gates issuance.
* **Futex op vocabulary unchanged**: owner/waiter/consumer op-immediate
  multisets pairwise identical between binaries ({LOCK_PI,UNLOCK_PI} owner;
  {WAIT,WAKE,UNLOCK_PI} waiter; consumer immediates identical). Fix-1
  changed arguments/deadlines/ordering, not the op set.
* **Spray/deposit/reclaim present**: `prepare_kernel_page` (spray+reclaim
  routine), `release_quarantined_reclaim_sockets`, `slab_drain` in both
  binaries; `do_one_write` layout-identical; `attack_write<{Select,Multicast,Tcp}Policy>`
  each 0x224 bytes, identical sizes in both binaries.
* **Multicast pipeline entry — symbol shift explained**: pass-11 emitted
  `Cve2026_43499Policy::run<MulticastPolicy>` out-of-line (0x2164 bytes @
  0x474d8, exactly ONE caller: `runtime::run_orchestrated_pipeline`);
  pass-12 shows no standalone symbol but `run_orchestrated_pipeline` grew
  0x3c84→0x5b2c (+0x1ea8 ≈ absorbed body): LTO inlined the single-caller
  template into its caller. Proof of intactness: ALL 52 call targets of the
  base function body are present in the pass-12 orch body (missing=0),
  including `attack_write<MulticastPolicy>` (xref count 11 == 11),
  `MulticastPolicy::w2_fast_repair_{prebuild,activate}`,
  `run_main_route_threads`, `prepare_good_kernel_page`,
  `release_quarantined_reclaim_sockets`, `slab_drain`, all verify-stage
  workers, `unwind_pi_state`, `park_retry_child`, `slide_prefetch_scan`;
  `w2::<route>::vr_needed` data symbols present in both. Emission shift,
  not functional loss.
* **prims.py skeleton diff of `run_main_route_threads`**: base=33 →
  cur=49 PLT-call events; every insertion/delete maps 1:1 onto fix-1
  (handshake `clock_gettime`/`usleep`//proc `open`/`read`/`close`/`sscanf`/
  `strstr` sequence inserted at position 8; deleted `strcmp` pair =
  GL_KEEP_LOCK gate removal; `pthread_join`/`clock_gettime` relocated).
  No reordering inside unchanged regions.

### 4.6 Wake-target expectation (spec item 5, code-read)

Pre-port the walked state anchored on the live init record because the PI
cycle never formed at requeue time (trial-77: WAKETASK constant
`task=ffffff802a79be80` = `slide_init_task`, 0 CMP_REQUEUE_PI fires, 14/14
vetoes). Post-port causal chain, verified in source end to end:

1. owner stores `owner_tid`, blocks on `chain_futex` with ABSOLUTE
   `CLOCK_REALTIME` deadline (threads.cpp ~L290-317) — the 5.10
   monotonic-as-past defect is gone;
2. main thread `wait_for_owner_chain_queue()` observes the owner actually
   sleeping in FUTEX_LOCK_PI via `/proc/<tid>/syscall` (fallback
   `wchan`/`stat`), bounded 200 ms; failure = DIRTY step-22 ETIMEDOUT
   fail-stop, never a blind fire;
3. only then does the unchanged gate block run and CMP_REQUEUE_PI issue —
   with owner queued, the kernel sees the owner→chain→waiter cycle,
   returns -EDEADLK, and `rt_mutex_cleanup_proxy_lock()` takes the lock
   itself and SKIPS `remove_waiter()`, leaving the stale `pi_blocked_on`
   at the planted DEAD stack waiter;
4. owner released `target_futex` IMMEDIATELY after its chain attempt
   (~L319-326), strictly before waiter timeout cleanup — the ordering the
   cleanup-skip depends on.

Expected trace signatures on the next cold-boot trial: `WAKETASK task=`
changes from the constant `slide_init_task` address to the planted-waiter
word; `CMP_REQUEUE_PI` fires > 0; `why=unknown-…` veto stamps disappear
unless the walk genuinely cannot NAME a word (the retained second safety
layer then vetoes by design — the trace distinguishes the two cases).

## 5. Baseline identifiers

* Pass-11 source: `b27594e6` (`codex/pass11-failclosed-taskreader`).
* Pass-11 binary: md5 `10b7b774a14095a263611e77b911afa2`, saved at
  `/tmp/gl-baseline-pass11` for the disasm diff.
* Pass-8 historical baseline: `/tmp/gl-baseline-pass8` (md5 `6b609991...`).