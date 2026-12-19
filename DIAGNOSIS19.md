# Pass 7.4 — S9 crash-site: exact walk-path derivation, single-source header/node geometry, replay coherence

Branch `fix/pi-layout-5.10.236`, base `0f22dd45` (pass 7.3 head). Kernel source of
record: `/tmp/glk-src/aosp510/kernel/locking/rtmutex.c` +
`/tmp/glk-src/v510236_rtmutex_common.h` (android12-5.10.236, the device kernel).
Evidence: trial 72 (`gl72-trace.log`, session segment 35574-35971; working copy
`/tmp/gl72-seg.txt`).

Outcome in one paragraph: the stamped fake-rt_mutex tree is COHERENT by
construction — the slot header's `waiters.rb_root.rb_node` points exactly at the
node VA planted for the same slot index (verified byte-wise), and the node's
task word genuinely carries `slide_init_task()`. The prime suspect from the pass
brief (the 0x1d00 stamping-bias class) does not apply: that delta is an identity
mix-up between two coherent geometries, and it was the PREDEPOSIT gate arming the
LEGACY pair while the fatal walk ran on the SLOT pair. With init_task genuinely
planted, the remaining suspects are slide-drift-at-resolution or a deposit
word-mislanding, so this pass lands (1) single-source geometry hardening plus a
fail-closed runtime header/node assert and build-time contracts, (2) an eager
`WAKETASK` durable line so trial 73 decides, and (3) the walk-replay extension
that turns a header/node mismatch into a pre-device finding.

## 1. Trial 72 evidence (all numbers from the trace)

| Fact | Value | Source line |
| --- | --- | --- |
| page base | `ffffff8784bd8000` | route-setup print |
| legacy identities | `fake_lock=+0x0` (bd8000), `fake_w0=+0x300` (bd8300), `fake_task=+0x400` (bd8400) | route-setup print |
| armed lock (mode=slot) | `bda000` = page+0x2000 (slot area base, plant_index 0) | `pselect lock_target mode=slot lock=...` |
| stamped node | `bdba00` = page+0x3A00 (node area base) | RTMXHDR / zerocheck decode |
| WALKGATE verdict | `arm_id=0 verdict=SAFE field=wake_task->pi_lock why=unknown src=predeposit node_prio=0x8c lock_root=bd8300 lock_owner=0` | predeposit gate |
| Phase-A requeue | `CMP_REQUEUE_PI ret=-1 errno=35` (EDEADLK), elapsed 70 ms | requeue_diag |
| deposit task word | `task=ffffff802a79be80` (= `slide_init_task()`), `tree_left/pi_left=ffffff802aa42b90` | deposit word map |
| p0 slide | `delta=0x28000000 slide_logger=ffffff802a791338 bootid_data=ffffff802aa61bbd init_task=ffffff802a79be80 root_tg=ffffff802a993040` | p0 profile print |
| image span | `[ffffff8028000000, ffffff8038000000)` | lock_target print |
| death | mid-CHAINSTATE after deposit (`consumer_inflight=1`); panic site rtmutex.c:704, same spot as gl68/69 | artifact final line 35972 |

Chronology: threads start → `futex_lock_pi`×2 → waiter parks → WALKGATE arms the
LEGACY pair and returns SAFE → CMP_REQUEUE_PI EDEADLK (the walk's own deadlock
detection, rtmutex.c:600-604, exits cleanly — NOT the fatal path) → deposit phase
(HEXMAP decodes slot0 header `{wait_lock=0, rb_node=bdba00, rb_leftmost=0,
owner=0}` + canaries; zerocheck ok `slot=bda000`) → preselect attempt 1/4 compact
→ GUARD arm_id=1 all PASS → CHAINSTATE cut mid-"walk" = death.

## 2. Crash-site decode (rtmutex.c, our kernel)

The requeue walk, with the exact lines that fired:

- rtmutex.c:579 — `[4] lock = waiter->lock`: the futex ints ARE the rt_mutex;
  the walk enters through the locked slot header `bda000`.
- rtmutex.c:585 — `[5] trylock lock->wait_lock` (zeroed qspinlock, acquired).
- rtmutex.c:600-604 — `[6]` EDEADLK exit: `owner == current` deadlock check.
  This is the Phase-A `errno=35` at 70 ms — a CLEAN exit, not the crash.
- rtmutex.c:660 — `[660] prerequeue_top_waiter = rt_mutex_top_waiter(lock)`:
  with the deposited empty leftmost cache (payload_builder.cpp:131-139, the
  pass6.7 contract) this captures NULL.
- rtmutex.c:663 — `[7] rt_mutex_dequeue` descends the header's rb pointers (our
  W1 write happens inside `rb_erase_augmented` case-2).
- rtmutex.c:681-682 — `[7] waiter->prio = task->prio; waiter->deadline = ...`.
- rtmutex.c:684 — `[7] rt_mutex_enqueue`: the requeued pselect STACK-fake waiter
  inserts. Its requeue prio is below the sentinel `0xFFFFFFFF`, so it lands LEFT
  of the planted node and `rb_insert_color_cached` moves `rb_leftmost` onto it.
- rtmutex.c:687-688 — `[8] raw_spin_unlock_irq` + task release.
- rtmutex.c:697 — `[9] if (!rt_mutex_owner(lock))`: TRUE — our fake owner word is
  zero (WALKGATE `lock_owner=0`), so the walk takes the CLEAN-EXIT branch.
- rtmutex.c:703 — `if (prerequeue_top_waiter != rt_mutex_top_waiter(lock))`:
  TRUE (NULL ≠ the new stack-fake top).
- rtmutex.c:704 — `wake_up_process(rt_mutex_top_waiter(lock)->task)`: reads the
  TOP node's `task` field (+0x30 per v510236_rtmutex_common.h:27) and wakes it;
  `try_to_wake_up` then reads `p->state`, `p->pi_lock`, `p->sched_class` and
  dereferences `sched_class->enqueue_task` — the panic site (S9).
- rtmutex.c:710 — `[10]` owner hop: never reached (owner==0 took [9]).

**Byte source of the woken node's task field.** Post-requeue, `top_waiter`
resolves to the inserted pselect STACK-fake waiter (kernel stack frame), NOT the
stamped page node. Its `task` word is deposit residue: the compact fd_set payload
words (`select_stack_route.cpp:685` word map; flat-5.10 branch at :678 plants
`slide_init_task()`). So the kernel followed a pointer our OWN deposit wrote —
the question is whether that pointer resolves to a live `init_task` at wake time.

**Layout contradiction note.** The comment at `select_stack_route.cpp:671` claims
"5.10's flat waiter swaps the 6.1 field order (lock@0x30, task@0x38)". That is
backwards: the authoritative 5.10.236 header (v510236_rtmutex_common.h:27) has
`tree_entry@0x00, pi_tree_entry@0x18, task@0x30, lock@0x38, prio@0x40,
deadline@0x48` (no `list_entry`), which matches the builders
(payload_builder.cpp:149+) and the walk-replay constants — and matches the SAME
comment block's own `words[] {8,"task"},{9,"lock"}`. Comment-only defect; no code
change this pass (noted for the next docs batch).

## 3. Derivation — is lock_root the stamped node VA?

Geometry (single formulas, post-pass they live in ONE authority):

- landing: `buffer_off = page_off + 0xe80` (`SKB_DATA_DELTA = -0xe80`, chunk
  mask 0x7FFF; util.cpp:404-410 keeps the pass6.5 bias-0 fix — the 6.1-tuned
  0xe80 bias that shifted stamps by 0x1d00 is NOT in this layout).
- slot area: page+0x2000..0x3000, 64 × 0x40 —
  `spray_lock_slot(page,s) = page + 0x2000 + 0x40*(s & 63)`.
- node area: page+0x3A00..0x4E00, 64 × 0x50 —
  `rt_mutex_node_va(page,i) = page + 0x3A00 + 0x50*(i & 63)`.

Trial-72 slot 0: header `bda000` (page+0x2000), node `bdba00` (page+0x3A00).
The planter stamps the header's `rb_root.rb_node` with the node VA from the SAME
index formula it plants the node bytes at (util.cpp:475-505 loop; pre-pass it was
two mirrored expressions, now `attack::slot_geometry` — §4). The zerocheck and
the HEXMAP decode verified the deposited header bytes word-for-word:
`{0, bdba00, 0, 0}` + canaries. **Therefore lock_root == stamped node VA for the
slot the walk actually used.**

The brief's prime suspect arithmetic: `bda000 − bd8300 = 0x1d00`. That is NOT a
stamping bias — it is `(slot-area base 0x2000) − (fake_w0 page-off 0x300)`: the
distance between TWO DIFFERENT, EACH-COHERENT identities. The WALKGATE line read
`lock_root=bd8300` because the predeposit gate armed the LEGACY pair
(`fake_lock/fake_w0`): `race->armed_lock_slot/node` are stored only at the END of
build_fdsets (select_stack_route.cpp:648-650), after the predeposit gate runs,
and threads.cpp:751-760 falls back to the legacy pair when the armed fields read
zero. The gate's SAFE verdict therefore covered the legacy geometry — bytes the
mode=slot walk never reads. That blind spot is disclosed in §6 and closed at the
model level by the replay extension (§5).

### 3.1 Slide resolution (anomaly E11 retired)

Apparent anomaly: `init_task(runtime) − slide_logger(runtime) = 0xAB48`, but the
kernel-default constants give `INIT_TASK_OFF − SLIDE_NFULNL_LOGGER_OFF = 0xC020`
(target.h:36,44: 0x0211e280 − 0x02112260). Resolution: the DEVICE PROFILE
overrides both offsets, and the runtime aliases agree with the PROFILE deltas
exactly. `data_alias_checked` (address_space.cpp:130-144) computes
`direct = (kernel_phys_load + (image − KIMAGE_TEXT_BASE) − phys_offset) | P0_PAGE_OFFSET`;
with `delta = phys_load − phys_offset = 0x28000000` (p0 line):

| alias | profile offset | _text_runtime + offset | observed runtime | match |
| --- | --- | --- | --- | --- |
| slide_logger | 0x02791338 | `ffffff8028000000+…` = ffffff802a791338 | ffffff802a791338 | ✓ |
| init_task | 0x0279be80 | ffffff802a79be80 | ffffff802a79be80 | ✓ |
| boot_id data | 0x02A61BBD | ffffff802aa61bbd | ffffff802aa61bbd | ✓ |
| root_task_group | 0x02993040 | ffffff802a993040 | ffffff802a993040 | ✓ |

(all four against the device profile
`5.10.236-android12-9-00014-gb97c62c4e7d1-ab13436420.conf:64-73`; detected
_text_runtime = `ffffff8028000000` = img_base.) The 0xC020 figure compares against
kernel DEFAULT constants, which the profile supersedes via the `symbol_u32`
override path. No slide drift is detectable at this layer: every planted target
resolves consistently over the detected image base. Conclusion: **BRANCH B of the
pass brief applies** — coherent tree, genuinely-planted init_task → ship the
hardening + the eager `WAKETASK` line, and let trial 73 decide between the
remaining suspects (§7).

## 4. What pass 7.4 lands (feat commit)

Behavior-preserving hardening; no attack-primitive ordering changes.

1. **One geometry authority** — `attack/write_guard.hpp`: new `SlotGeometry`
   struct + `slot_geometry(page, slot)` (the {slot_va, node_va} pair) and
   `slot_index(page, slot_va)` (the inverse rotation index). Every consumer now
   derives through these two functions instead of mirrored formulas:
   - planter stamp loop (`support/util.cpp:475-505`): header `rb_root` and node
     plant target from one `slot_geometry` call — they cannot diverge;
   - deposit-path zerocheck/spec (`select_stack_route.cpp:465-466, 533-534`);
   - arming stash (`select_stack_route.cpp:628-629`): `armed_lock_node` is the
     same `slot_geometry(...).node_va` the header points at.
   The legacy page-base header (`util.cpp:466-473`, `{fake_w0, 0}`) is untouched:
   it is a separate identity whose coherence the gate check (§5) also covers
   (root word == fake_w0 == legacy node fallback).
2. **Build-time contracts** — `write_guard.hpp` static_assert family: slot area
   clear of node area, node area fits the payload chunk for every rotation index,
   dirty extents fit their strides. Any constant edit that breaks the geometry
   fails the build.
3. **Runtime header/node assert** — `select_stack_route.cpp:566`
   (`pselect header_node_assert=fail ...`): the last host-side moment before the
   trigger arms re-reads the EXACT 8-byte words the kernel will descend through
   (`rb_root.rb_node`, `rb_leftmost`) from the deposit buffer and compares them
   against the single-source geometry; fail-closed (`return -1`, attempt recycles)
   exactly like the zerocheck pattern above it.
4. **Eager WAKETASK durable line** — `select_stack_route.cpp:639-647`, emitted
   at the arming site BEFORE the trigger arms:
   `WAKETASK va=<lock word> task=<slide_init_task()> slide_delta=<phys_load−phys_offset> node=<stashed node VA>`.
   Since init_task is genuinely planted (§3.1), this is the brief's slide-drift
   suspect branch: trial 73 correlates these inputs against the kernel-side
   outcome at rtmutex.c:704.
5. **Kept**: pass7.3 PREGATE logging (page/node VA per attempt) untouched; wire
   format stays v2; no new globals; `kernelsnitch/` and the v1 converter
   untouched.

## 5. Walk-replay extension (test commit)

`race/walk_replay.hpp`:

- New pure verdict-layer model `requeue_coherence(header_root, stamped_node_va)`
  (+ `RequeueCoherence`): coherent iff the stamped identity is known and the
  header's root word equals it; a zero/unknown stamped identity is NEVER coherent
  (fail closed). Rationale: the load-only memory model cannot see the
  header/node mismatch class — a root pointing at other readable sprayed bytes
  replays clean while the kernel's rtmutex.c:663/[684] tree operations descend
  through bytes that are NOT our plant.
- `walk_gate` upgrade: when the replay itself comes back SAFE but the root word
  mismatches the stamped node, the verdict becomes UNSAFE with
  `field=lock->waiters.rb_node src=rtmutex.c:684 why=header-node-mismatch
  phase=Main`. Only upgrades a clean walk (an unsafe replay keeps its more
  specific finding, e.g. the enqueue-descent load failure). Main phase ⇒
  `predeposit_prio_veto` stands it on ANY prio word (trial-70/71 lesson: non-wake
  findings are never downgraded).
- The [9]/[10] wake depth required by the brief is the pass7.2
  `WalkPhase::WakeContinuation` closure (top_waiter->task load prov,
  `wake_task->state/pi_lock/sched_class`, `sched_class->enqueue_task` as the
  image-indexed terminal deref) — already in the model; the new vectors pin that
  the full depth is REACHED and classified on coherent geometry.

Regression vectors (`tests/walk_replay_test.cpp`, new pass7.4 section):

- (A0) helper matrix: exact identity coherent; off-by-stride root mismatch with
  `why=header-node-mismatch`; zero stamped identity never coherent.
- (A1) **lock_root != stamped-node-offset → UNSAFE**: root = node+0x08 (inside
  the modeled window, so the plain replay would be SAFE) flips to
  `lock->waiters.rb_node/header-node-mismatch/Main`; veto stands on BOTH baseline
  words.
- (B1) **coherent stamped node + Image-prov task → safe-through-[9]**: template
  prio 140 vs trigger prio 139 sorts the requeue LEFT, the rtmutex.c:703-704 wake
  fires on the deposit-residue stack waiter whose task word is init_task (Image);
  the only finding stays inside the WakeContinuation closure and the gate rule
  PROCEEDS.
- (B2) coherent + sentinel word: right insert, no wake, fully SAFE (pass7.0
  contract re-pinned under the coherence regime).

## 6. Disclosed blind spot (why trial 72's gate said SAFE)

The predeposit WALKGATE ran on the LEGACY pair because the armed slot/node fields
are stored at the END of build_fdsets (select_stack_route.cpp:648-650) — after
the gate (threads.cpp:751-760 legacy fallback). Its SAFE verdict covered
`fake_lock/fake_w0` geometry; the fatal walk consumed the SLOT header/node. Both
identities were individually coherent, so no verdict could have caught the real
fault from geometry alone — which is exactly why §3.1's resolution table and the
WAKETASK line exist: the fault class that remains is not visible to any
host-side byte check without a kernel-read primitive.

## 7. Suspects after this pass (ranked, for trial 73)

1. ~~0x1d00 stamping bias~~ — RETIRED (§3): identity mix-up, both geometries
   coherent, deposit bytes verified word-for-word.
2. ~~init_task slide drift at resolution~~ — RETIRED at code level (§3.1): all
   four aliases agree with profile offsets over the detected image base. The
   WAKETASK line still records `task=`/`slide_delta=` so the DEVICE side can
   confirm or reopen this.
3. **Deposit word → stack-field mislanding**: the wake target's task word comes
   from the fd_set deposit payload (:678, :685); if a word lands at the wrong
   stack-field offset, rtmutex.c:704 follows a pointer into nothing. Undetectable
   host-side without a read primitive; WAKETASK + next panic register state
   arbitrates.
4. **Landing miss** (page not reclaimed where assumed): zerocheck covers the
   buffer-side image only; the kernel-page landing itself stays documented-blind
   (DIAGNOSIS11 §2.4 class). PREGATE/page-VA correlation remains the tool.

## 8. What trial 73 must show

1. A `WAKETASK va=... task=... slide_delta=... node=...` line per attempt, BEFORE
   the trigger arms, with `va` = the armed slot lock word and `node` = the
   stashed node VA (same formula as the header root).
2. NO `pselect header_node_assert=fail` line (the geometry contract holds on the
   deposited bytes).
3. If a header/node mismatch ever occurs on-device: a WALKGATE/TRIGGER-GUARD
   abort with `field=lock->waiters.rb_node why=header-node-mismatch` — caught
   pre-fire, attempt recycles.
4. If rtmutex.c:704 panics AGAIN despite 1-3: suspects narrow to §7 items 3-4;
   compare the WAKETASK `task=` against the panic-time wake-target register/trace
   state to decide mislanding vs landing-miss.
5. PREGATE lines unchanged (pass7.3 format) for page/node VA correlation.

## 9. Tests and verification

- Host suite: **34/34** (registered NATIVE_HOST_TESTS minus the documented
  pre-existing `cpp_link_probe_test` gcc-14 `cc1` gap; pass 7.3 §4.1). New vectors
  green; all prior verdicts (S9/S7/crash-repro/pass7.0-7.2 sections) unchanged.
- NDK build: zero new warnings (tolerated baseline: tcp_zerocopy_route.cpp:354/:381).
- clang-tidy: the 3 baseline findings only (kernelsnitch/utils.h:152;
  cve_2026_43499_backend.cpp:598/:661) — no new findings from this pass.
- `tools/cmp_disasm.py` vs the clean-head baseline (`0f22dd45` build, md5
  `492b7ae…`): hunk-reviewed, ordering invariant HOLDS.
  - `consumer_thread` (1604→1500) / `run_main_route_threads` (1070→957) DIFF:
    call-skeleton diff shows the ONLY control-flow change is the inline-seam
    swap `memset@plt + walkreplay::replay(...)` → `walkreplay::walk_gate(...)`
    (LTO moved the inline boundary across the modified walk_gate body; threads.cpp
    itself is UNMODIFIED — the source-level call graph is identical) plus gl_log
    position shifts around the new assert/log blocks. Every syscall-wrapper and
    primitive call sequence (sched_*, futex paths, memcmp, race arms) is
    otherwise identical in ORDER and count. Attack/prereq/postreq machine order
    preserved.
  - LAYOUT-SHIFT owner_thread/waiter_thread/do_kernel5_fake_lock_route/do_one_write:
    shape-identical (layout-normalized equal), annotated-address operands only —
    the tolerated relocation class.
  - multicast workers MISSING in BOTH binaries — documented dead-code elimination.
- Device gate: PENDING (no device in this environment). The profile stays
  unmarked-supported until a cold-machine gate pass archives under
  `docs/analysis/device-gates/`.

## 10. Unchanged

Pass7.3 PREGATE logging; wire/profile format v2; `kernelsnitch/`;
`LegacyProfileConverter.kt` v1 conversion; `[CRITICAL-BEGIN/END]` regions; QEMU
lab (separate track); global-state policy (no new mutable globals — the geometry
helpers are pure functions).