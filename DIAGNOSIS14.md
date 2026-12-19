# Pass 6.9 — the on-device walk-replay pre-fire gate

Device evidence: the pass 6.8 **S9** crash — a healthy-looking arm that panicked at
the `enqueue_task` hop. Pass 6.8 head `555955c0`. Kernel 5.10.236-android12-9-00003
(POCO F5 / marble, SM7475, arm64 4K, 39-bit VA). The walk-replay simulator
(`src/core/race/walk_replay.hpp` + `core/tests/walk_replay_test.cpp`, head `24ce8369`)
reproduces the S9 crash from the gl-trace's planted pointers + HEXMAP page bytes, and
this pass wires the SAME replay into the consumer's zero-syscall critical section as a
pre-fire gate.

## 1. Finding — the captured bytes are walk-safe; the armed node is not

The S9 gl-trace HEXMAP covers only the lock header window (buffer 0x2e80 → kernel
0x2000: `{wait_lock=0, root=node, leftmost=0, owner=0}`). The sentinel node (kernel
0x3a00) is **not** in any HEXMAP window, so the simulator loads it from the
route/deposit POINTER LINES — the forbidden trust (H-B). Replaying the captured bytes:

- **Captured node = sentinel prio `0xffffffff`** → `rt_mutex_enqueue` (rtmutex.c:272)
  sorts the requeue RIGHT (`121 < −1` is false) → `rb_leftmost` stays 0 → the [703]
  top-changed test is FALSE → no wake → **SAFE to rtmutex.c:703** (24 steps).
- **REAL armed node prio = 200** → `121 < 200` is true → sorts LEFTMOST → [703]
  top-changed TRUE → `wake_up_process(rt_mutex_top_waiter(lock)->task)`
  (rtmutex.c:704) → `task->sched_class->enqueue_task` — an **image-indexed**
  function-pointer deref → **the pass 6.8 panic**.

The single word that flips SAFE→UNSAFE is `node->prio` (the sentinel node's prio,
node+0x40). The sentinel `0xffffffff` (int32 −1) keeps every positive trigger prio to
the right; a real prio above the trigger's (200 > 121) sends the requeue leftmost and
arms the wake.

## 2. Reproduction (exact host output)

`build/host-test/walk_replay_test`:

```
S9 replay (as captured): SAFE
  verdict=SAFE nsteps=24
  entry->prio                  rtmutex.c:684   va=...3a40 val=ffffffff ok
  lock->owner                  rtmutex.c:697   va=...2018 val=0000000000000000 ok
  lock->waiters.rb_leftmost    rtmutex.c:703   va=...2010 val=0000000000000000 ok

S9 crash-repro (node.prio=200): UNSAFE
  verdict=UNSAFE nsteps=31
  FINDING field=sched_class->enqueue_task va=0 val=0 why=image-indexed src=rtmutex.c:704
  entry->prio                  rtmutex.c:684   va=...3a40 val=00000000000000c8 ok
  lock->waiters.rb_leftmost    rtmutex.c:684   va=...2010 val=...cca00 ok
  top_waiter->task             rtmutex.c:704   va=...cca30 val=ffffff802a79be80 ok
  wake_task->sched_class       rtmutex.c:704   va=...be98 val=0000000000000000 image
  sched_class->enqueue_task    rtmutex.c:704   va=0 val=0 unsafe:image-indexed

gate (node.prio=sentinel): SAFE (fire)
gate (node.prio=200): UNSAFE (abort, ok)
  abort reason = walk-replay-unsafe:sched_class->enqueue_task

ALL WALK-REPLAY CHECKS PASSED
```

## 3. Layering — each guard catches a different class

| guard | where | catches | misses |
|---|---|---|---|
| canary + `rt_mutex_plant_diffs` | re-read | **recycled page** (foreign content in the lock/node/canary windows) | a page byte-identical to the plant whose *layout* is still walk-unsafe |
| **walk-replay gate** (new) | re-read, pre-fire | **unsafe plant layouts** — a node prio that is no longer the sentinel (the S9 class) | a divergent *kernel-side* landing (no kernel-read primitive, §5) |
| freshness (`deposit_age_us ≤ 250 ms`) + `walk_done` | guard | **stale deposit / double exposure** (one armed walk per slot) | a fresh deposit whose bytes are walk-unsafe |

The canary proves the page is OURS (not a recycled foreign slab); the walk-gate proves
the OURS page is WALK-SAFE (the layout the walk will actually follow is safe). They are
complementary: canary-OK + walk-UNSAFE is exactly the S9 class the canary alone cannot
see.

## 4. On-device gate — design, cost, abort string

`threads.cpp` [CRITICAL-BEGIN]…[CRITICAL-END], after the re-read and before
`sched_setattr_raw`: read the ACTUAL deposit words (the lock header at `lock_off`, the
sentinel node at `node_off` — both chunk-relative via the planter's `plant_buf_off`
mapping, now exposed as `rt_mutex_plant_buf_off`), build a `walkreplay::GateIn` from the
planted pointers (`plant_lock` / `plant_node` / `plant_sbase+0x100` /
`slide_init_task()` / the init_task image page) + the trigger prio
(`120 + consumer_nice`), and call `walk_gate()`.

- **Verdict:** `SAFE` → fire. `UNSAFE` → set `walk_abort_field = verdict.field`,
  buffer a `WALKGATE … verdict=UNSAFE field=… src=… node_prio=…` stamp, **skip** the
  `sched_setattr_raw` fire, and abort after [CRITICAL-END] with
  `TRIGGER-GUARD ABORT arm_id=… reason=walk-replay-unsafe:<field>`.
- **Cost:** bounded, allocation-free. `walk_gate` builds a fixed-capacity `Mem`
  (12 regions / 64 steps, all stack) over caller-owned byte buffers; the replay is
  ≤ 2 chain iterations × ≤ 8 rb steps + the wake continuation. No heap, no syscall,
  no log I/O inside the critical section — the stamp is buffered and flushed after
  [CRITICAL-END], mirroring the `trigger_diag`/`PAGELIVE` buffering.
  `plant_canary_test` statically asserts the critical section stays zero-syscall.
- **Abort string:** `walk-replay-unsafe:<field>` where `<field>` is the first unsafe
  deref (e.g. `sched_class->enqueue_task`). The buffered `WALKGATE` line carries
  `node_prio` so one trace shows the exact word that flipped the verdict.

**Verification.** Host suite **32/32 built targets pass** (2 targets do not build in
this sandbox, pre-existing, not failures: `tcp_zerocopy_route_test` — ARM `yield` asm
under x86 gas; `cpp_link_probe_test` — missing gcc `cc1`). NDK build **exit 0**, 0
touched-TU warnings. lint-tidy **3 findings = baseline**, no new findings.
`cmp_disasm` vs `24ce8369`: `consumer_thread` 1315→2252 = **gate growth** (the inlined
`walk_gate`/`replay` machine); the other 5 attack functions = **LAYOUT-SHIFT, identical
counts** (198/1199/718/174/137) = LTO code motion, shape-equal. The reviewed-diff
invariant holds: the attack sequence is unchanged in order — re-read → buffered stamp →
**walk-gate (pure memory)** → `sched_setattr_raw` (the trigger) → [CRITICAL-END] →
flush; the gate is a pre-fire guard that cannot alter the fire or the W1 plant layout.
`plant_canary_test` statically asserts the critical section stays zero-syscall.

## 5. Residual risk (restated)

The gate reads the LOCAL plant template (`heap.skb_buffer` — the only readable buffer);
it cannot read the live kernel-side landing, which is per-4K-page and unverified
(DIAGNOSIS6 §2, no kernel-read primitive). So the gate proves the *template* the walk
will follow is safe, and it now catches the S9 class (a node prio that left the
sentinel) that the canary alone cannot see — but if the kernel-side page diverges from
an intact, walk-safe template, that remains invisible until the walk. The mitigation is
unchanged and now measured: the atomic zero-syscall arm, one walk per slot, the 250 ms
freshness ceiling, the corrected guard, and now the pre-fire walk-replay gate. What this
pass adds is that a walk-unsafe plant is aborted BEFORE the fire with a field-precise,
node_prio-carrying trace (§4) instead of a silent panic.
