# Pass 9 — full-chain containment gate for the planted PI walk (DIAGNOSIS21)

Branch `codex/pass9-full-chain-gate`, base `9484d5b2` (pass 8 head). Kernel
source of record: `/tmp/glk-src/aosp510/kernel/locking/rtmutex.c` +
`/tmp/glk-src/v510236_rtmutex_common.h` (android12-5.10.236, the device kernel).
Evidence: trial 75 (APK v669, pass 8 build) field log + trial 74 oops decode.

Outcome in one paragraph: trial 75 proved the pass-8 single-hop contract
insufficient — BOTH eager `DIAGNOSIS20` stamps returned `verdict=ok` (hop-1
+0x38 targets inside the owned extent), yet the sched_setattr-driven
`rt_mutex_adjust_prio_chain` still panicked at the trial-74 death point:
`LDR x9,[x8,#0x38]` with x8=`0x5dd7376720`, a slab-freelist-class garbage VA
used as an OBJECT BASE at a depth BEYOND the first hop. The kernel walk follows
multiple links (lock → owner task → the task's PI wait list → each waiter →
waiter->lock → …); a garbage word at depth N replays SAFE through a hop-1-only
gate. This pass lands the full-chain containment gate: `walkreplay::full_chain_gate`
simulates the kernel walk over the planted structure with the kernel's OWN field
offsets, validating EVERY pointer value along the chain against the owned spray
extent (or the documented image-task whitelist), bounded at 16 visited objects
with cycle detection and a tolerated self-edge class; verdict=bad vetoes the
fire at both walk entries (skip attempt, no deposit consumed), and an eager
`DIAGNOSIS21` stamp at each entry names the failing link (`link=<n>|cycle
field=<owner|pi_lock|next|prev|plus38> value=<ptr> expected=[lo,hi)`). No plant
address, no fake_lock/fake_task geometry change; zero syscalls added in the
critical section; the WALKGATE and DIAGNOSIS20 mechanisms are unchanged and
extended additively.

## 1. Trial-75 evidence and the pass-8 gate failure

| Fact | Value | Note |
| --- | --- | --- |
| build confirmed | DIAGNOSIS20 stamps present | the pass-8 binary ran in the field |
| requeue stamp | `entry=requeue arm_id=0 node=ffffff87d9850300 plus38=ffffff87d9850000 owned=[ffffff87d9850000,ffffff87d9858000) verdict=ok` | hop-1 clean |
| sched_setattr stamp | `entry=sched_setattr arm_id=1 attempt=1 node=ffffff87d9853a00 plus38=ffffff87d9852000 owned=[ffffff87d9850000,ffffff87d9858000) verdict=ok` | hop-1 clean |
| outcome | panic in the sched_setattr-driven walk; log ends at that stamp | same death point as trial 74 |
| requeue_errno | 35 (EDEADLK) on the requeue path | the requeue MECHANISM is fine; not the crash trigger |
| trial-74 fault (carried) | pc `rt_mutex_adjust_prio_chain+0x3f0`; `LDR x9,[x8,#0x38]`; x8=`0x5dd7376720`; x9 pre-load `0x8c`=FAKE_WAITER_PRIO | the faulting BASE x8 is a planted link's VALUE gone garbage; the walk had already loaded a planted prio word before faulting |

Root cause of the gate failure (spec §"Root cause"): pass 8's
`plus38_readability` validates ONE hop — the arm node's +0x38 word at fire
time. The kernel chain walk reaches the fault node by following a link whose
VALUE is a garbage pointer (a waiter's PI-wait-list head / tree sibling /
owner word class), at a depth beyond the first hop. Checking hop 1 cannot rule
out a bad hop N.

## 2. Design: the full-chain containment walk

`race/walk_replay.hpp` gains `full_chain_gate(entry_lock, rd, owned_lo,
owned_hi, wl_lo, wl_hi)` — allocation-free, syscall-free, template reader —
mirroring `rt_mutex_adjust_prio_chain`'s planted-case state machine:

```
enter lock L                      (entry identity must be in-extent, else bad/entry)
[A] owner := *(L + 0x18)          field=owner    rtmutex.c:600/:697
      owner == 0            -> OK terminus (rtmutex.c:697 return 0)
      owner in whitelist    -> OK terminus (§2.2)
      owner outside extent  -> BAD owner
      enter owner task      (visit/cycle/bound checks)
[B] blocked := *(owner + 0xA18)   field=pi_lock  task_blocked_on_lock, rtmutex.c:757
      blocked == 0          -> OK terminus ([13] no next_lock -> out_put_task)
      blocked outside extent-> BAD pi_lock
      enter waiter          (visit/cycle/bound checks)
[C] l38 := *(waiter + 0x38)       field=plus38   rtmutex.c:537/:579 + BUG_ON
                                 (v510236_rtmutex_common.h:60)
      l38 == 0 or outside   -> BAD plus38 (pass8 strictness at EVERY depth:
                              every planted node stamps its lock VA)
      nxt := *(waiter + 0x08)     field=next     [684] enqueue descent right
      prv := *(waiter + 0x10)     field=prev     [684] enqueue descent left
      (zero = legitimate rb LEAF; nonzero must be in-extent or self-edge)
[D] lock := l38                 recurse; revisit => BAD cycle (plus38 link)
```

### 2.1 Hop vocabulary ↔ kernel words (both-sided citation)

| token | kernel word | offset | source |
| --- | --- | --- | --- |
| `owner` | `lock->owner` | +0x18 | rtmutex.c:600 compare / :697 exit test |
| `pi_lock` | `task->pi_blocked_on` (PI wait-list head → next waiter) | +0xA18 | `task_blocked_on_lock`, rtmutex.c:757 |
| `next` | `waiter->tree_entry.rb_right` | +0x08 | [684] `rt_mutex_enqueue` right descent; [663] erase relink sibling |
| `prev` | `waiter->tree_entry.rb_left` | +0x10 | [684] enqueue left descent |
| `plus38` | `waiter->lock` | +0x38 | rtmutex.c:537/:579 + top_waiter BUG_ON (rtmutex_common.h:60) |
| `cycle` | revisit of a visited object | — | bounds section below |
| `bound` | visit/iteration cap reached | — | defensive fail-closed |
| `entry` | the handoff lock identity itself | — | fail-closed on zero/foreign entry |
| `chunk` | page buffer absent | — | existing WALKGATE convention |

Offsets reuse the walk_replay.hpp constants the kernel walk model already uses
(`kLockOwner`, `kTPiBlockedOn`, `kWLock`, `kWRight`, `kWLeft`) — no new layout
authority.

Exclusions (deliberate, documented):

- `__rb_parent_color` (+0x00): carries RB color bits — the verified root
  encoding is the CONSTANT 1 (payload_builder.cpp single-node root encoding);
  a containment test would reject the constant. Modeled as data, not a link.
- `waiter->task` (+0x30): its value is the live victim task VA
  (`slide_init_task`, util.cpp:436) BY DESIGN, outside the spray extent; it is
  consumed only by the rtmutex.c:703-704 wake closure — governed additively by
  the pass7.2 `predeposit_prio_veto` rule — and gating it would veto EVERY arm
  (the trial 70/71 stall lesson). The chain-links-that-carry-garbage class
  (trial 74/75) does not run through this word.

### 2.2 Image-task whitelist rationale

`[wl_lo, wl_hi)` is a single optional region; a whitelisted OWNER is an ACCEPTED
TERMINUS: the kernel acquires `owner->pi_lock` and exits at [10]-[13] with the
task's PI wait list known-empty — nothing further is dereferenced from the
planted side and (no kernel-read primitive exists, pregate.hpp dormancy)
nothing further CAN be verified. Current arm geometry needs NO whitelist entry:
every planted lock header stamps `owner=0` (util.cpp:469 legacy header spec;
payload_builder `build_rt_mutex_header` stores `spec.owner` = 0 for slot
headers), so the production chain terminates cleanly at hop 1 ([A]). The seam
exists for future geometries; any future entry MUST be a task whose pi_wait
list is known-empty or fully planted, else fail closed. Both device sites pass
an empty whitelist today.

### 2.3 Bounds, cycles, the allowed self-edge

- Hard cap: `kFullChainMaxNodes` = 16 distinct visited objects AND 16 loop
  iterations; either firing fails closed (`bound`). Pigeonhole: with ≤16 slots,
  any longer chain repeats an address first → `cycle` precedes `bound` except
  on depth overflow, which `bound` catches.
- Allowed self-edge: a link whose target lands INSIDE the span of the object it
  was read from (`[obj, obj+0x60)`) registers no new visit and is tolerated —
  mirroring the planter's own RB_CLEAR_NODE self-parent stamp
  (payload_builder.cpp: `node+0x18 == node+0x18`, the RT_EMPTY_NODE
  early-return contract). A pure self-loop therefore cannot hang the gate: it
  re-enters a registered object (→ `cycle`) or burns iterations (→ `bound`).
- Any OTHER revisit is a CYCLE → verdict bad, stamped with the `link=cycle`
  token (in place of the numeric hop) plus the field of the link that carried
  the walk back.

### 2.4 Epistemology (unchanged from pass 8)

No kernel-content read primitive exists (`race/pregate.hpp`:
`kPageReaderAvailable=false` dormancy). "Readable" therefore means "resolves
inside the owned extent at gate time over the page image the plant occupies" —
the bookkeeping/stamp contract, enforced at FIRE time over freshly re-read
words. The device reader range-checks the VA BEFORE the mask-based
`rt_mutex_plant_buf_off` mapping, so a foreign VA fails closed instead of
aliasing onto our page bytes.

### 2.5 Fire-veto mechanics (same as pass 8)

- Consumer site (sched_setattr): the critical-section chain gate runs over the
  FRESH re-read page words (buffered, pure memory, flushed after the region);
  `chain_safe=false` joins `plant_chk.ok && walk_safe` in the fire condition —
  verdict=bad skips the attempt WITHOUT issuing the syscall and WITHOUT
  consuming the deposit (backend retry re-sprays), abort line
  `TRIGGER-GUARD ABORT ... reason=chain-gate:<field>`.
- Pre-deposit site (requeue): verdict=bad vetoes the arm before
  CMP_REQUEUE_PI — `ROUTE_RETRYABLE` step 22, stage tag
  `predeposit_chaingate_veto`, `requeue_skipped=1`.
- The eager DIAGNOSIS20 stamps are UNCHANGED (they proved their field value:
  build confirmation + arm identity).

## 3. Field inventory: what is gated where

| Gate point | Location (post-pass-9) | What it enforces |
| --- | --- | --- |
| eager DIAGNOSIS21 (sched_setattr) | `race/threads.cpp` consumer arm-decision block, right after DIAGNOSIS20 | whole-chain containment over the armed/fallback lock identity, durable before the critical section |
| fire-time chain gate (sched_setattr) | same function, inside `[CRITICAL-BEGIN]` after the WALKGATE block | the SAME contract over fresh re-read words; vetoes the fire |
| eager DIAGNOSIS21 (requeue) | `PiRace::run` pre-deposit gate, right after DIAGNOSIS20 | whole-chain containment over the gated lock identity, durable before CMP_REQUEUE_PI |
| pure verdict layer | `race/walk_replay.hpp` `full_chain_gate` + `full_chain_stamp_line` | the algorithm + the exact stamp format (one authority, used by sites and tests) |

Eagerness/durability: identical to DIAGNOSIS20 — `pr_info` → `support::gl_log`
mirrors to stdout + logcat + fsync'd trace fd + O_SYNC trial log, so the stamp
survives even if the fire panics the kernel.

## 4. DIAGNOSIS21 stamp format

```
DIAGNOSIS21 entry=<requeue|sched_setattr> hops=<n> verdict=ok
DIAGNOSIS21 entry=<requeue|sched_setattr> hops=<n> verdict=bad link=<n>|cycle field=<owner|pi_lock|next|prev|plus38|entry|bound|chunk> value=<16hex> expected=[<16hex>,<16hex>)
```

- `hops=` — pointer-word inspections performed (including the failing one and
  clean-terminus reads). The production-shape chain (stamped owner=0) reports
  `hops=1`.
- `link=` — the 1-based hop index of the failing inspection, OR the literal
  token `cycle` for a revisit finding (spec shorthand "bad link=cycle").
- `value=` — the pointer VALUE that failed containment; for a window-unrepresentable
  read it is the address attempted.
- `expected=[lo,hi)` — the owned extent the value had to land in.

## 5. Regression vectors (tests/walk_replay_test.cpp pass9 section E0-E9; tests/walk_sim_test.cpp vector (i))

- E0: production-shape pin — stamped owner=0 ⇒ ok at exactly `hops=1` + the
  exact ok stamp string.
- E1 (spec case a): hop-1 valid, hop-2 GARBAGE — the task's PI wait-list head
  carries the trial-74 x8 value `0x5dd7376720` verbatim ⇒ bad, `link=2
  field=pi_lock`, EXACT bad-stamp string asserted.
- E2 (spec case b): fully-contained two-level chain ⇒ ok with the exact hop
  count 6 (owner[1] blocked[2] plus38[3] next[4] prev[5] terminus-owner[6]).
- E3 (spec case c): cycle beyond any self-edge — second-level waiter's +0x38
  points back at the visited entry lock ⇒ bad `link=cycle field=plus38
  hops=10`.
- E4: the ALLOWED self-edge (waiter tree link inside its own span) does NOT
  trip the cycle rule; chain stays ok.
- E5: six-level chain exceeds the 16-object cap ⇒ bad `bound` (hops=26).
- E6: whitelisted image owner ⇒ accepted terminus (ok, hops=1); without the
  whitelist the same word fails closed `field=owner`.
- E7: entry identity fail-closed (zero / out-of-extent handoff).
- E8: plus38 zero at depth ⇒ fail closed (pass8 contract at every depth).
- E9: window-unrepresentable read (task near page top, +0xA18 past the chunk)
  ⇒ bad at that field with the attempted address.
- sim (i): the integration seam in walk_sim_test — contained chain ok + the
  hop-2 garbage class bad, through the same reader shape the device glue uses.
- REGRESSION: all pass-8 vectors (D0-D5), the coherence/predeposit matrices and
  every earlier suite binary unchanged and passing.

## 6. Verification evidence (host-side; device trial pending — user-run)

| Gate | Command | Result |
| --- | --- | --- |
| Host suite | explicit 34-target build + per-binary runs (`make -C src ../build/host-test/<t>` × 34) | **34/34 PASS**, no failures |
| `cpp_link_probe_test` | `make -C src native-host-tests` aggregate | EXCLUDED — documented env gap (gcc-14 `stdint.h` `include_next` defect, identical on baseline; untouched TU) |
| Dataflow suite | `make -C src host-attack-dataflow-test` | EXCLUDED — pre-existing env gap: pass6.2-era arm64 asm (`isb`/`mrs cntvct_el0`/`prfm`, commit `6aac3178`) cannot assemble under x86 gas; file untouched by this pass; identical on baseline |
| NDK build | `env -u CPLUS_INCLUDE_PATH -u C_INCLUDE_PATH -u CPATH ANDROID_NDK_HOME=/home/node/tools/ondk-r30.1 LD_LIBRARY_PATH=/home/node/tools/tc/usr/lib/x86_64-linux-gnu make -C src ghostlock` | exit 0; ZERO warnings beyond the documented `tcp_zerocopy_route.cpp:354/:381` baseline pair; `race/threads.cpp` recompiled clean; binary md5 `59d52352b477619c6d342d8c1fbafe5b` |
| lint-tidy | `make -C src lint-tidy` (clean env) | exit 2 via `-warnings-as-errors` on EXACTLY the 3 documented baseline findings (`kernelsnitch/utils.h:152` ArrayBound, `cve_2026_43499_backend.cpp:598` FixedAddressDereference, `:661` NullPassedToNonnull); ZERO findings in pass-9 files. Mid-pass the analyzer caught 2 genuine dead stores (`chain_safe` pre-set in the null-page branches, overwritten by the single shared `chain_safe = cv.ok` assignment) — FIXED before commit (one authority per variable) |
| cmp_disasm | `python3 tools/cmp_disasm.py /tmp/gl-baseline-pass8 build/native/ghostlock` | see §6.1 — expected DIFF verdict on the two instrumented functions only |

### 6.1 cmp_disasm hunk review (baseline = `/tmp/gl-baseline-pass8`, md5 `6b609991…`, clean-head pass-8 build)

Tool verdict: `RESULT: FAIL` decomposes as expected:

- `DIFF consumer_thread` (base=1500, cur=2056 insns) and `DIFF run_main_route_threads`
  (base=957, cur=1286): the two functions that received the new DIAGNOSIS21
  eager-stamp + walker code. Hunk-level review (llvm-objdump skeletons):
  - `run_main_route_threads` (PiRace::run): PURE INSERTION class — the primitive
    skeleton diff shows only `snprintf` insertions (the eager DIAGNOSIS21 line +
    abort warning), zero deletions/reorders.
  - `consumer_thread`: the raw skeleton diff first showed apparent
    `syscall`/`snprintf` deletions; investigation proved them INLINING-SHAPE
    artifacts, not lost primitives: the baseline's third `syscall@plt` site is
    the INLINED body of `sched_setattr_raw`; the current build calls it
    out-of-line (`bl ghostlock::support::sched_setattr_raw`) and the callee
    verifiably retains `mov w0,#0x112` + `__errno` reset + `syscall@plt`. The
    fire sequence is semantically IDENTICAL: same `clock_gettime` t_arm/t_after
    sandwich around the fire, same SYSPOST `gl_log`, same elapsed-time magic-number
    block. Net primitive delta = inserted snprintf sites only (stamp formatting).
  - Ordering invariant HELD: every new block (eager D21 stamp, fire-time walker,
    abort branch, post-region flush) sits in its designed position relative to
    WALKGATE/fire/SYSPOST; NO syscall is added inside the critical section
    (walker = pure page-image memory reads; the buffered `chainline` flushes
    through the existing post-region `gl_log` path, same contract as
    `pageline`/`walkline`).
- Four attack-primitive functions (`owner_thread`, `waiter_thread`,
  `do_kernel5_fake_lock_route`, `do_one_write`): LAYOUT-SHIFT class only
  (annotated address operands shift because code size moved) — the tolerated
  class from prior passes; instruction sequences otherwise congruent.
- `MISSING multicast_owner_worker` / `multicast_waiter_worker`: absent in BOTH
  binaries — documented baseline condition (workers compiled out), unchanged.

Core-code lifecycle note (AGENTS.md review rule): the fire-time walker borrows
the session page buffer (`heap.skb_buffer.get()` / predeposit `pg`) read-only
within its scope; no allocation, no new global state, no ownership transfer,
no resource created/held/freed by the gate. The veto path skips the syscall
and leaves the deposit unconsumed — identical resource disposition to the
pass-8 walk_gate veto. No change to any PI/waiter/deposit teardown order.

## 7. What the next device trial must show

1. One `DIAGNOSIS21 entry=... hops=N verdict=ok` line per walk entry on every
   armed attempt — the WHOLE chain (not just hop 1) resolved inside the owned
   extent at fire time. Production geometry expects `hops=1` (stamped owner=0
   clean terminus).
2. If a planted link carries garbage at fire time, the line pins it exactly:
   `verdict=bad link=<n> field=<owner|pi_lock|next|prev|plus38>
   value=<the garbage VA> expected=[lo,hi)` + the `chain-gate:` abort — the
   trial-74/75 fault class can no longer recur silently: it vetoes the fire
   before the syscall instead of panicking the kernel mid-walk.
3. `link=cycle` would mean the planted graph folded back on itself at fire
   time (recycle class), naming the carrying link.
4. Per KERNEL-PANIC-01 rules a single panic is NOT attributable without
   same-build reproduction + cold rerun; the new profile stays unsupported
   until a real-device gate passes.