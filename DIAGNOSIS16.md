# Pass 7.1 — the pre-deposit gate baseline-vs-hot rule

Device evidence: the **trial 70** run on the pass 7.0 head `0c55f481`
(kernel 5.10.236-android12-9-00003). The pass 7.0 pre-requeue gate works
mechanically — durable verdict lines, `requeue_skipped=1`, clean consumer
exit, device survived the whole run — but it vetoed **every single arm** and
stalled the exploit: 0 SAFE / 14 UNSAFE, all `field=node->prio`, all carrying
the SAME constant `node_prio=0x000000000000008c` across 14 distinct kernel
pages. This pass replaces the raw sentinel-equality clause with a
baseline-aware rule: the payload template's deterministic prio word (140) is
"our plant, not hot"; only a genuinely foreign word vetoes.

## 1. Finding — trial 70: the gate vetoed everything

### 1.1 The numbers (`gl70-trace.log`)

| metric | value |
|---|---|
| `WALKGATE ... src=predeposit verdict=SAFE` | **0** |
| `WALKGATE ... src=predeposit verdict=UNSAFE` | **14** (every one `field=node->prio`) |
| `node_prio` across all 14 | `000000000000008c` (= 140), **constant** |
| distinct `lock_root` pages behind the 14 | **14** (`ffffff87e6938300`, `ffffff87a6690300`, `ffffff88b8710300`, … — a different page each time) |
| `TRIGGER-GUARD ABORT ... src=predeposit requeue_skipped=1` | 14 |
| `STAGE:predeposit_walkgate_veto` | 14 |
| `CMP_REQUEUE_PI` issued | **0** → 0 verified writes → the exploit stalled |
| device end state | survived: `W1…end.exhausted` → `Write 1 failed` → `STAGE:exit`; no panic/BUG/reboot line anywhere |

Two facts pin the diagnosis:

1. **A constant word across 14 distinct pages is a local artifact, not
   kernel data.** A genuinely hot/recycled node (the S9 class of gl68/gl69)
   carries a *varying* prio (200 there). 14 different kernel addresses all
   reading the same `0x8c` means the gate reads a fixed LOCAL value — the
   payload template — not the kernel page.
2. **The pass traded a reboot for a stall.** Pass 7.0 bought device survival
   (DIAGNOSIS15) at the price of vetoing every arm: no requeue ever reached
   the kernel, so no write could ever be verified. A gate that rejects 14/14
   healthy arms is not protection, it is a denial of service on the exploit.

Post-veto lifecycle observed after the first veto (and repeated per retry):
`route_done` → consumer exit → waiter woke at the park timeout →
`STAGE:deposit_begin` + HEXMAP slot dumps → next attempt with a fresh spray —
exactly the DIAGNOSIS15 §5 "post-veto deposit execution" residual, unchanged
by this pass.

## 2. Root cause — the sentinel contract was unsatisfiable at that site

### 2.1 The identity fallback reads the legacy W0 node

`reset()` zeroes `armed_lock_slot`/`armed_lock_node` per route and the deposit
stashes the armed slot pair only *after* the requeue, so at gate time both
read zero and the gate falls back to the legacy fixed pair
(`fake_lock`/`fake_w0`, `threads.cpp:751-760`). The node word the gate reads
is therefore the buffer word at **`fake_w0 + 0x40`** of the spray template —
pre-deposit content, stamped by the spray builder.

### 2.2 What the spray builder actually stamps there (read, not assumed)

`support/util.cpp` fills every ORDER3 chunk of `skb_buffer` before the spray:

- **compact branch** (`util.cpp:504-532`): `put32(p, W0_OFF + prio_off,
  kernel::FAKE_WAITER_PRIO)` where `prio_off =
  profile.waiter_prio_offset(FAKE_WAITER_PRIO_OFF_SPLIT=0x44)`; a flat 5.10
  waiter puts prio at **0x40** (`select_stack_route.cpp:620-627`;
  `select_stack_route_test.cpp:22` pins `compact_prio_word(false, 140) == 140`).
- **non-compact branch** (`util.cpp:533-549`): `put32(p, W0_OFF +
  FAKE_WAITER_PI_TREE_PRIO_OFF, kernel::FAKE_WAITER_PRIO)` with
  `FAKE_WAITER_PI_TREE_PRIO_OFF = 0x40` (`target.h:83`).
- `kernel::FAKE_WAITER_PRIO = 140` (`kernel/constants.hpp:27`).
- The W0 window `{0xf80, 0x11f0}` is **canary-excluded**
  (`payload_builder.cpp` `plant_excluded`: "fops table + cred copy + W0
  waiter"), so nothing else writes those bytes; the upper half (`+0x44`) stays
  zero in the zero-initialized buffer. The full u64 word is therefore
  `0x000000000000008c` — exactly what all 14 trials printed.
- Corroboration in the route source: `select_stack_route.cpp:656-657` —
  "5.10 struct rt_mutex_waiter (source-verified): task@+0x30, lock@+0x38,
  prio@+0x40 (**matches the deposit's 0x8c there**)".

Two numeric coincidences to keep apart from this provenance: `0x8c` also
equals `FAKE_TASK_NORMAL_PRIO_OFF` (`target.h:92`, an unrelated task_struct
offset), and `gin.sw_prio = 140` (`threads.cpp:822`) is the simulator's
stack-waiter model value. Same numbers, different origins — neither is the
template word's source; the spray-builder stamps above are.

### 2.3 Why the clause could never pass pre-deposit

`memory::kRtMutexSentinelPrio` (`0xFFFFFFFF`, `payload_builder.h:97`) is
planted only on the **per-slot nodes** — written at spray-prep time into the
slot area and re-verified at deposit time (`util.cpp:474-502`
`RtMutexWaiterSpec{…, kRtMutexSentinelPrio}`). The gate's fallback identity is
the **W0 legacy node**, whose `+0x40` word is the template's 140 until a
deposit overwrites it — and the gate runs *before* any deposit can. So
`node_prio != sentinel` was true on every attempt by construction: 14/14
vetoes, 0 requeues, stall.

### 2.4 Second-layer finding — the replay ALONE also rejects the template word

Relaxing the clause alone would not have been enough. With the device trigger
model (`task_prio = 120 + PSELECT_CONSUMER_NICE = 139`, `threads.cpp:823`,
`constants.hpp:42`) the enqueue descent (`walk_replay.hpp:264-267`,
mirroring `rt_mutex_enqueue`) compares `139 < 140` → sorts the requeued
waiter **LEFT** of the template node → leftmost insert → `rb_leftmost` moves
onto the live stack waiter → the `rtmutex.c:703-704` wake fires → the model
maps that wake through `sw_task = init_task` (image) →
`sched_class->enqueue_task` image-indexed **UNSAFE**. Trial 70's log could not
show this because the clause overwrote the printed field with `node->prio`,
masking the replay verdict; host vector (d) below pins it explicitly.

On the **live** trigger task the same wake is the ordinary PI propagation
wake (`try_to_wake_up` on the blocked triggering task) — not the S9
dangling/fake-pointer deref class, which needs a HOT node arming leftmost
with a dead/fake `->task`. That distinction is the basis of the scoped
downgrade below: the template word's only replay consequence is downgraded,
by exact signature.

## 3. The fix — baseline-vs-hot rule

New in `race/walk_replay.hpp` (single source of truth, exercised by the host
tests):

- `kPredepositTemplatePrio = 140` — a hermetic local copy of
  `kernel::FAKE_WAITER_PRIO`: `kernel/constants.hpp` pulls `kernel/offset.h`,
  which requires `TARGET_CONFIG_H` that hermetic host TUs do not define (no
  Makefile change). `threads.cpp` carries a `static_assert` binding the two,
  so any divergence fails the build (two-sided consistency, same pattern as
  the route-catalog agreement tests).
- `predeposit_prio_baseline(word)` — `word ∈ {kRtMutexSentinelPrio
  (0xFFFFFFFF), kPredepositTemplatePrio (140)}` ⇒ "our plant, not hot". Both
  words are deterministically produced by our own code: the sentinel by the
  deposit plant, the template prio by the spray builder (§2.2).
- `predeposit_prio_veto(verdict, word)` — the gate decision:

| prio word | replay verdict | decision | printed field |
|---|---|---|---|
| baseline (140 or sentinel) | SAFE | **proceed** | `-` |
| baseline | UNSAFE @ `sched_class->enqueue_task` / `image-indexed` | **proceed** (downgrade: the ordinary PI wake on the live trigger, §2.4) | `-` |
| baseline | any OTHER unsafe finding | **veto** | the replay's field |
| non-baseline (hot) | anything | **veto** (fail closed) | `node->prio` |

Veto power is kept, not deleted:

- A hot word vetoes outright — including **low-prio hot nodes** (e.g. a real
  nice-0 node at prio 120) that the enqueue sort alone would place RIGHT of
  the trigger and the replay would call SAFE: exactly the pass7.0
  empty-slot-contract case, preserved.
- Every replay finding EXCEPT the one provably caused by the template word's
  sort position stands: lock/tree/task provenance faults, `entry->prio` load
  failures, user/unknown derefs — all still veto with their own field
  (host vector (g) pins this).
- The downgrade is triple-pinned: the word must be in the baseline set, the
  finding field must be exactly `sched_class->enqueue_task`, and the why must
  be exactly `image-indexed`. It cannot fire on a hot word or a foreign
  layout.

Unchanged from pass 7.0: the `chunk`/`window` structural checks, the replay
oracle for all other layouts, the eager durable `WALKGATE … src=predeposit`
print (which can now print `verdict=SAFE` on a clean page), the
`TRIGGER-GUARD ABORT … requeue_skipped=1` + `trial_stage` veto path, the
`RouteStatus{ROUTE_RETRYABLE, step=22, EBUSY}` propagation, the join order,
and the `[CRITICAL-BEGIN]/[CRITICAL-END]` region (still I/O-free;
`plant_canary_test` green).

## 4. Tests and verification

### 4.1 Test vectors (`src/core/tests/walk_replay_test.cpp`, pass7.1 section)

Same offset-readback extraction over the S9Store page image (the device `rd`
lambda's pattern) + counting seam lambda over `walk_gate`, at the device
trigger model (`task_prio = 139`):

| vector | word | replay alone | rule | expectation |
|---|---|---|---|---|
| (d) baseline | 140 (`kPredepositTemplatePrio`) | UNSAFE @ `sched_class->enqueue_task` (the §2.4 sort artifact — asserted explicitly) | **proceed** | SAFE arm |
| (e) hot | 200 (the gl68/69 S9 value) | UNSAFE | **veto** | hot => reject |
| (f) sentinel | `0xFFFFFFFF` | SAFE | **proceed** | deposited-slot contract |
| (g) baseline + foreign lock root (user-range) | 140 | UNSAFE @ `entry->prio` | **veto**, replay's field kept | baseline does not disarm the replay |
| (h) seam counter | — | — | — | `gate_calls == 4` |

Host output (tail):

```
predeposit rule (baseline prio=140): replay=UNSAFE field=sched_class->enqueue_task -> proceed (ok)
predeposit rule (hot prio=200): replay=UNSAFE (ok) -> VETO (ok)
predeposit rule (sentinel): replay=SAFE (ok) -> proceed (ok)
predeposit rule (baseline + foreign lock root): replay=UNSAFE (ok) field=entry->prio -> VETO (ok)
gate seam calls = 4

ALL WALK-REPLAY CHECKS PASSED
```

The pass7.0 section's stale "rejects ANY non-sentinel word" comment was
updated to point at the baseline rule; its assertions still hold.

### 4.2 Build/lint/disasm gates

- Host suite: **32/32 built targets pass** (same two pre-existing env-broken
  exclusions as every prior pass: `tcp_zerocopy_route_test` — ARM `yield` asm
  under x86 gas; `cpp_link_probe_test` — missing gcc `cc1`). Includes
  `walk_replay_test`, `plant_canary_test` (critical region still I/O-free),
  `pi_race_test`, `select_stack_route_test`, `trigger_guard_test`,
  `route_lifecycle_test`, `target_constants_test`.
- NDK build (`make -C src ghostlock`, r30.1): exit 0. The only warnings are
  two pre-existing `-Wsign-conversion` lines in `tcp_zerocopy_route.cpp`
  (:352/:379 — a file this pass does not touch; surfaced because the header
  dependency forced a full recompile; identical at baseline `0c55f481`).
  **Zero warnings from the touched files** under
  `-Wall -Wextra -Wconversion -Wsign-conversion`.
- `lint-tidy`: **3 findings = baseline** (`kernelsnitch/utils.h:152`,
  `backend.cpp:598`, `backend.cpp:661` — all untouched files), **no new
  findings**; nothing reported against `threads.cpp`, `walk_replay.hpp` or
  the test (the `threads.cpp:215` lines in the log are note-traces inside a
  pre-existing analyzer warning).
- `cmp_disasm` vs a fresh rebuild of `0c55f481` (baseline md5
  `b5b21a53a79d58212336f5719b804bde`, candidate md5
  `fadbcea7a7026915b86fb885520bbf4c`):
  - `owner_thread` 198, `waiter_thread` 1199, `consumer_thread` 1607,
    `do_kernel5_fake_lock_route` 174, `do_one_write` 137: **IDENTICAL
    (strict)** — the outlined `walkreplay::replay` and every attack primitive
    are codegen-unchanged.
  - `multicast_owner_worker` / `multicast_waiter_worker` MISSING in **both**
    binaries = the known LTO parity (DIAGNOSIS12).
  - `run_main_route_threads` 1068→1088 (+20): reviewed hunk-by-hunk
    (difflib over strict-normalized sequences, 61 hunks). ~55 hunks are pure
    register-allocation/relocation LAYOUT-SHIFT noise (x20↔x25-style shifts,
    adrp page deltas — same verdict class as DIAGNOSIS14 §4). The genuine
    change clusters are exactly the gate decision:
    - hot path (cur 528-563): `bl walkreplay::replay` (idx 527, unchanged) →
      `mov w8,#-1; cmp x20,x8; b.eq` ∥ **`cmp x20,#0x8c`; b.ne** — the
      baseline membership test, constant-folded (the template prio appears as
      the literal immediate `0x8c` next to the sentinel `-1`) →
      `tbz` (gv.safe bit) → `cbz` (field null) → `strcmp@plt` (the
      `sched_class->enqueue_task` signature) → `snprintf`(192-byte gateline) →
      `gl_log` (WALKGATE print) → `tbz w21` (safe flag) → veto-path `gl_log`
      (ABORT) → armed-word `stlr` stores → **`futex_op(w1=0xc)`**
      (CMP_REQUEUE_PI, idx 599).
    - cold clone (cur 1023-1031): compiler-duplicated veto-block tail
      (`ldr [sp,#0xf0]` field → `strcmp@plt` → merge into the decision) —
      same rule, relocated by the scheduler; no new semantics.
    - **Machine-order invariant verified**: every gate instruction precedes
      the `futex_op` CMP_REQUEUE_PI call; the base binary shows the same
      order around its clause (futex at idx 587). The gate still strictly
      precedes the dangerous syscall — Option B's whole point, preserved at
      the instruction level.
- Resource-lifetime closure (AGENTS.md core review): the change adds two
  pure value-type inline predicates and one `constexpr` — no new owned
  object, no new global state, no pointer storage; the `skb_buffer` borrow,
  the `rd` lambda, the veto-return path and the waiter→owner→consumer join
  order are byte-for-byte the pass7.0 shapes (only the decision expression
  changed). PI memory and waiter回收 positions untouched.
- **Device gate: pending** — no device in this environment. Per project
  convention the pass ships unmarked-supported. Cold-machine gate (fixed CPU
  pair, single route, KernelSU-unloaded clean start) must confirm:
  `WALKGATE … verdict=SAFE … src=predeposit node_prio=000000000000008c`
  lines appear for healthy arms **followed by** `FUTEXOP … cmp_requeue_pi`
  (the stall is gone), and vetoes (`requeue_skipped=1`) now occur only on
  genuinely hot pages. `KERNEL-PANIC-01` causality still requires
  same-build repro + cold rerun.

## 5. Residual risk

- **Buffer-only view (unchanged).** There is still no kernel-read primitive
  (DIAGNOSIS14 §5). Baseline membership trusts the deterministic template
  stamp; a kernel-side divergence while the buffer stays intact remains
  invisible — the same constraint pass 7.0 documented. What changed is only
  *which* buffer words count as "ours": the canary/plant checks still cover
  buffer-side recycle evidence, and the replay still vets every other field.
- **Scoped-downgrade risk.** If a future layout change made the wake
  continuation genuinely fatal on a baseline-word page (e.g. the stack waiter
  dying before the wake), the signature downgrade would mask it. Mitigations:
  the downgrade is triple-pinned (§3), and the post-deposit **consumer gate
  stays pure replay** — no baseline clause, no downgrade — because post-deposit
  the armed slot node carries the sentinel and the strict contract is
  satisfiable there. The second line remains strict.
- **Post-veto deposit execution (observed again in trial 70).** The gate
  guards the requeue only; after a veto the waiter still runs its route and
  deposits under its own fail-closed checks before the park timeout retires
  it, and the consumer fire is suppressed via `consumer_stop=1`. Bounded,
  logged, cleaned up by the standard join order (DIAGNOSIS15 §5).
- **Slot prediction.** Deposit-arm stashing makes the armed (sentinel-carrying)
  slot identity available to later gates; there the baseline rule degrades to
  strict sentinel behavior. A slot differing from the gated pair is still
  caught by the deposit plant-check and the consumer gate.
- **Retry-budget shift.** Healthy arms now proceed instead of retrying, so
  `predeposit_walkgate_veto` volume should collapse to true-hot events; a
  persistently hot spray region still degrades to Retryable retries rather
  than panics — the intended failure mode.