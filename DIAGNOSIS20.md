# Pass 8 — safe planted walk: fire-time +0x38 readability contract + eager DIAGNOSIS20 walk-entry stamps

Branch `codex/pass8-safe-planted-walk`, base `28a1bfd6` (pass 7.4 head). Kernel
source of record: `/tmp/glk-src/aosp510/kernel/locking/rtmutex.c` +
`/tmp/glk-src/v510236_rtmutex_common.h` (android12-5.10.236, the device kernel).
Evidence: trial 74 oops decode (this pass' input; see §1).

Outcome in one paragraph: the trial-74 fault is the walk loading the
`waiter->lock` word (`LDR x9,[x8,#0x38]`) off a dangling/planted object whose
+0x38 target is NOT inside the owned spray extent — the same planted/freed
traversal family as the Dec 17-19 md_history NULL-deref/garbage-VA runs. The
planter already stamps every depth-1/2 walk field at PLANT time (node +0x38 =
its own lock VA; legacy W0 +0x38 = fake_lock), but nothing enforced that the
word STILL resolves inside the sprayed chunk image at FIRE time — a
stamp-to-fire recycle leaves the kernel walking a foreign pointer. This pass
lands the additive fix: a pure `plus38_readability` verdict layer wired into
`walk_gate` (fail-closed, fires only on otherwise-safe walks), owned-extent
injection at both device gates, and an eager `DIAGNOSIS20` stamp at each walk
entry (sched_setattr / requeue) recording the observed +0x38 target, the owned
extent and the verdict BEFORE the fire decision. No plant address, no
fake_lock/fake_task geometry change; zero syscalls added in the critical
section; the WALKGATE mechanism is unchanged and extended additively.

## 1. Trial-74 oops decode (decisive; do not relitigate)

| Fact | Value | Note |
| --- | --- | --- |
| trigger | REAL `sched_setattr` syscall (SCHED_RR prio-churn thread) | `__sched_setscheduler → rt_mutex_adjust_pi → rt_mutex_adjust_prio_chain`; NOT the futex CMP_REQUEUE_PI requeue |
| pc | `rt_mutex_adjust_prio_chain+0x3f0` (~25% into fn) | early owner/top_waiter deref window |
| faulting load | `LDR x9,[x8,#0x38]` | `waiter->lock` word (`rt_mutex_waiter lock@0x38`, v510236_rtmutex_common.h:31) |
| x8 | `0x5dd7376720` | planted/dangling base; slab-freelist-class top byte 0x5d |
| computed fault addr | `[x8+0x38]` = `0x5dd7376758` | oops prints `0x5dd76758` |
| x9 | `0x8c` (=140) | equals `kernel::FAKE_WAITER_PRIO` stamped at legacy W0 +0x40 (util.cpp:536/:544 family); the walk loaded a prio word of 140 before faulting — LEGACY-W0 identity evidence for this walk |
| Comm | `libghostlock.so` | our binary in the fatal context |

The +0x38 load appears at three walk points: rtmutex.c:537 (chain-change
compare `next_lock != waiter->lock`), :579 ([4] next-lock follow), and the
`BUG_ON(w->lock == lock)` load inside `rt_mutex_top_waiter`
(v510236_rtmutex_common.h:60). All three read the SAME word the planter stamps.

md_history family (Dec 17-19, same dgt): NULL derefs @0/8/c38 then garbage-VA
paging — all planted/freed-struct traversal, consistent with an incomplete
planted owner-chain. KERNEL-PANIC-01 causality rules apply: one-run attribution
is invalid; the next device trial decides.

## 2. Design decisions (Option A landed; Option B infeasibility disclosed)

- **Option B (pre-walk kernel-read gate) is NOT implementable as written**:
  `race/pregate.hpp` documents that NO kernel-content read primitive exists
  (`kPageReaderAvailable=false`, dormant; kernelsnitch leaks addresses only).
  Any "kernel-read via the existing spray page path" gate would need a reader
  that does not exist. Disclosed per the brief; proceeded with Option A.
- **Option A audit result**: EVERY field the 5.10 walk dereferences at depth
  1-2 is ALREADY stamped readable-at-plant-time (inventory in §3). The clean
  termini all resolve without foreign memory: rtmutex.c:518 (`!waiter`), :537
  (`next_lock != waiter->lock` exit), :569-571 (`rt_mutex_waiter_equal` +
  !detect_deadlock → out_unlock_pi), :697 (`!rt_mutex_owner(lock)` → wake
  check :703-704 → return 0). With owner=0 and the coherent tree, the walk
  reaches :697 and returns cleanly — a self-consistent planted terminus.
- **The actual gap is fire-time**: the stamps hold at plant time; nothing
  verified the walked node's +0x38 word STILL lands inside the owned spray
  extent when the fire fires. A stamp-to-fire recycle/overwrite (the 0x5d
  freelist-class base proves the walked object was recycled) makes the kernel
  follow a foreign pointer. The fix enforces the contract at BOTH gates over
  freshly re-read words, fail-closed, with an eager durable diagnostic.
- **No geometry change** was needed: plant addresses, fake_lock (+0x0),
  fake_w0 (+0x300), fake_task (+0x400), slot area (+0x2000, 64×0x40) and node
  area (+0x3A00, 64×0x50) are untouched. Zero-syscall-in-critical-section
  preserved (the new code is pure memory reads + gl_log, outside/at the
  decision boundary exactly like the existing decision lines).

## 3. Field inventory: where +0x38 (and every depth-1/2 word) is made readable

Stamp sites (unchanged by this pass — the contract they establish is what
pass 8 now ENFORCES at fire time):

| Word | Stamped at | Source line |
| --- | --- | --- |
| slot node `+0x38` (lock) = the slot's own lock VA | per-slot node plant | `memory/payload_builder.cpp:166` (`span_store64(node, 0x38, spec.lock)`) |
| legacy W0 `+0x38` (lock) = fake_lock | legacy W0 plant | `support/util.cpp:527` and `:553` (`put64(p, kernel::W0_OFF + 0x38, ...fake_lock)`) |
| slot header rb_root = node_va | per-slot header plant | `attack/write_guard.hpp` slot_geometry pair + planter (pass 7.4 single-source) |
| node task/pi_tree/tree/prio/deadline | node plant | `payload_builder.cpp:156-168` |
| canary fill covers unowned words | `fill_plant_canaries` | exclusions in `plant_excluded()` |

New enforcement (this pass):

| Piece | File:line | Behavior |
| --- | --- | --- |
| `Plus38Readability` + `plus38_readability(target, lo, hi)` | `race/walk_replay.hpp:517-531` | ok iff target ≠ 0 AND lo<hi AND lo ≤ target < hi; else why ∈ {plus38-no-range, plus38-null, plus38-outside-owned} (fail closed) |
| `GateIn.owned_lo/owned_hi` | `race/walk_replay.hpp` (GateIn tail) | owned extent [lo,hi) injected by both device gates |
| walk_gate upgrade | `race/walk_replay.hpp:643-657` | flips an otherwise-SAFE walk to UNSAFE, `field=owner+0x38 src=prewalk phase=Main va=node+0x38 val=target`; ADDITIVE-ONLY (an unsafe replay keeps its specific finding); Main phase ⇒ predeposit veto stands on ANY prio word |
| consumer gate injection | `race/threads.cpp:590-594` | owned = [plant_sbase, plant_sbase+kPayloadChunkSize) |
| predeposit gate injection | `race/threads.cpp:868-871` | owned = [gate_sbase, gate_sbase+kPayloadChunkSize) |
| DIAGNOSIS20 sched_setattr entry | `race/threads.cpp:352-409` | eager stamp at arm-decision time, BEFORE the critical section |
| DIAGNOSIS20 requeue entry | `race/threads.cpp:950-973` | eager stamp before CMP_REQUEUE_PI fires |

Eagerness/durability: `pr_info` → `support::gl_log` mirrors to stdout + logcat
+ fsync'd trace fd + O_SYNC trial log and returns only after persistence — the
same decision-time flush contract as the CHAINSTATE/decision lines, so the
stamp survives even if this attempt's fire panics the kernel.

## 4. DIAGNOSIS20 stamp format

```
DIAGNOSIS20 entry=sched_setattr arm_id=<n> attempt=<n> node=<16hex> plus38=<16hex> owned=[<16hex>,<16hex>) verdict=ok|unreadable
DIAGNOSIS20 entry=requeue        arm_id=<n>                node=<16hex> plus38=<16hex> owned=[<16hex>,<16hex>) verdict=ok|unreadable
```

- `entry=` — the walk entry discriminator required by the brief (real
  sched_setattr fire vs futex requeue fire).
- `plus38=` — the observed +0x38 target word of the gated/walked node (the
  exact field of the trial-74 faulting load). Zero when the window was not
  representable ⇒ fails closed ⇒ verdict=unreadable.
- `owned=[lo,hi)` — the sprayed chunk extent the target must land in.
- `verdict=` — `ok` (inside extent, nonzero) or `unreadable` (any fail-closed
  reason; the companion WALKGATE/abort line carries the precise `why=`).

## 5. Regression vectors (tests/walk_replay_test.cpp, pass8 section D0-D5)

- D0: pure helper matrix — interior + both edges ok; zero target, outside-owned,
  unset extent fail closed with distinct whys (hi edge exclusive).
- D1: clean sentinel plant with +0x38 OUTSIDE the owned extent — load-only
  replay comes back SAFE (the invisible class), the contract flips it;
  `field=owner+0x38 src=prewalk why=plus38-outside-owned`; predeposit veto
  stands on BOTH baseline words.
- D2: zero +0x38 word → plus38-null, fail closed.
- D3: ADDITIVE-ONLY — S9 wake-closure shape + bad +0x38 keeps the wake finding.
- D4: coherent + inside-extent + sentinel plant unchanged SAFE (B2 contract
  re-pinned; no regression under the new guard).
- D5: gate seam call counts pin one run per end-to-end vector.

## 6. Verification evidence (host-side; device trial pending — user-run)

| Gate | Command | Result |
| --- | `make -C src native-host-tests` + per-binary run | **34/34 PASS** (cpp_link_probe_test excluded: documented gcc-14 `cc1` posix_spawnp gap; build error identical to baseline) |
| NDK build | `env -u CPLUS_INCLUDE_PATH ... ANDROID_NDK_HOME=/home/node/tools/ondk-r30.1 make -C src ghostlock` | zero NEW warnings (only tolerated tcp_zerocopy_route.cpp:354/:381 baselines); post-lint-fix rebuild byte-identical (cast restructure is codegen-neutral on LP64) |
| lint-tidy | `make -C src lint-tidy` (clean env) | exactly the 3 documented baseline findings (kernelsnitch/utils.h:152, cve_2026_43499_backend.cpp:598/:661); ZERO findings in pass-8 files (two transient bugprone-misplaced-widening-cast findings fixed by per-operand widening) |
| cmp_disasm | `LLVM_OBJDUMP=... python3 tools/cmp_disasm.py /tmp/gl-baseline-pass8 build/native/ghostlock` (baseline md5 6b609991…, clean-head build) | hunk-reviewed, see §6.1 |

### 6.1 cmp_disasm hunk review (baseline = clean head 28a1bfd6)

| Function | Tool verdict | Review conclusion |
| --- | --- | --- |
| owner_thread | LAYOUT-SHIFT (1 annotated operand) | PRIMITIVE-SKELETON IDENTICAL; address-operand relocation only (section shift) |
| waiter_thread | LAYOUT-SHIFT (23) | PRIMITIVE-SKELETON IDENTICAL; same class |
| consumer_thread | DIFF +33 instr | call-sequence delta = EXACTLY the DIAGNOSIS20 pair (snprintf@plt + gl_log) + internal `b`/log realignment artifacts; primitive skeleton delta = ONE inserted snprintf; all futex/svc primitives in unchanged order; layout-normalized replace hunks are register-allocation/stack-slot churn from the added live range. Attack/primitive ordering invariant HOLDS |
| run_main_route_threads | DIFF +29 instr | the inlined PiRace::run seam carrying the requeue stamp: call delta = exactly snprintf+gl_log; primitive delta = ONE snprintf; frame 0x220→0x2f0 matches the inlined diagnostic block. Ordering invariant HOLDS |
| do_kernel5_fake_lock_route | LAYOUT-SHIFT (8) | PRIMITIVE-SKELETON + CALL-SEQUENCE IDENTICAL |
| do_one_write | LAYOUT-SHIFT (3) | PRIMITIVE-SKELETON + CALL-SEQUENCE IDENTICAL (Multicast + Select policy variants checked); tolerated adrp class |
| multicast_owner/waiter_worker | MISSING in both binaries | documented baseline gap |

Review method: instruction-list difflib under cmp_disasm normalization plus
extracted call-target sequences and svc/@plt primitive skeletons
(owner/waiter/kernel5-route/do_one-write fully identical; the two instrumented
functions differ ONLY by the inserted diagnostic calls). No attack primitive
was deleted, reordered, or altered relative to preparation/reclaim code.

## 7. What the next device trial must show

1. `DIAGNOSIS20 entry=sched_setattr ... plus38=<va> owned=[...) verdict=ok`
   with plus38 inside the owned extent on every armed attempt — proves the
   walked object is OURS at fire time (the trial-74 0x5d class cannot recur
   silently: it now either vetoes with `verdict=unreadable` + WALKGATE abort,
   or the walk proceeds on owned bytes).
2. If verdict=unreadable appears: the stamp pins the exact observed foreign
   target + extent — the mislanding/misroute suspect set narrows to the
   stamp-to-fire window itself.
3. Root-stick outcome decides Option A efficacy; per KERNEL-PANIC-01 rules a
   single panic is NOT attributable without same-build reproduction + cold
   reboot rerun. New profiles remain unsupported until device-verified.