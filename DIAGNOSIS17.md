# Pass 7.2 — downgrade the WHOLE wake-continuation path on a baseline word

Device evidence: the **trial 71** run on the pass 7.1 head `e872ed92`
(kernel 5.10.236-android12-9-00003). Pass 7.1 fixed the trial-70
`node->prio` false positive — every arm now carries the baseline template
word `node_prio=0x000000000000008c` (= 140), so the prio rule itself passes.
But the arm still stalls: **0 SAFE / 12 UNSAFE, every one
`field=wake_task->pi_lock`**, 0 `CMP_REQUEUE_PI` issued, clean exit 1 at
~275 s, no reboot. The stall moved one field over. This pass replaces the
single-signature whitelist with a **path-tagged closure downgrade**: when the
prio word is baseline, the replay's entire wake-continuation path is
downgraded (any field, any why), while every non-wake finding and every hot
word still veto.

## 1. Finding — trial 71: the gate vetoed everything, one field over

### 1.1 The numbers (`gl71-trace.log`)

| metric | value |
|---|---|
| `WALKGATE ... src=predeposit verdict=SAFE` | **0** |
| `WALKGATE ... src=predeposit verdict=UNSAFE` | **12** |
| `field=` across all 12 | `wake_task->pi_lock`, **uniform** |
| `node_prio` across all 12 | `000000000000008c` (= 140), **constant** (the baseline template — pass 7.1's prio rule passed) |
| distinct `lock_root` pages behind the 12 | **12** (a different page each time — not a local artifact) |
| `CMP_REQUEUE_PI` issued | **0** → 0 verified writes → the exploit stalled |
| `TRIGGER-GUARD ABORT ... reason=walk-replay-unsafe:wake_task->pi_lock src=predeposit requeue_skipped=1` | 12 |
| W1 lifecycle | 15 SELinux attempts (30 attempt log lines), exhaust → `Write 1 failed` → `STAGE:exit`; `W1VERIFY outcome=not_achieved` ×15 |
| surrounding families | 3 `heap spray failed` (attempts that never reached the gate); 8 `pselect deposit_check ... reason=lock-slot-nonzero` (post-veto deposit activity, the DIAGNOSIS15 §5 residual — a separate guard, not the walk gate) |
| device end state | survived: exit 1 at t≈275 s (`6177313049`→`6452598651` µs); **no** panic/BUG/reboot line anywhere |

Two facts pin the diagnosis:

1. **The prio rule works.** All 12 arms carry `node_prio=0x8c` (baseline), so
   pass 7.1's `predeposit_prio_baseline` correctly classified the page as
   "our plant, not hot." The trial-70 stall (constant `field=node->prio`) is
   gone.
2. **The wake-continuation signature is the new blocker.** Every arm is vetoed
   at `field=wake_task->pi_lock` — a DIFFERENT field than the single signature
   (`sched_class->enqueue_task` / `image-indexed`) the pass7.1 whitelist
   accepts. The downgrade therefore never fired, and the arm aborted exactly as
   if the word were hot.

The sample line (verbatim, ANSI-stripped) shows the diagnostic gap this pass
also closes — the trace prints `field=` but NOT `why=`, so trial 71 could not
show whether `wake_task->pi_lock` failed as a load-failure or an image-index:

```
[*] WALKGATE arm_id=0 verdict=UNSAFE field=wake_task->pi_lock src=predeposit
    node_prio=000000000000008c lock_root=ffffff880bd50300 lock_owner=0000000000000000
```

## 2. Root cause — the whitelist was built from the HOST signature, not the DEVICE one

### 2.1 The host `fill_gate` parks the wake target in a WIDE image window

`walk_replay_test.cpp`'s `fill_gate` sets `sw_task = kInitTask`
(`0xffffff802a79be80`) and the image region to the WIDE span
`[kImgBase=0xffffff8028000000, kImgEnd=0xffffff8038000000)` (256 MiB). The
wake walk (`wake_up_process`, walk_replay.hpp:302-319) then loads, in order:

- `wake_task->state`     @ `init_task+0x00`  → inside the wide window → image, **ok**
- `wake_task->pi_lock`   @ `init_task+0x9EC` = `0xffffff802a79c86c` → inside the wide window → image, **ok**
- `wake_task->sched_class`@ `init_task+0x18` → inside the wide window → image, **ok**
- `sched_class->enqueue_task` → `sc.prov==ImageVal` → **unsafe:image-indexed** ← the finding

So the host-modeled signature is `{field: sched_class->enqueue_task,
why: image-indexed}` — precisely what the pass7.1 whitelist hard-codes.

### 2.2 The DEVICE gate models the image window as ONE PAGE around init_task

`threads.cpp:802-803`:

```cpp
gin.img_base = init_task & ~static_cast<uintptr_t>(0xFFF);
gin.img_end  = gin.img_base + 0x1000;
```

With `init_task = 0xffffff802a79be80`, the device window is the single page
`[0xffffff802a79b000, 0xffffff802a79c000)`. The wake walk's SECOND load,
`wake_task->pi_lock @ init_task+0x9EC = 0xffffff802a79c86c`, falls OUTSIDE that
page (`0x...c86c ≥ 0x...c000`). `Mem::find` returns null, the address is
kernel-range (`va>>48 != 0`), so the load records **`unsafe:unknown` /
why=`unknown`** and `wake_up_process` returns early at `pi_lock` — it never
reaches `sched_class->enqueue_task`. The trial-71 trace confirms the exact VA:
`wake_task->pi_lock ... va=ffffff802a79c86c` (= `kInitTask + 0x9EC`).

### 2.3 The divergence, stated precisely

| | host `fill_gate` | device gate |
|---|---|---|
| image window | wide `[kImgBase, kImgEnd)` (256 MiB) | one page `[init_task & ~0xFFF, +0x1000)` |
| `pi_lock @ +0x9EC` covered? | yes → image, ok | **no → load failure (unknown)** |
| first wake finding | `sched_class->enqueue_task` / `image-indexed` | **`wake_task->pi_lock` / `unknown`** |
| pass7.1 whitelist | ✅ matches | ❌ misses → veto → stall |

The pass7.1 whitelist was tuned to the HOST-modeled signature. The device
produces a different field AND a different why. A per-signature whitelist is an
OPEN SET problem: the wake continuation can fail at any of its four loads
(`state`, `pi_lock`, `sched_class`, `enqueue_task`) with any why (load-failure
`unknown`, `image-indexed`, `user`), depending on the window width and the
template pointer's page placement. Enumerating signatures is fragile; the fix
must downgrade the PATH, not enumerate its endpoints.

### 2.4 The latent glue defect (found while fixing the above)

Pass 7.1's glue computed `gate_safe = gv.safe` and only forced it `false`
INSIDE the veto branch. So a DOWNGRADED arm (whitelist matched → `veto==false`)
still had `gate_safe == gv.safe == false` and hit the `if (!gate_safe)` ABORT
below — **the downgrade was dead at the glue level**. Trials 70/71 never
exercised it (both vetoed earlier: on `node->prio`, then on
`wake_task->pi_lock`), so the defect stayed hidden. Pass 7.2 fixes it: the
decision IS `gate_safe = !gate_veto`.

## 3. The fix — tag the wake path, downgrade the whole closure

### 3.1 `WalkPhase` tagging at record time (walk_replay.hpp)

A new `enum class WalkPhase : std::uint8_t { Main, WakeContinuation }` tags
every recorded step. `Mem` carries the live `phase` and captures
`unsafe_phase` at the first finding; `Verdict.phase` exposes it. `replay()`
sets `m.phase = WakeContinuation` around the single `wake_up_process(...)` call
(walk_replay.hpp, the `[703]-[704]` wake site) and restores `Main` after. The
closure is therefore EXACTLY the fields recorded inside `wake_up_process`:

```
{ wake_task->state, wake_task->pi_lock, wake_task->sched_class,
  sched_class->enqueue_task }        — ANY why (unknown / image-indexed / user)
```

This mirrors `rtmutex.c:703-704` (`wake_up_process(rt_mutex_top_waiter(lock)->task)`
→ `try_to_wake_up` reads `p->state`, locks `p->pi_lock`, follows
`p->sched_class->enqueue_task`), reachable from the `rt_mutex_enqueue` leftmost
insert / `__rt_mutex_adjust_prio` / `rt_mutex_postunlock` wake.

**Closure boundary:** `top_waiter->task` (walk_replay.hpp:434, the load that
SELECTS which task gets woken) stays `Main` — it is not part of the wake deref
closure, and a failure there means the post-requeue top-waiter state diverged
from expectation, which is genuine evidence, not a template-pointer artifact.

### 3.2 `predeposit_prio_veto` downgrades by path

```cpp
if (!predeposit_prio_baseline(node_prio)) return true;   /* hot  => veto */
if (gv.safe) return false;                              /* clean => proceed */
return gv.phase != WalkPhase::WakeContinuation;         /* non-wake finding stands */
```

The strcmp-whitelist is gone; the downgrade is a single integer compare on the
phase enum. It is robust to WHICH wake load fails and WHY, and to future fields
added inside `wake_up_process` (they are tagged automatically).

### 3.3 Glue fix: the decision IS the decision (threads.cpp)

```cpp
const bool gate_veto = walkreplay::predeposit_prio_veto(gv, gin.node_prio);
gate_safe = !gate_veto;                 /* was: gv.safe, overridden only in the veto branch */
if (gate_veto)
    gate_field = predeposit_prio_baseline(gin.node_prio) ? gv.field : "node->prio";
else
    gate_field = gv.safe ? nullptr : gv.field;   /* proceed: show the downgraded finding */
```

### 3.4 `why=` on the eager WALKGATE line (threads.cpp)

The pre-deposit `WALKGATE` line now prints `why=%s` (from `gv.why`, `-` when
null), so future traces show the full `(field, why)` signature instead of just
the field — closing the trial-71 diagnostic gap (§1.1). The two structural
early-exit lines (`field=chunk`, `field=window`) print `why=-` for a uniform key
set. The post-deposit consumer-gate `WALKGATE` line (a different format, pure
replay, no downgrade) is intentionally unchanged.

### 3.5 Behavior matrix

| prio word | replay verdict | phase | decision | printed field / why |
|---|---|---|---|---|
| baseline (140 / sentinel) | SAFE | — | **proceed** | `-` / `-` |
| baseline | UNSAFE @ wake field | WakeContinuation | **proceed** (whole closure downgraded) | the wake field / its why |
| baseline | UNSAFE @ non-wake field | Main | **veto** | the replay's field / why |
| non-baseline (hot) | anything | — | **veto** (fail closed) | `node->prio` / raw why |

### 3.6 Unchanged from pass 7.1

The `chunk`/`window` structural checks, the baseline-vs-hot prio rule
(`kPredepositTemplatePrio`, `predeposit_prio_baseline`, the `static_assert`
binding it to `kernel::FAKE_WAITER_PRIO`), the replay oracle for every non-wake
layout, the eager durable `WALKGATE … src=predeposit` print, the
`TRIGGER-GUARD ABORT … requeue_skipped=1` + `trial_stage` veto path, the
`RouteStatus{ROUTE_RETRYABLE, step=22, EBUSY}` propagation, the join order, and
the `[CRITICAL-BEGIN]/[CRITICAL-END]` region (still I/O-free;
`plant_canary_test` green). The post-deposit consumer gate stays PURE replay
(no baseline clause, no downgrade) — the strict second line (§5).

## 4. Tests and verification

### 4.1 Test vectors (`src/core/tests/walk_replay_test.cpp`, pass7.2 section)

A `device_shape(prio)` factory reproduces the trial-71 geometry through
`walk_gate`: the wake target `sw_task = kInitTask` parked at the base of a
NARROW image window `[kInitTask, kInitTask+8)` covering `+0x00` (state) ONLY,
so `state` loads as image (ok) and the NEXT wake load (`pi_lock @ +0x9EC`)
falls outside every region → a kernel-range load failure. `sw_left=0` keeps the
`rb_erase` leaf layout off the narrowed window.

| vector | word | shape | replay | phase | rule | expectation |
|---|---|---|---|---|---|---|
| (i) device-shape BASELINE | 140 | narrow window | UNSAFE @ `wake_task->pi_lock` / `unknown` | WakeContinuation | **proceed** | the trial-71 stall regression |
| (ii) device-shape HOT | 200 | narrow window | UNSAFE @ `wake_task->pi_lock` | WakeContinuation | **veto** | hot vetoes regardless of the closure |
| (iii) closure matrix | 140/sentinel/200 | synthetic `Verdict` | — | — | see below | pins the WHOLE closure |

Vector (iii) pins the entire closure at the decision layer, not one member: for
EACH of the four wake fields × EACH why ∈ `{unknown, image-indexed, user}` ×
BOTH baseline words ⇒ **proceed**, and on hot 200 ⇒ **veto** (36 cases); plus
non-wake controls (`entry->prio`, the near-miss `task->pi_lock`,
`top_waiter->task`, `lock->waiters.rb_node`) on a baseline word ⇒ **veto** (8
cases); plus a safe-verdict sanity. Total 44 asserted cases. Vectors (d)(e)(f)
(g) from pass 7.1 stay green UNCHANGED — (g) in particular still proves a
non-wake finding (`entry->prio`) vetoes even on a baseline word.

Host output (tail):

```
predeposit rule (device-shape baseline): replay=UNSAFE field=wake_task->pi_lock why=unknown phase=wake -> proceed (ok)
predeposit rule (device-shape hot): replay=UNSAFE (ok) -> VETO (ok)
closure matrix cases = 44
gate seam calls = 2

ALL WALK-REPLAY CHECKS PASSED
```

### 4.2 Build / lint / disasm gates

- **Host suite: 32/32** built targets pass (same two pre-existing env-broken
  exclusions as every prior pass: `tcp_zerocopy_route_test` — ARM `yield` asm
  under x86 gas; `cpp_link_probe_test` — missing gcc `cc1`). Includes
  `walk_replay_test`, `plant_canary_test` (critical region still I/O-free),
  `pi_race_test`, `select_stack_route_test`, `trigger_guard_test`,
  `route_lifecycle_test`, `target_constants_test`.
- **NDK build** (`make -C src ghostlock`, r30.1): exit 0. The only warnings are
  the two pre-existing `-Wsign-conversion` lines in `tcp_zerocopy_route.cpp`
  (:352/:379 — a file this pass does not touch). **Zero warnings from the
  touched files** under `-Wall -Wextra -Wconversion -Wsign-conversion`. Candidate
  md5 `de5a55d88edc9473bb77bbb99d3b951b`.
- **`lint-tidy`: 3 findings = baseline** (`kernelsnitch/utils.h:152`,
  `backend.cpp:598`, `backend.cpp:661` — all untouched files), **no new
  findings**; nothing reported against `threads.cpp`, `walk_replay.hpp` or the
  test (the `threads.cpp` log lines are note-traces inside a pre-existing
  analyzer warning).
- **`cmp_disasm`** vs a fresh rebuild of `e872ed92` (baseline md5
  `fadbcea7a7026915b86fb885520bbf4c`):
  - `owner_thread` (198), `waiter_thread` (1199), `do_kernel5_fake_lock_route`
    (174): **IDENTICAL (strict)**.
  - `do_one_write` (137): **LAYOUT-SHIFT** — 1 annotated address operand
    differs, instruction shape identical (tool-tolerated, not a failure).
  - `multicast_owner_worker` / `multicast_waiter_worker` MISSING in **both**
    binaries = the known LTO parity (DIAGNOSIS12).
  - `run_main_route_threads` 1088→1070 (**−18**), reviewed hunk-by-hunk
    (difflib over strict-normalized sequences). The genuine change clusters are
    exactly the gate decision: the pass7.1 strcmp-whitelist (`cur[strcmp]=[]`
    vs `base[strcmp]=[547,1028]` — both strcmp calls GONE) is replaced by an
    integer phase compare — `ldrb w9,[sp,#0x118]; cmp w9,#0x1; b.eq` (loading
    the 1-byte `Verdict.phase`, comparing to `WakeContinuation==1`) — plus the
    `gate_safe=!gate_veto` restructuring (`tbz`→`tbnz` inversion). The baseline
    test `cmp x?, #0x8c` (140) and the sentinel `-1` compare are preserved.
    **Machine-order invariant verified**: `replay`=521 < `snprintf`=566 <
    `gl_log`(eager WALKGATE print)=570 < `futex_op`(CMP_REQUEUE_PI)=594 in the
    candidate — the gate still strictly precedes the dangerous syscall (base
    order 527<571<599 preserved). No new syscall, no control-flow change
    outside the gate region.
  - `consumer_thread` 1607→1604 (**−3**), reviewed: pure codegen noise from the
    struct-layout change (register shifts `w20↔w25/w27/w28`, memset
    `str q0`→paired `stp q0,q0` vectorization, adrp relocation deltas). The
    consumer-gate SOURCE (`gv.safe`/`gv.field`, no veto, no `.phase`) is
    untouched; its `replay` call anchor is intact (`cur[replay]=1244`). Semantically
    identical.
  - Conclusion: the attack primitives (`owner`/`waiter`/`do_kernel5`/
    `do_one_write`) are codegen-unchanged or layout-shift-only; the two DIFFs are
    the intended gate-logic change (run_main_route_threads) plus benign
    struct-layout ripple (consumer_thread). Machine order gate→CMP_REQUEUE_PI is
    preserved at the instruction level.
- **Resource-lifetime closure** (AGENTS.md core review): the change adds a
  `WalkPhase` enum, two `Mem` value members (`phase`, `unsafe_phase`), one
  `Verdict` value member (`phase`), and a phase set/reset around the outlined
  `wake_up_process` call — all pure value/register/stack manipulation. No new
  owned object, no new global state, no pointer storage, no allocator/syscall on
  the verdict path. The `skb_buffer` borrow, the `rd` lambda, the veto-return
  path and the waiter→owner→consumer join order are byte-for-byte the pass7.1
  shapes (only the decision expression and the eager-line format changed). PI
  memory and waiter回收 positions untouched; the gate is read-only on the page
  bytes and runs pre-requeue. `sizeof(Mem)`/`sizeof(Verdict)` grow by ≤2 bytes
  (stack-local in `walk_gate`), still allocation-free and I/O-free.
- **Device gate: pending** — no device in this environment. Per project
  convention the pass ships unmarked-supported. The cold-machine gate (fixed CPU
  pair, single route, KernelSU-unloaded clean start) must confirm:
  `WALKGATE … verdict=SAFE … why=… src=predeposit node_prio=000000000000008c`
  lines appear for healthy arms FOLLOWED BY `FUTEXOP … cmp_requeue_pi` (the
  stall is gone), and vetoes (`requeue_skipped=1`) now occur only on genuinely
  hot pages or non-wake layout findings. `KERNEL-PANIC-01` causality still
  requires same-build repro + cold rerun.

## 5. Residual risk

- **ACCEPTED RESIDUAL — a hot node whose prio happens to be 140.** The prio word
  remains the PRIMARY hot-slot detector (baseline = template 140 or sentinel
  `0xFFFFFFFF`; anything else = hot/recycled). Downgrading the wake path on a
  baseline word trades a narrow theoretical residual: a genuinely HOT real node
  whose prio happens to equal 140 (an RT/nice level corresponding to ~nice 20)
  is no longer caught by the prio word ALONE — it would classify as baseline,
  and if its replay finding lands in the wake closure, the arm proceeds. This is
  ACCEPTED because: (a) the observed S9 hot class carried prio **200** (gl68/gl69),
  not 140 — a live kernel rt_mutex waiter landing on exactly our template stamp
  is coincidental, not the norm; (b) the **post-deposit consumer gate remains
  the final check** and stays PURE replay (no baseline clause, no downgrade):
  post-deposit the armed slot carries the sentinel (right insert → no wake →
  SAFE), but a slot recycled to a foreign node is re-judged by the raw replay
  against its actual bytes and any finding aborts the `sched_setattr` fire; (c)
  the closure downgrade is bounded to the four wake fields — every non-wake
  finding (lock/tree/task provenance, `entry->prio`, `top_waiter->task`) still
  vetoes on a baseline word (vector (g)/(iii)).
- **Buffer-only view (unchanged).** There is still no kernel-read primitive
  (DIAGNOSIS14 §5). Baseline membership trusts the deterministic template stamp;
  a kernel-side divergence while the buffer stays intact remains invisible. What
  changed is only WHICH wake findings count as artifacts — the canary/plant
  checks still cover buffer-side recycle evidence, and the replay still vets
  every non-wake field.
- **Single-page image window conservatism.** The device gate models the kernel
  image as one page around `init_task`, so wake loads crossing the page boundary
  fail as `unknown` even though the real kernel maps them. This is the source of
  the trial-71 `pi_lock` signature (§2.2). The closure downgrade makes the gate
  robust to it (downgrade by path, not signature), so the window width no longer
  changes the proceed/veto outcome for baseline words. Widening the window would
  move the finding to `enqueue_task` — still inside the closure, still proceeds.
- **Post-veto deposit execution (observed again in trial 71).** The gate guards
  the requeue only; after a veto the waiter still runs its route and deposits
  under its own fail-closed checks before the park timeout retires it (the 8
  `lock-slot-nonzero` deposit_check lines), and the consumer fire is suppressed
  via `consumer_stop=1`. Bounded, logged, cleaned up by the standard join order
  (DIAGNOSIS15 §5).
- **Retry-budget shift.** Healthy arms now proceed instead of retrying, so
  `predeposit_walkgate_veto` volume should collapse to true-hot events and
  non-wake layout findings; a persistently hot spray region still degrades to
  Retryable retries rather than panics — the intended failure mode, but it
  converts some crashes into slower attempts, so trace volume shifts toward
  `verdict=SAFE … src=predeposit` followed by `cmp_requeue_pi`.