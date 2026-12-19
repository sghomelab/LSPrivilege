# Pass 7.3 — pre-stamp kernel-page hotness gate (armed, dormant pending a reader)

Device evidence: the **trial 72** run on the pass 7.2 head (`3c42ab2e` +
route fix `9ae08120`; kernel 5.10.236-android12-9-00003-gfb24cf99ad97,
SM7475/cupid). Trial 72 is the turning point of the whole gate line: the
**first SAFE verdict ever** issued by the pre-deposit gate (the pass7.2
wake-closure downgrade works — the arm fired), the **first CMP_REQUEUE_PI to
actually run in-kernel** (EDEADLK after 70 ms of chain walking), and then the
**S9 hang-then-panic recurrence**: the owner spun on a poisoned lock and the
device died mid-CHAINSTATE. Root cause is architectural: every gate so far has
judged the node prio from the LOCAL spray buffer, which the payload builder
stamps with our own template word before any gate runs — the word can never
reflect the kernel page's real content. This pass lands the replacement: a
pre-stamp gate that judges the REAL page region via the kernelsnitch window,
with the field-value HOT rule, fail-closed read semantics, an eager durable
`PREGATE` decision line, and skip-to-next-page wiring inside the existing
retry ceiling.

## 1. Finding — trial 72: first SAFE, first fired requeue, S9 again

### 1.1 The numbers (`gl72-trace.log`, session segment 35574-35971)

| metric | value |
|---|---|
| `resolved profile loaded` | `5.10.236-android12-9-00003-gfb24cf99ad97-ab14313284` |
| route geometry | `shift=-2 compact=1` = select_stack — already the active route on this device, no pivot needed |
| `WALKGATE` (segment line 115) | **`arm_id=0 verdict=SAFE field=wake_task->pi_lock why=unknown src=predeposit node_prio=000000000000008c lock_root=ffffff8784bd8300 lock_owner=0000000000000000`** — the FIRST SAFE verdict in gate history (pass7.2 closure downgrade firing; the `why=` token from pass7.2 made this legible) |
| fire | `[route] CMP_REQUEUE_PI ret=-1 errno=35` (EDEADLK) — the kernel's PI walk RAN |
| `requeue_diag` | `elapsed_ms=70 waiter_parked=1 owner_chain_done=0 consumer_inflight=0 pi_blocked_on=1` — 70 ms in-kernel walking the chain, blocked-on set |
| guard | `GUARD arm_id=1 attempt=1 ... requeue_errno=35:PASS ... owner_chain_done=0:REFUTED(ignored) verdict=pass` |
| end state | the run log **stops dead on its final line** — artifact line 35972, file ends mid-line with no trailing newline: `CHAINSTATE attempt=1 ... parked=1 requeue_errno=35 requeue_ret=-1 owner_chain_done=0 consumer_inflight=1 deposit_age_us=58342 walk` — no `STAGE:exit`, nothing recorded after it. Earlier attempts carrying the SAME `deposit_age_us≈58xxx walk` signature went on to print `TRIGGER-GUARD ABORT reason=owner-chain-not-done` or a fresh `STAGE:exploit_start` (same log, lines 17499/17912/18350); trial 72's chainstate line simply ENDS there — process/device death while the PI walk / owner-spin was in flight, the S9 class (rtmutex.c:704 image-index deref, DIAGNOSIS14 §1). A log that stops mid-line instead of exiting cleanly is the hang-then-death spin signature |
| transient reads | earlier sessions of the same run log (lines 57-58, 200-225) show `KernelSnitch mm_struct leak failed` followed by `prepare_kernel_page retry 1/4..4/4` — kernelsnitch-stage work CAN fail transiently; whatever replaces the prio word must be fail-closed |
| page geometry | `page=ffffff8784bd8000 fake_lock=page+0x0 fake_w0=page+0x300 fake_task=page+0x400` (= `base + SKB_DATA_DELTA(-0xe80) + W0_OFF(0x1180)`, consistent with the stamp math) |

Two facts pin the diagnosis:

1. **The pass7.2 gate works.** A baseline-word arm with a wake-path load
   finding proceeded (`SAFE ... why=unknown`) and the requeue genuinely fired —
   the stall era (trials 70/71: 0 requeues) is over.
2. **The prio word lied.** The gate judged `node_prio=0x8c` (= 140 = our own
   template stamp) and proceeded — but the page held a hot structure: the PI
   walk ran 70 ms, blocked (`pi_blocked_on=1`), the owner spun, and the device
   died at the S9 site. "SAFE" was a statement about OUR BUFFER, not about the
   kernel page.

## 2. Root cause — the local-buffer-stamp design flaw

Every gate in the chain reads the node fields from the LOCAL spray buffer:

- `race/threads.cpp:540`: `gin.node_prio = rd(node_off + 0x40);` — `rd` reads
  `heap.skb_buffer` (userspace), at the offset mapping to the kernel node.
- `support/util.cpp:531` (the stamp, which runs BEFORE any gate):
  `put32(p, kernel::W0_OFF + prio_off, kernel::FAKE_WAITER_PRIO);` — the
  payload builder writes its own template word (140) into that very buffer.

So the prio word the gate consumes is **our own stamp in every attempt on
every page**. It cannot reflect the kernel page's real content — it is a
constant of the build, not an observation of the device:

| trial | kernel pages behind the arms | `node_prio` seen | outcome |
|---|---|---|---|
| 70 | 14 distinct `lock_root` pages | constant `0x8c` | 0 SAFE / 14 UNSAFE, all `field=node->prio`; 0 requeues; device survived cleanly (DIAGNOSIS16 §1) |
| 71 | 12 distinct pages | constant `0x8c` (pass7.1's baseline-aware prio rule PASSED it) | 0 SAFE / 12 UNSAFE, uniform `field=wake_task->pi_lock` — the whitelist miss moved the stall one field over; 0 requeues; device survived (DIAGNOSIS17 §1) |
| 72 | page `ffffff8784bd8000` | `0x8c` (= SAFE) | **fired → S9 hang-then-panic** — the page was hot; the word could not know |

Constant across different kernel addresses = proof the word carries zero
device information. **No prio-based check can detect hotness; only a read of
the actual kernel page can.** The collision-discovery window — the moment the
exact slab-page VA becomes known, before `prepare_skb_payload()` stamps and
before `CMP_REQUEUE_PI` — is the only place such a read can sit.

### 2.1 Premise correction: what the kernelsnitch window actually provides

The trial-72 analysis brief framed the collision scan as "already reading real
kernel bytes." The audited reality (recorded here so the next pass does not
re-litigate it) is narrower:

- `kernelsnitch/__measure()` times `FUTEX_WAKE` latency per hash bucket;
  `__mm_candidate_matches()` computes `jhash` buckets over CANDIDATE VAs —
  the side channel leaks **addresses** (the mm_struct pointer), never content.
  DIAGNOSIS6's audit says it verbatim: *"Neither reads content."*
- There are no `pagemap`/`kcore`/`/dev/mem`/`process_vm_*` users anywhere in
  the tree (repo-wide grep, app layer included).
- `tlb_probe` (backend diagnostic) is a store-fault TIMING oracle: mapped vs
  unmapped only — the direct map is fully mapped, so it carries no slab-content
  signal.
- The victim `'M'/'C'` verbs read `/proc/self/comm` and `getuid()` (procfs);
  `perf_find_task` leaks task POINTERS from register samples; HEXMAP dumps the
  LOCAL payload buffer, not the page.

Conclusion: the *window* (timing/hashes that localize the page VA and prove the
mechanism works on-device) is real and proven — trial 72's collision search +
leak succeeded — but a BYTE reader of the page region does not exist yet in
this tree. Pass 7.3 therefore lands the complete gate machinery with an
explicit, link-enforced reader contract, armed but DORMANT (§3.3).

## 3. What pass 7.3 lands

### 3.1 The pure verdict (`race/pregate.hpp`)

`pregate::page_verdict(bytes, len, ranges)` implements the spec rule over
+0x00..+0x48 of the node region (pc@0x00, right@0x08, left@0x10, task@0x30,
lock@0x38, prio@0x40 u32 — mirrors the stamped W0 waiter layout):

**HOT iff ANY clause fires** (clause order pinned: task → prio → lock; first
match names `field`):

1. `task != 0 && in_direct_map(task)` — plausible kernel task pointer;
2. `prio != 0 && prio <= 1000` — plausible live prio (zero and freed-slab
   artifacts like the `0xFFFFFFFF` sentinel stay cold-side);
3. `lock != 0 && in_direct_map(lock)` — lock pointer inside the direct map.

Otherwise **COLD** (freed/never-used slab reads zero everywhere). `bytes==null`
or short length ⇒ **READFAIL** — fail closed at the verdict layer itself.
Range checks mirror `attack::in_direct_map` (strict inequalities) with the
ranges INJECTED by the caller — the module hardcodes nothing; the glue passes
`kernel::DIRECT_MAP_BASE` / `kernel::g_direct_map_end`. Little-endian loads are
assembled explicitly (warning-free, endian-deterministic).

### 3.2 The glue (`support/util.cpp`, `prepare_kernel_page`)

Inserted between the collision-discovery leak (`base = leaked &
~(ORDER3_SIZE-1)`, HEAP log line) and `trial_stage("SPRAY:payload_build_begin")`
— i.e. after the page VA is known, BEFORE the template stamp and long before
`CMP_REQUEUE_PI`:

- node VA computed with the SAME geometry `prepare_skb_payload` uses for
  `fake_w0`: `base + (tcp ? 0 : SKB_DATA_DELTA) + W0_OFF` (trial 72: page+0x300
  ✓).
- One eager durable `PREGATE` line per page decision (stdout + logcat + fsynced
  trace sink, same `pr_info` sink as WALKGATE):

  ```
  PREGATE page=<chunk va> node=<node va> verdict=<COLD|HOT|READFAIL|UNVERIFIED>
          field=<task|prio|lock|read|-> task=<..> prio=<..> lock=<..>
          action=<proceed|skip>
  ```

  (`page=`/`node=` VAs and `field=` are additive tokens beyond the briefed
  format — they are what makes panic↔page-choice correlation possible; see
  §5.)
- A veto (`verified && kind != Cold` — HOT **or** READFAIL) runs the same
  cleanup shape as the other collision-discovery failure returns
  (`snitch.reset()` + kill prepare children + `cleanup_page_prepare_state()`)
  and returns 0, so `prepare_good_kernel_page()` draws a fresh mm leak — and
  therefore a fresh page — within the existing `heap_prepare_max_attempts`
  ceiling (trial 72: `retry 1/4`), then fails the route attempt normally.
  No new loop, no new budget, clean failure without reboot.
- The pass7.2 pre-requeue buffer gate stays untouched as the SECOND line (it
  is cheap and covers buffer-side findings the page gate cannot see).

### 3.3 Dormancy: armed, inert, link-enforced reader contract

This tree has NO kernel-content read primitive (§2.1). Wiring a strict
fail-closed gate to a nonexistent reader would skip EVERY page — the exploit
would never fire again, a hard regression against trial 72 (which at least
fired and produced the evidence above). Therefore:

- `pregate::kPageReaderAvailable = false` (compile-time capability flag).
- `evaluate_node_region()` returns `Decision{verified=false}`; `veto()` is
  false for an unverified decision; the glue logs
  `verdict=UNVERIFIED ... action=proceed` — **trial-72 behavior preserved**,
  while every page decision still records its page/node VA.
- `bool read_node_region(uintptr_t page_va, unsigned char *out) noexcept;` is
  DECLARED but not defined: flipping the flag without providing the definition
  is a LINK ERROR by design. The contract (header comment): copy
  `kNodeRegionBytes` live-kernel bytes at the node VA; return false on any
  read timeout/leak failure → the glue records READFAIL and vetoes (never
  fire on an unverifiable page).
- Offset caveats pinned in the header for whoever flips the flag: profiles
  with `FAKE_WAITER_PRIO_OFF_SPLIT` place prio at 0x44 (not 0x40), and the
  LIVE kernel rt_mutex_waiter layout must be pinned against kernel symbols
  (pahole/DWARF of the exact release) before trusting the fixed offsets.

`UNVERIFIED` is a fourth verdict token beyond the briefed
{COLD, HOT, READFAIL} — a deviation forced by reality and stated here rather
than disguised: printing COLD would claim knowledge the gate does not have;
printing READFAIL+skip would kill the exploit.

### 3.4 Unchanged

The stamp math, reclaim handshake, walk-replay buffer gate (pre-deposit AND
consumer), trigger guard, route geometry, retry ceilings, join order, profile
and wire formats (still v2), `[CRITICAL-BEGIN]/[CRITICAL-END]` region (still
I/O-free; `plant_canary_test` green), and every file under `kernelsnitch/`
(upstream-as-is). The insertion adds no syscalls beyond the log print, no new
globals, no owned resources (Decision/Verdict are stack-local PODs).

## 4. Tests and verification

### 4.1 Host vectors (`src/core/tests/pregate_test.cpp`, registered in NATIVE_HOST_TESTS)

| vector | input | expected | pins |
|---|---|---|---|
| (a) | zeroed page | COLD `-` | freed/never-used slab reads cold |
| (b) | live triple: task=`ffffff802a79be80`, lock=`ffffff8784bd8000` (trial-72 page), prio=140 | HOT `task` | clause order: task first; fields extracted correctly |
| (c) | prio=200 only (the gl68/69 S9 observed word) | HOT `prio` | prio clause independent |
| (d) | direct-map lock only | HOT `lock` | lock clause independent |
| (e) | user-range task + prio=1000 + dm lock | HOT `prio` | prio fires BEFORE lock |
| (f) | 10 boundary cases | per rule | strict `>`/`<` on both range ends; prio inclusive at 1000, cold at 1001/0/sentinel |
| (g1-g3) | deterministic Knuth-LCG noise (user-range words), prio slot ∈ {0, 500}; 0x41 fill | COLD / HOT `prio` / COLD | freed-slab noise resolves BOTH ways per the rule, deterministically (fixed seeds) |
| (h) | our own stale residue (trial-72 fake_task/fake_lock/140) | HOT `task` | a page we previously landed on counts as occupied — skipped by design (§5) |
| (i) | nullptr / short buffer | READFAIL `read` | fail closed at the verdict layer; exact-length boundary reads fine |
| (k) | Decision matrix + seam | dormant→proceed; verified Hot/ReadFail→veto; verified Cold→proceed; `static_assert(!kPageReaderAvailable)` | the glue contract, including "flip together with the reader" |

Static pins: region size 0x48, field offsets, `kMaxLivePrio == 1000`.

Host suite: **34 of 35 registered targets green.** The list is unchanged since
pass 7.2 except `pregate_test` added here (34 registered at head `9ae08120`,
+1 = 35). Progression: pass 7.2 ran 32 of 34 — `tcp_zerocopy_route_test` did
not host-build pre-`9ae08120` and `cpp_link_probe_test` was already excluded;
`9ae08120` made `tcp_zerocopy_route_test` host-buildable again → 33; this pass
adds `pregate_test` → 34. Sole exception: `cpp_link_probe_test` fails to BUILD
in this environment — the host gcc-14 driver cannot exec its `cc1` frontend
(`posix_spawnp: No such file or directory`). Reproduced IDENTICALLY on a
clean-head worktree of `9ae08120`: a pre-existing toolchain gap, untouched by
this pass (neither that TU nor the compiler setup is modified). Green includes
`walk_replay_test`, `plant_canary_test`, `trigger_guard_test`, `pi_race_test`,
`select_stack_route_test`, `route_lifecycle_test`, `target_constants_test` and
the new `pregate_test`.

### 4.2 Build / lint / disasm gates

- **NDK build** (`make -C src ghostlock`, r30.1): exit 0. Only the two
  pre-existing `-Wsign-conversion` warnings in `tcp_zerocopy_route.cpp`
  (:354/:381 — untouched file). Zero warnings from `pregate.hpp`,
  `util.cpp`, `pregate_test.cpp` under
  `-Wall -Wextra -Wconversion -Wsign-conversion`. Candidate md5
  `492b7aebe16b4f1faf3897510439a5eb`; baseline (clean `9ae08120`) md5
  `de5a55d88edc9473bb77bbb99d3b951b`.
- **`lint-tidy`: 3 findings = baseline** (`kernelsnitch/utils.h:152`,
  `backend.cpp:598`, `backend.cpp:661` — all untouched files); zero findings
  against the touched files.
- **`cmp_disasm`** vs the fresh baseline:
  - `owner_thread` (198), `waiter_thread` (1199), `consumer_thread` (1604),
    `run_main_route_threads` (1070), `do_kernel5_fake_lock_route` (174):
    **IDENTICAL (strict)** — the gate insertion does not touch any attack
    worker function.
  - `do_one_write` (`attack_write<MulticastPolicy>`, 137→137): **LAYOUT-SHIFT**
    — reviewed hunk-by-hunk: the ONLY difference is one `adrp x22, 0x50000`
    SYMBOL ANNOTATION shifting (`<write+0x50000>` ↔ `<kExecHandoff+0x68>`)
    from LTO re-layout; instruction shape identical (layout-normalized equal,
    tool-tolerated class).
  - `multicast_owner_worker`/`multicast_waiter_worker` MISSING in **both**
    binaries = the pre-existing LTO parity gap (DIAGNOSIS12), present at the
    baseline itself; not this pass's doing. (The tool's FAIL summary row is
    driven by these two baseline-absent symbols.)
  - **`prepare_kernel_page` (touched, not one of the 8 targets — diffed
    directly):** 2732→2884 instructions (+152 ≈ the PREGATE block). External
    call-sequence comparison: cur = base's 215 calls **+ exactly two new calls
    (`snprintf` + `gl_log` — the PREGATE print)**, inserted after the
    collision-discovery beat group and BEFORE the payload-build `memset`
    cluster; every other call in order (socketpair/setsockopt/fcntl/sendmsg
    pcp+reclaim sends, release closes, kill/waitpid cleanup, SYSCHK exits)
    matches element-for-element. **Machine-order invariant holds: the page
    verdict strictly precedes stamp → reclaim → fire.** The interleaving noise
    inside the early clone/leak loops (same call multiset, reordered pairs) is
    LTO scheduling around the inserted block.
- **Resource-lifetime closure** (AGENTS.md core review): the insertion adds no
  owned object, no global state, no pointer storage; `Decision`/`Verdict` are
  stack-local PODs; the veto cleanup path is a verbatim copy of the established
  failure-return block (snitch reset → prepare-child kills → page-prepare-state
  cleanup → return 0), so success/failure/retry/timeout paths keep their
  existing resource-reclamation positions; PI memory and waiter lifetimes untouched;
  today the branch is compile-time dead (dormant), i.e. ZERO device behavior
  change until a reader lands.
- **Device gate: pending** — no device in this environment. The cold-machine
  gate (fixed CPU pair, single route, KernelSU-unloaded clean start) must
  confirm: one `PREGATE ... verdict=UNVERIFIED ... action=proceed` line per
  attempted page (with page/node VA correlating any later panic), and — once a
  reader exists — HOT/READFAIL skips followed by a COLD proceed before each
  fire. Profile remains unmarked-supported until then.

## 5. Residual risk

- **Panic risk is UNCHANGED until a reader lands.** Explicit statement: this
  pass delivers the detection machinery, the decision-line plumbing and the
  correlation data — the gate is dormant, so trial-72's S9 exposure remains
  exactly as it was. The fix completes when `read_node_region` is implemented
  against pinned kernel-symbol offsets and `kPageReaderAvailable` flips (one
  line + one function; everything downstream is already wired, tested and
  link-enforced).
- **Skip-budget interaction with own residue (vector h).** Once active, a page
  carrying our own previous stamp reads HOT(task) — correct ("occupied") but it
  means re-firing over a stale landing burns retry budget; a future reader pass
  may want slot-rotation-aware region choice (the plant rotates slots per
  attempt; the judged region is the fixed fake_w0 node).
- **Clean failure when no cold page exists.** With a reader active, a boot
  whose collisions all land on HOT/READFAIL pages exhausts
  `heap_prepare_max_attempts` (4 in trial 72's profile) plus the prepare
  timeout and fails the route attempt normally — no reboot, and the per-page
  `PREGATE` lines say exactly why (all HOT / all READFAIL). Accepted per the
  pass brief.
- **Offset-pin danger at flip time.** Mis-pinned node offsets (live-kernel
  layout vs stamped-W0 layout; prio split 0x40/0x44) would systematically
  misjudge: worst direction is false COLD (fire on a hot page — the exact S9
  class this pass exists to stop). The header comment makes pinning against
  kernel symbols a precondition of the flip.
- **UNVERIFIED log noise while dormant.** One extra durable line per attempted
  page (≤ ~150 bytes); bounded by the retry ceiling per attempt, same volume
  class as the existing HEAP/WALKGATE lines.
- **Buffer-only view (unchanged, DIAGNOSIS14 §5/DIAGNOSIS17 §5).** There is
  still no kernel-read primitive BEYOND what a future reader would add; the
  post-deposit consumer gate stays pure replay; baseline membership still
  trusts the deterministic template stamp at the buffer level.
- **KERNEL-PANIC-01 caveat.** Causality still requires same-build repro +
  cold rerun; a single panic never gets attributed to code alone.