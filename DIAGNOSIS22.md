# Pass 10 — task-side containment for the planted PI walk (DIAGNOSIS22 / DIAGNOSIS21 task=... token)

Branch `codex/pass10-task-side-gate`, base `1128af79` (pass 9 head). Kernel
source of record: `/tmp/glk-src/aosp510/kernel/locking/rtmutex.c` +
`/tmp/glk-src/aosp510/include/linux/sched.h` + `/tmp/glk-src/v510236_rtmutex_common.h`
(android12-5.10.236, the device kernel). Evidence: trial 76 (APK v670, pass 9
build) field log `/home/node/.openclaw/workspace-main/artifacts/gl-trace76.log`
(final attempt lines 36993-37808; vetoes lines 26036-34960).

Outcome in one paragraph: trial 76 proved the page-side model complete-but-
insufficient — BOTH eager `DIAGNOSIS21` stamps returned `hops=1 verdict=ok`
(planted owner=0 clean terminus; the walk never left the sprayed page), the
page was verified clean end-to-end, yet the sched_setattr-driven walk still
died INSIDE the syscall (zero `SYSPOST tag=sched_setattr` lines in 37k log
lines). The faulting word cannot have come from the page: `rt_mutex_adjust_pi`
(rtmutex.c:1130-1151) locks `task->pi_lock`, reads `task->pi_blocked_on` and
dereferences `waiter->lock` (+0x38) when the waiter is not the task's own —
EXACTLY the trial-74 fault shape (`LDR x9,[x8,#0x38]`, x8 = a
slab-freelist-class garbage waiter VALUE = the pi_blocked_on word). Pass 10
lands the TASK-SIDE containment layer: a subject-set rule engine
(`walkreplay::task_side_gate`) over the victim (WAKETASK = slide_init_task()
class) and churn task pi fields with the spec-pinned vocabulary
(`wake_pi_lock`/`wake_pi_blocked_on`/`wake_pi_wait`/`churn_pi_blocked_on`,
fail-closed `value=unreadable`), appended to the DIAGNOSIS21 stamp as an
additive `task=ok|bad|unverified [field=... value=...]` token, wired into
BOTH walk entries' veto chains (skip attempt, no deposit consumed). IMPORTANT
DELIVERY STATE: this tree has NO kernel-content read primitive (pregate.hpp:30-40,
DIAGNOSIS18 §3 — see §2), so the layer ships behind the established dormancy
seam (`kTaskSideReaderAvailable=false`): the stamp prints `task=unverified`
and NOTHING new vetoes until a real reader lands; every other piece (rules,
grammar, wiring, offsets plumbing, host vectors) is live and tested against
an injected reader now. Flipping the flag + defining `read_task_word()` turns
enforcement on with no further code changes (§8).

## 1. Trial-76 decode (decisive; do not relitigate)

| Fact | Value | Note |
| --- | --- | --- |
| build confirmed | DIAGNOSIS21 lines present | the pass-9 binary ran in the field |
| requeue entry stamp | `DIAGNOSIS21 entry=requeue hops=1 verdict=ok` (log:37522) | page side perfect; walk stopped at the planted owner=0 terminus |
| sched_setattr entry stamp | `DIAGNOSIS21 entry=sched_setattr hops=1 verdict=ok` (log:37808 — LAST LINE OF LOG) | same; log ends here = death inside the syscall |
| fired attempt's predeposit gate | `WALKGATE arm_id=0 verdict=SAFE field=wake_task->pi_lock why=unknown src=predeposit` (log:37520 et al.) | "unknown" = the model could NOT verify the wake-target's pi_lock word; it merely did not fail (model-gap pass-through) |
| earlier vetoes | 13× `TRIGGER-GUARD ABORT reason=walk-replay-unsafe:wake_task->pi_lock src=predeposit requeue_skipped=1` + 2× `node->prio` (log:26036-34960) | the pass7.2 predeposit gate DID catch the wake-target pi-word class on other attempts — the pattern works; the fired attempt slipped through the unverified hole |
| wake target identity | `WAKETASK va=ffffff803a49a000 task=ffffff802a79be80 slide_delta=0000000028000000` (log:37792) | task= is `profile::slide_init_task()` (select_stack_route.cpp:639) — the victim subject is init_task-class, VA known |
| SYSPOST lines | ZERO in the whole log (also true trial 75) | consumer died inside the syscall every armed fire |
| carried fault shape (trial 74) | pc `rt_mutex_adjust_prio_chain+0x3f0`; `LDR x9,[x8,#0x38]`; x8=`0x5dd7376720`; call trace via `rt_mutex_adjust_pi` | x8 = garbage WAITER base read from a pi field; `[x8+0x38]` = `waiter->lock` — the rt_mutex_adjust_pi deref sequence |

Root cause of the gate failure: the containment model covered ONLY the sprayed
page. Every page word was verified clean (owner=0 terminus, all pointers
in-extent, DIAGNOSIS20 ok) — but the kernel walk ALSO dereferences kernel-TASK
words that no page reader can represent: `task->pi_lock`, `task->pi_blocked_on`,
`waiter->lock` via adjust_pi (rtmutex.c:1137-1146), and the victim's
`pi_waiters` rbtree in the requeue branch (v510236_rtmutex_common.h:67/:73).
A stale/live-kernel waiter pointer in ANY of those words faults the walk
outside our extent — the trial-74/76 fault-carrier class.

## 2. Premise conflict and the delivered design (disclosure)

The pass-10 task spec (req #2) directed a kernel-read of the live task pi
fields "via the EXISTING kernel-read primitive … it can read arbitrary kernel
VAs". That premise does not hold in this tree, verified before implementation:

- `race/pregate.hpp:30-40` (DIAGNOSIS18 §3) states it explicitly: "this tree
  has NO kernel-content read primitive … Until a reader lands,
  kPageReaderAvailable stays false". `read_node_region()` is declaration-only
  (no definition anywhere in the link; pregate_test.cpp:273 pins the future
  flip contract).
- No kcore//dev/mem/process_vm_readv/ptrace users exist (grep-audited);
  `support/util.cpp open_memfd` opens OUR OWN clone-child's USER address space
  for the collision leak — not kernel task_structs.
- Pass 8's DIAGNOSIS20 `plus38=` reads were PAGE-IMAGE reads: words inside our
  spray buffer whose VALUES name kernel VAs, checked for containment — they
  never read kernel memory AT a kernel VA.

Consequence: a fail-closed task-side check with no reader would veto EVERY
attempt and stall the exploit permanently (trials 70/71/72 lessons; pregate's
own warning: "A strict fail-closed against a nonexistent reader would skip
EVERY page and the exploit would never fire again"). This run was
non-interactive (no user clarification possible), so the delivered design
adopts the codebase's OWN established pattern for exactly this situation —
the pregate dormancy seam — and states the assumption:

**ASSUMPTION (stated per non-interactive-run policy):** ship the complete
task-side machinery behind `kTaskSideReaderAvailable=false`. While dormant:
stamp token `task=unverified`, veto predicate never fires, device behavior
unchanged. When a reader lands: flip the flag + define `read_task_word()`;
rules/grammar/wiring/tests need no further change (§8 checklist). The
alternative (tightening the model gate's `why=unknown` hole to fail-closed
TODAY) was rejected: it vetoes every attempt by construction (wake targets
are unmodeled on every arm) = guaranteed stall, violating the project's
anti-stall doctrine.

## 3. Subject rules and vocabulary (spec-pinned order, first failure wins)

| # | token | kernel word | offset (device authority) | accept / reject |
| --- | --- | --- | --- | --- |
| 1 | `wake_pi_lock` | `victim->pi_lock` (raw_spinlock_t word) | profile `fake_task_pi_lock_off()` (fallback 0x9EC) | READABILITY ONLY: readable => pass; unreadable => bad/unreadable. Not a modeled pointer (spinlock state, not a link) |
| 2 | `wake_pi_blocked_on` | `victim->pi_blocked_on` (rt_mutex_waiter *) | profile `fake_task_pi_blocked_on_off()` (fallback 0xA18) | 0 => clean terminus (rtmutex.c:1140 early exit) ; in-extent => planted waiter ; else BAD (live kernel-heap waiter = trial-74/76 fault carrier) |
| 3 | `wake_pi_wait` | `victim->pi_waiters.rb_root.rb_node` | profile `fake_task_pi_waiters_off()` (fallback 0xA00) | 0 => RB_EMPTY_ROOT (no tree ops) ; in-extent => planted node ; else BAD |
| 4 | `churn_pi_blocked_on` | `churn->pi_blocked_on` | same as 2 | same rule as 2 (adjust_pi derefs exactly this before the chain walk — trial-74 trace) |

Identity source: victim = `profile::slide_init_task()` (the WAKETASK stamp's
`task=` value; already carried by the plant spec as `task_va`). Churn = the
sched_setattr caller's own task_struct — NO pre-fire userspace identity source
exists; the glue passes identity 0 and the subject is SKIPPED (documented gap,
§6). Any subject with identity 0 is skipped by the rule engine (nothing to
verify, nothing to veto on). Read failure under a WIRED reader fails closed:
`field=<token> value=unreadable`.

Offset citation (spec req #4 — looked up, not guessed):
`include/linux/sched.h:1022-1033` orders the pi block
`pi_lock`(raw_spinlock_t)/`pi_waiters`(rb_root_cached)/`pi_top_task`/
`pi_blocked_on`(rt_mutex_waiter *); `rb_root_cached = {rb_root{rb_node},
rb_leftmost}` puts the rb_node head exactly at the pi_waiters offset (the
leftmost word +0x08 is NOT gated — spec pins the rb_node head only). Spacing
cross-check: 0x9EC(pi_lock,4B) .. 0xA00(pi_waiters) .. 0xA08(leftmost) ..
0xA10(pi_top_task) .. 0xA18(pi_blocked_on) — contiguous, matching the pinned
runtime_struct_offsets.h fallbacks (:119-137). Device glue uses the PROFILE
GETTERS (runtime authority: extract_rs-derived values for THIS kernel image,
hardcoded fallbacks above); `walk_replay.hpp` carries the literals only as
host-test constants (`kTPiLock`/`kTPiWaiters`/`kTPiBlockedOn`). No wire/profile
format change (the four offsets are ALREADY profile wire fields,
`profile/model.h:90` + `binary.cpp:71-73`).

## 4. Stamp grammar (DIAGNOSIS21 extended additively)

```
DIAGNOSIS21 entry=<requeue|sched_setattr> hops=<n> verdict=ok|bad [link=<n>|cycle field=<...> value=<...> expected=[lo,hi)]
        task=unverified                          <- dormant reader (verified=false)
        task=ok                                 <- all task-side words satisfied
        task=bad field=<token> value=<16hex>|unreadable   <- first failing word
```

The page-side fields stay VERBATIM (spec req #3); the token appends. Legacy
call form (no task verdict) produces the exact pass-9 strings — asserted by
the T8 regression vector. Worst-case line length (~210 chars) fits the
existing 256-byte buffers with margin.

## 5. Veto wiring (same mechanic as pass 8/9)

| Site | Location (post-pass-10) | Behavior |
| --- | --- | --- |
| consumer eager stamp | `race/threads.cpp` arm-decision block, right after DIAGNOSIS20/chain stamp | evaluates `evaluate_task_side(slide_init_task(), 0, extent, offsets)`; appends token to the fsynced DIAGNOSIS21 line BEFORE the critical section |
| consumer fire condition | inside `[CRITICAL-BEGIN]` region logic | `plant_chk.ok && walk_safe && chain_safe && task_gate_ok` — one extra BOOL in the CS (zero syscalls, zero I/O added) |
| consumer abort branch | after the !chain_safe branch | `TRIGGER-GUARD ABORT ... reason=task-gate:<field>` + flush of pageline/walkline/chainline; break WITHOUT syscall; deposit unconsumed (backend retry re-sprays) |
| predeposit (PiRace::run) | arm-veto chain | `!gate_safe \|\| !chain_safe \|\| !task_ok` -> `reason=task-gate:<field> src=predeposit requeue_skipped=1`, stage tag `predeposit_taskgate_veto`, ROUTE_RETRYABLE step 22 (unchanged return shape) |

Abort precedence (deterministic): plant-recycled > walk-replay > chain-gate >
task-gate. Dormant state: `verified=false` never sets `task_gate_ok=false`, so
today the fire decision is bit-identical to pass 9.

Core-code lifecycle note (AGENTS.md review rule): the rule engine is pure over
an injected reader functor + POD offsets — no allocation, no globals, no owned
resources, no ownership transfer. It runs EAGERLY (outside the critical
section); inside CS only a plain bool joins the fire condition. The veto path
skips the syscall and leaves the deposit untouched — identical resource
disposition to the pass-8/9 vetoes. No PI/waiter/deposit teardown order
changes.

## 6. Known gap disclosure: the churn-task subject

The churn task (sched_setattr caller = the consumer/prio-churn thread) has no
obtainable task_struct VA from userspace before the fire (no self-task_struct
mechanism exists in this tree; `/proc/self/*` exposes pid-level data only).
Its subject therefore runs SKIPPED (identity 0) at both sites. When a future
pass lands an identity source (or the kernel reader itself becomes a general
kernel-memory channel), passing the churn VA activates subject 4 with zero
further changes — the seam was built for it. The VICTIM subject (the class the
trial-74/76 traces actually implicate via adjust_pi on the walk target) IS
wired and will enforce once the reader lands.

## 7. Verification evidence (host-side; device trial pending — user-run)

| Gate | Command | Result |
| --- | --- | --- |
| Host suite | explicit 34-target build + per-binary runs | **34/34 PASS**, no failures (incl. plant_canary_test static CS check — the only CS addition is the `&& task_gate_ok` bool, no forbidden tokens) |
| New vectors | `walk_replay_test.cpp` T0-T8 | T0 dormancy pin (flag false, verified=false, `task=unverified` stamp, veto never fires); T1 spec(a) `wake_pi_blocked_on`=0x5dd7376720 + exact stamp string; T2 spec(b) `wake_pi_wait` non-planted; T3 spec(c) `churn_pi_blocked_on` garbage; T4 spec(d) all-clean AND planted-in-extent => ok/fire-allowed; T5 spec(e) unreadable => `value=unreadable` (both task-VA-outside-window and window-top shapes); T6 first-failure order pin; T7 identity-skip pin; T8 append grammar + legacy-string regression |
| Excluded gaps | `cpp_link_probe_test`, `host_attack_dataflow_test` | documented pre-existing env gaps on untouched TUs (gcc-14 stdint include_next; pass6.2 arm64 asm vs x86 gas) — identical to baseline |
| NDK build | `env -u ... ANDROID_NDK_HOME=/home/node/tools/ondk-r30.1 ... make -C src ghostlock` | exit 0; ZERO warnings beyond the documented `tcp_zerocopy_route.cpp:354/:381` pair; binary md5 `667848fb0a15feef16e3288539881043` |
| lint-tidy | `make -C src lint-tidy` (clean env) | exit 2 via `-warnings-as-errors` on EXACTLY the 3 documented baseline findings; ZERO findings in pass-10 files |
| cmp_disasm | `python3 tools/cmp_disasm.py /tmp/gl-baseline-pass8 build/native/ghostlock` | see §7.1 |

### 7.1 cmp_disasm hunk review (baseline = `/tmp/gl-baseline-pass8`, md5 `6b609991…`)

Tool verdict decomposes as expected: DIFF on the two instrumented functions
only (`consumer_thread` 1500->2096 insns, `run_main_route_threads`
957->1328); the four attack-primitive functions LAYOUT-SHIFT-only (tolerated
class); multicast workers MISSING in both binaries (documented baseline).
Primitive-skeleton review: consumer_thread shows INSERTION-only diffs plus the
two established inline-shape artifacts (baseline's inlined `syscall@plt` =
out-of-line `sched_setattr_raw` in current builds; one snprintf relocated) —
NO new deletions or reorders vs the pass-9-reviewed state; count deltas are
-flto-inlining-budget noise with identical semantic content. Fire-sequence
anchor dump confirms the sandwich is INTACT: `clock_gettime` (t_arm) ->
`bl sched_setattr_raw` -> errno load -> `clock_gettime` (t_after) -> SYSPOST
`gl_log`, unchanged; the task-gate boolean compiles to a pre-branch test
before the syscall region. Ordering invariant HELD: attack code vs
preparation/reclaim order unchanged; zero syscalls added inside the critical
section.

## 8. Reader activation checklist (when a kernel-read primitive lands)

1. Define `walkreplay::read_task_word(task_va, off, out) -> bool` (contract at
   walk_replay.hpp pass-10 layer; false on any read failure => rule records
   `value=unreadable` and fails closed).
2. Pin the offsets against kernel symbols (pahole/DWARF of the exact release)
   — the profile getters are the interim authority; confirm 0x9EC/0xA00/0xA18
   (or let the loaded profile override them at runtime, which it already does).
3. Flip `kTaskSideReaderAvailable` to true IN THE SAME COMMIT (missing
   definition = link error by design, pregate pattern).
4. Optionally supply the churn-task identity source (§6) to activate subject 4.
5. Re-run the full gate battery (host suite, NDK, lint, cmp_disasm hunk review)
   and a real-device trial: expect `task=ok`/`task=bad` tokens replacing
   `task=unverified`, and `reason=task-gate:` aborts instead of mid-syscall
   panics on the fault-carrier class.

## 9. What the next device trial must show

1. TODAY (dormant): `DIAGNOSIS21 ... task=unverified` tokens at both entries;
   fire decisions bit-identical to pass 9 (trial-76-class outcomes may repeat —
   the enforcement needs the reader; this pass makes the seam complete).
2. AFTER READER LANDS: every armed attempt carries `task=ok` (victim pi words
   clean/planted) or `task=bad field=<token> value=<ptr>` + a `task-gate:`
   abort BEFORE the syscall — the trial-74/76 fault-carrier class (garbage
   pi_blocked_on/pi_waiters words on the victim/churn task) can no longer
   reach the kernel walk silently.
3. Per KERNEL-PANIC-01 rules a single panic is NOT attributable without
   same-build reproduction + cold rerun; the profile stays unsupported until a
   real-device gate passes.