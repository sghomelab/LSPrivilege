# Pass 5 — post-W1 stabilization: write trace, validation, unwind, fail-closed

Kernel: marble `5.10.236-android12-9-00003-gfb24cf99ad97-ab14313284`, branch
`fix/pi-layout-5.10.236` (base `3e928bfa` = pass4 head).

Device evidence driving this pass: the PI route completes clean
(`route done success=1 clean=1/1`, `[+] SELinux permissive` is the last UI
line) and the phone then dies in a **userspace collapse cascade** with no
panic/oops: every freshly spawned process SIGSEGVs at loader init
(`call_constructors` → `sigaction`, PC=0), `netd` aborts on
`pthread_mutex_destroy` of a destroyed mutex, init restart-loops, SELinux
stays permissive. Corruption of state inherited by all processes (zygote
template / shared mappings) or of kernel objects behind service startup.

Hypotheses (in order): **H-A** an unchecked post-flip kernel write trashes
shared memory; **H-B** residual rt_mutex/PI waiter state misroutes the next
system-wide PI op; **H-C** a direct-map-alias target (aliases all physical
RAM incl. user pages) lands on a user-page alias unintentionally.

---

## 1. TRACE — every kernel write and futex/syscall op, route completion → end of run

Scope: `select_stack_route.cpp`, the W1 stage, the `cve_2026_43499_backend.cpp`
post-route path, and the escalation (root_child handoff) stage.

### 1.1 Per-write race tail (after `[route] route_done`, `race/threads.cpp`)

| # | thread | op | target / notes |
|---|---|---|---|
| T1 | waiter | `syscall(SYS_gettid)` | records `waiter_tid` |
| T2 | waiter | `FUTEX_LOCK_PI(&chain_futex)` | entry; blocks owner's T9 |
| T3 | waiter | `FUTEX_WAIT_REQUEUE_PI(&wait_futex → &target_futex)` | parks in-kernel with timeout |
| T4 | waiter | `pselect(...)` + fd restore | parks the deposit (userspace fd_set build first) |
| T5 | waiter | ghost disarm `FUTEX_LOCK_PI(&dummy_pi, expired)` | **multicast only** (`route_needs_ghost_disarm`); forces one slow-path `remove_waiter` so the thread exit cannot leave a walkable dangling ghost |
| T6 | waiter | `FUTEX_UNLOCK_PI(&chain_futex)` | after `route_done=1` |
| T7 | waiter | thread exit | stack freed; select route has **no** ghost disarm — see §3 for why the dangling `pi_blocked_on` is unreachable after join |
| T8 | owner | `FUTEX_LOCK_PI(&target_futex)` | proxy-locks the fake lock word |
| T9 | owner | `FUTEX_LOCK_PI(&chain_futex)` | blocks until T6 |
| T10 | owner | `FUTEX_UNLOCK_PI(&target_futex)` at join-stop | skipped under `GL_KEEP_LOCK`; **owner then exits still holding `chain_futex`** (never unlocked) → dead-owner PI state on the word — the prime H-B residual |
| T11 | consumer | `sched_setattr(waiter_tid, SCHED_BATCH+nice)` ×N | the trigger: walks `waiter->pi_blocked_on` → fake lock → erase (induces §1.2) |
| T12 | main | `FUTEX_CMP_REQUEUE_PI(&wait_futex, 1 → &target_futex)` | EDEADLK is the intended poison |
| T13 | main | `pthread_join` ×3, `request_stop` | all threads dead before `attack_write` returns |

### 1.2 Kernel stores induced by the select walk (the actual writes)

Deposit (`select_stack_build_fdsets`, compact 5.10 layout), VALUE/TARGET pairs:

| store | value | target | class on device |
|---|---|---|---|
| `*(tree_left) := tree_pc` | `fake_right` = sprayed page+0x100 (Zero) or `init_cred` alias (Credential) | `request->target` (W1 selinux / W2 child cred / W3 flags|comm) | sprayed / image → image / struct |
| `*(tree_pc+8) := tree_left` | same pairs | **in-page** `page+0x108` on Zero; `init_cred+8` on W2 Credential (deliberate) | sprayed / image |
| `*(pi_left) := pi_pc`, `*(pi_pc+8) := pi_left` | second tree, same values | same | same |
| in-lock enqueue stores | waiter words | word9 lock slot (`empty_zero_page + 0x40*n`, pass4 span-guarded) | image |
| `wake_up_process(top_waiter->task)` | — | word8 = `slide_init_task()` (image) or `fake_task` (sprayed) | image / sprayed |

W1 semantics: byte0 of `page+0x100` is 0x00 → `selinux_state.enforcing := 0`.
These stores happen **during** the race (T11 triggers), before `route done`.

### 1.3 Post-route backend sequence (`cve_2026_43499_backend.cpp`)

| stage | ops after route returns |
|---|---|
| W1 finish | `timer_mark("PI route done")`; verify = read `/sys/fs/selinux/enforce`; `run_state` w1a/w1b complete |
| W1b | **multicast only**: quarantine socketpair/close churn + one `attack_write` of `heap.base + buffer_size` (Zero) — skipped `constexpr` on select |
| **UNWIND (new)** | see §3 — before any escalation stage proceeds |
| pre-W2 | `attack::slab_drain()` (slab-pressure syscalls) |
| W2 round | rounds>1: `park_retry_child` = `write(pipe,'P')` + `usleep`; `spawn_victim` = fork/clone + perf-event leak of `child_task` |
| VR tag clear | read `/proc/modules`; optional `attack_write`s: `*(child_task+0):=0` (thread_info.flags/tagA), `*(align8(child_task+0x2c)):=0` (tagB) — each a full spray+route+futex cycle |
| W2 cred | `retry_write_stage`: `slab_drain` → `prepare_good_kernel_page` (memfd/socket/skb spray syscalls) → `attack_write` → full race (§1.1+§1.2) → verify child uid → settle `usleep` |
| W3 | leaf-dir probe write at `child_task+task_comm_off`; `*(flags_target):=0`; `*(mode_target):=0` (each via `attack_write`); child fork probe for seccomp; `waitpid` |
| chain | up to `w3_chain_rounds` respawns/parks; `slab_drain` per first attempt |

### 1.4 Escalation stage (`root_child_frontend.cpp` → `handoff_probe.cpp`)

| op | notes |
|---|---|
| `usleep(handoff_pre_dispatch_settle_ms)` | settle before dispatch |
| `write(cmd_pipe, "G")` | starts the rooted child's root script (userspace: ksud late-load + module watch) — no kernel writes of ours |
| `waitpid(WNOHANG)`, fd releases | |
| `handoff_probe_run` | **read-only** polls: `/sys/fs/selinux/enforce`, ksu log file |
| `StageResult::Done` → exit 0 | |

### 1.5 Syscall inventory (state-mutating ops only, post-route)

`futex(FUTEX_LOCK_PI|UNLOCK_PI|WAIT_REQUEUE_PI|CMP_REQUEUE_PI)`,
`sched_setattr` (PI walk trigger), `pselect/select`, `fork/clone`,
`perf_event_open` (leak), `socketpair/sendmsg/setsockopt/close` (spray +
quarantine), `memfd_create` (mm spray), `pipe/write` (victim protocol),
`waitpid`, `dup2/fcntl/close` (route fd juggling), `usleep/clock_gettime`
(pacing), reads of `/sys/fs/selinux/enforce`, `/proc/modules`.

---

## 2. VALIDATE — classification + range check before every write, fail-closed

New pure header `src/core/attack/write_guard.hpp`:

* `WriteTargetProof { base, span }` — an *intended struct region* proof
  (0 span = no proof). For W2/W3/VR the proof is the leaked child task:
  `[child_task - 0x10, child_task + max(known task offsets) + 0x40)` — every
  target these stages build is `child_task +` a compile-time/profile-known
  offset, so coverage is arithmetic, not heuristic.
* `classify_write_target(va, len, img_lo, img_hi, spray_lo, spray_hi,
  map_lo, map_hi, proof)` (header is deliberately kernel-free — the
  direct-map bounds are passed in; see its comment)
  → `{klass, allowed, reason}` with hierarchy:

  1. `va == 0` → `other`, reject (`zero-va`);
  2. sprayed page `[heap.current.base, +SKB_SEND_SIZE)` → `sprayed`, allow;
  3. pass4 detected image span → `image`, allow (same span-guard pattern);
  4. proof covers → allow (this *is* the "provably within the intended
     struct region" clause);
  5. inside the true direct map (`DIRECT_MAP_BASE .. g_direct_map_end`) but
     unproven → `direct-map-alias`, **reject** (`unproven`);
  6. anything else → `other`, **reject** (`out-of-range`).

`ExploitSession::classify_write()` gathers the spans (image span from the
pass4 helper, spray span from `heap.current.base`); the stage sets
`session.write_proof` (w1 `{}`, w2/w3 the child-task region), which the
select deposit reads for the same verdicts the backend applied.

Funnels (all classify **before** any spray/route):

* `retry_write_stage` precheck (replaces the bare `in_direct_map` check) →
  stage abort, single `mode=abort` line, no attempt ever issued;
* `attack_write` (covers W1/W2/W3/VR/W1b) → returns 0 without spraying;
* select deposit: the six address-bearing compact words (`tree_pc`,
  `tree_left`, `pi_pc`, `pi_left`, `task`, `lock`; the 6.6 branch: `task`,
  `lock`) are classified before `pselect_put_waiter_word`; a reject fails
  the route at step 37 — no fd_set is armed, no `pselect`, no walk, no
  kernel store (this is the H-C net for a stale/reclaimed `fake_right`);
* multicast fast-repair activate (direct `run_main_route_threads` caller);
* `GL_SLIDE_SCAN` env-gated diagnostic: arms a whole-direct-map proof for its
  probe routes and restores `{}` on every exit path (scope-exit).

Abort line format (requirement 4), identical at every funnel:

```
<desc> mode=abort va=<hex> class=<class> reason=<short>
```

Known limitation (documented, unchanged from pass4): the image span is
256 MB while the real image is ~50–70 MB, so span admission alone does not
prove non-user physical RAM; the sprayed/struct proofs are exact and the
unproven-direct-map class is what catches H-C's user-page aliases.

## 3. UNWIND — restore PI/futex state before the escalation stage

Placement: `Cve2026_43499Policy::run()` after `w1` returns, before the
W2 chain (the cred escalation stage). If restoration cannot be proven the
stage **skips and reports**: `escalation=skip stage=w2 ...` + `Failed`.

Restorable with certainty (done):

* the three race futex words `wait_futex` / `target_futex` / `chain_futex`
  back to **0** — their pre-exploit state. Each nonzero word (notably
  `chain_futex`, which the owner thread exits holding, T10) is cleared with
  `FUTEX_UNLOCK_PI`, the kernel's own dead-owner fixup path, then re-read;
  a word that will not read 0 (live/recycled owner ⇒ `-EPERM`) means the
  kernel state is not provably self-consistent → skip-and-report.
  `GL_KEEP_LOCK` is overridden (restoration wins) and logged.

Not restorable from userspace — made safe by invariant instead (documented,
no behavior change):

* the **rt_mutex waiter chain** in the lockzero slot: each walk leaves the
  slot's spinlock held with a dead stack node enqueued (comment at
  `select_stack_route.cpp:426`). Safety = *fresh slot per route* with the
  64-slot budget enforced fail-closed (`lockzero_exhausted` fails the
  route); slots are never reused, so no future walk can traverse a dead
  node.
* the waiter's dangling `pi_blocked_on` after select-route exit (no ghost
  disarm on this route): unreachable after `pthread_join` — the owning task
  is gone, the consumer trigger only ever walks the *live* waiter tid of the
  current race, and no other task references the reaped thread. The
  multicast route keeps its explicit ghost disarm (T5), untouched.

## 4. FAIL-CLOSED ABORT + INSTRUMENT

* Every funnel logs the abort line above and never issues the write.
* Every write logs `va=<hex> len=8 class=<class>` key=value (additive):
  the `=== <desc> ===` line in `attack_write` gains `va= len= class=`, the
  deposit logs one `pselect deposit_check name=... va=... len=8 class=...
  mode=allow` line per address word, unwind logs `unwind futex=...
  before= ret= after=`. All pass3/4 keys (`target= mode= leaf= lock=...
  lockzero_used= img_base= img_end= mode=zero|guard|spray ...`) stay intact.
* **logcat mirror**: `pr_*` → `gl_log` previously went only to stdout +
  `/data/local/tmp/gl_trace.log` (UI dies with the hang). `gl_log` now also
  emits via `__android_log_vprint(ANDROID_LOG_INFO, "GhostLock", ...)`
  (Android-only, `-llog` added to NDK `LDFLAGS`), so *every* existing and
  new instrumentation line survives in logcat buffers even if the UI and
  the process die.

## 5. Expected next-boot log shape

```
=== W1: SELinux === target=0x... mode=1 leaf=0 va=ffffff802a42b900 len=8 class=image
pselect deposit_check name=tree_pc va=ffffff80... len=8 class=sprayed mode=allow
pselect deposit_check name=tree_left va=ffffff802a42b900 len=8 class=image mode=allow
... (pi_pc/pi_left/task/lock)
pselect lock_target mode=zero lock=... lockzero_used=1 img_base=... img_end=...
[route] route_done status=0 clean=1/1 ...
unwind futex=wait_futex before=0 ...
unwind futex=target_futex before=0 ...
unwind futex=chain_futex before=<tid> ret=0 errno=0 after=0
... W2/W3 writes, each with va/len/class ...
```

A rejection instead reads
`<desc> mode=abort va=... class=direct-map-alias reason=unproven` and the
stage stops without issuing the write; an unwind failure reads
`escalation=skip stage=w2 mode=abort reason=futex-unwind-failed`.

## 6. Verification evidence

Host tests (`build/host-test/*_test` run from `src/`): **24/24 pass**. Two
pre-existing non-building x86 binaries, unchanged from pass4:
`tcp_zerocopy_route_test` (aarch64 `yield` inline asm at
`tcp_zerocopy_route.cpp:47` does not assemble on x86) and
`cpp_link_probe_test` (sandbox toolchain lacks `cc1` for the C compiler).

NDK arm64 build (`make -C src ghostlock`, `ANDROID_NDK_HOME=ondk-r30.1`):
**exit 0, zero warnings in all touched TUs** (`write_guard.hpp`,
`exploit_session.*`, `cve_2026_43499_backend.cpp`, `select_stack_route.cpp`,
`multicast_waiter_route.cpp`, `util.cpp`). The only build warnings are the 2
pre-existing `tcp_zerocopy_route.cpp` sign-conversions (:352/:379). The
`-llog` link resolves; the logcat mirror is present in the binary (tag
`GhostLock`).

`make -C src lint-tidy`: **3 findings = pass4 baseline** (no new findings):
`kernelsnitch/utils.h:152` (unchanged), `backend.cpp:472→:564` and
`backend.cpp:526→:627` (same two findings, line-shifted by the pass5
insertions above them).

Host data-flow harness (`host_attack_dataflow-test`): **pre-existing
non-building on x86** — unguarded aarch64 asm in
`slide_prefetch_once` (`backend.cpp`, present at pass4 too) does not assemble.
Not part of the 24-test gate. The WIP's new host-link dependencies are wired
and syntax-checked anyway: `FUTEX_UNLOCK_PI` added to the host
`linux/futex.h` shim, `futex_op` stub added to `support_stub.cpp`
(both compile clean with the harness flags).

`cmp_disasm` vs a fresh build of `3e928bfa` (pass4 head, worktree, same
strip/flags):

```
LAYOUT-SHIFT owner_thread: 74 instructions, 1 annotated address operands differ
LAYOUT-SHIFT waiter_thread: 1129 instructions, 10 annotated address operands differ
LAYOUT-SHIFT consumer_thread: 346 instructions, 9 annotated address operands differ
LAYOUT-SHIFT run_main_route_threads: 561 instructions, 7 annotated address operands differ
LAYOUT-SHIFT do_kernel5_fake_lock_route: 174 instructions, 4 annotated address operands differ
SHAPE-DIFF do_one_write (137 instructions)
MISSING multicast_owner_worker: base=False cur=False
MISSING multicast_waiter_worker: base=False cur=False
```

All LAYOUT-SHIFTs: instruction shape identical, only symbol/address operands
differ — the usual LTO data-layout shifts (g_exploit_session growth moves
following .bss symbols). Multicast workers missing in **both** builds = parity
(LTO-internalized, same as pass4).

`do_one_write` (= `attack_write<SelectPolicy>`, the gate's tracked symbol)
SHAPE-DIFF — reviewed line by line (137 = 137 instructions, 118 normalized
differences), fully explained by the intended pass5 change:

* head: `classify_write` (inline span/proof arithmetic, no side effects)
  inlined in, the `=== <desc> ===` line rebuilt with the additive
  `va=/len=/class=` keys, and the fail-closed `tbz verdict.allowed →
  pr_warning(mode=abort) + return 0` replacing the old `in_direct_map` abort;
* tail: **unchanged in content and order** —
  `prepare_good_kernel_page` → store `heap.current.base` → cbz-fail →
  timing log → `fflush`/`fsync` → `run_main_route_threads` → status return;
* every `g_exploit_session`-relative access recomputes to the same member
  offset (`heap.current.base` = session+0x460 in both); the one +0x10 delta
  is the `exploit_t0()::t0` function-local static sitting right after
  `g_exploit_session` in .bss, pushed by `write_proof` (base session size
  0x668 → cur 0x678). No member offsets moved (write_proof is the last
  struct member).

No attack-code vs preparation/recovery ordering change; no write-path
semantic change beyond classify → log → fail-closed, which is the pass5
design itself. Gate satisfied by reviewed/annotated difference.

## 7. Commits

(branch `fix/pi-layout-5.10.236`, on top of pass4 head `3e928bfa`)

* `a64cbc19` — docs: pass5 trace (this document, §1–§5)
* `6f6cee45` — wip checkpoint: write guard + unwind + instrumentation
  (§2–§4 implementation: `write_guard.hpp`, session
  `classify_write`/`write_proof`, backend funnels + W2/W3 region proofs +
  W3 upfront validation + `unwind_pi_state` before the escalation stage,
  select deposit checks, multicast fast-repair check, `gl_log` logcat
  mirror + Makefile `-llog`, host shim/stub wiring)
* `6291637e` — fix(attack): explicit `GL_KEEP_LOCK` override line in the
  unwind log
* `cd8c4eb7` — docs: §6 verification evidence + `cmp_disasm` review
* this commit — §8 core-attack-code review record + stage-flow diagram

## 8. Core attack code review record (AGENTS.md 核心攻击代码审查)

Pass5 touches core attack code (route deposit prep, the `attack_write` exec
funnel, and a new cleanup boundary on the exec path), so the full review
applies. Scope: the touched code and its resource-lifetime closure only.

### 8.1 Core-code marking

| class | function | prep / lifetime / recovery code touched |
|---|---|---|
| exec funnel | `attack_write<M>` (cmp symbol `do_one_write`) | classify → log → abort head; `prepare_good_kernel_page` → route → status tail (order preserved) |
| route deposit prep | `select_stack_build_fdsets` | 8 `check_deposit_word` calls inserted before the deposit loop; loop/body untouched |
| cleanup boundary | `unwind_pi_state` (new) + its 4 call sites in `run<M>` | futex-word restore between W1 completion and W2 |
| stage proofs | `victim_task_region`, `w3` upfront check, `slide_scan` scope-exit | arm/clear `session.write_proof`; no resource lifecycle |
| fast-repair bypass | `MulticastPolicy::w2_fast_repair_activate` | classify before direct route fire |

### 8.2 Ownership & lifecycle trace (Rust-style)

| object | created / acquired | owner | borrowers | access window | termination | releaser |
|---|---|---|---|---|---|---|
| `session.write_proof` | value member of `g_exploit_session` (appended last) | session (process lifetime) | backend stages write it; `classify_write`, select deposit read it | set at stage entry, read only during that stage's writes/deposit (single writer per route) | process end | none (trivially copyable value) |
| `race.{wait,target,chain}_futex` | `PiRace` fields in session | session (shared with race workers) | owner/waiter/consumer threads (writers, pre-join); `unwind_pi_state` (sole post-join accessor) | race start → `pthread_join` of all three workers | **unwound to 0 before escalation**; else escalation skip-and-report | `unwind_pi_state` via kernel `FUTEX_UNLOCK_PI` fixup |
| deposit words / `FdSet`s | `SelectStackRoute` members | route instance | waiter thread (`pselect`), kernel walk (reads) | `execute()` deposit → route end | existing `disarm`/`destroy` protocol, **unchanged** | route |
| lockzero slot | fresh `empty_zero_page` alias slot per route (0x40 stride) | kernel image page (borrowed target) | PI walk (kernel writes) | one route invocation | never reused (fresh-slot invariant; budget fail-closed) | n/a |
| sprayed page `heap.current.base` | `prepare_good_kernel_page` | session heap context | payload stamps, `fake_*` fields, walk nodes | prepare → end of write attempt | existing `discard_prebuilt_page`, unchanged | support |
| `child_task` region (proof) | derived from the perf-leak value | borrowed kernel address (victim `task_struct`, owned by kernel) | W2/W3/VR write-target construction | `spawn_victim` leak → chain-round end | child retirement (`kill`/`waitpid`, existing) | VictimContext |
| `WriteTargetVerdict` | stack local per funnel | its frame | caller only | call duration | return | none (value) |

Ownership kinds: `write_proof`/`verdict` = owned values; futex words = **shared**
(session + workers, single post-join accessor); deposit/fd_set = owned by route,
**borrowed** by the waiter thread and the kernel walk; lockzero slot / child task
= **borrowed** kernel addresses (never freed by us); `parked_victim` transfers
child ownership at handoff (`release_child`), untouched by pass5. No transfer
patterns changed; appended `write_proof` is the last member, so no prior
field's layout or lifetime moved (§6 offset proof).

### 8.3 UAF check

Pass5 allocates nothing and frees nothing: all new state is a value member or
stack locals; every new code path is pure reads + logging + one futex syscall
in `unwind_pi_state`. Kernel-side dangling references are the *pre-existing*
deliberate primitives (walked stack waiter node parked in the never-reused
lockzero slot; dead-owner PI state on `chain_futex` from the owner thread's
exit) — pass5 *narrows* both: the futex residue is cleared before escalation
(§3), the slot non-reuse invariant is documented and its budget enforced.
The exploit-primitive exception is not extended to any auxiliary object,
buffer, mapping or sync resource — none of those lifetimes changed.

### 8.4 Termination points & cleanup order

* Existing boundaries unchanged: `prepare_good_kernel_page` →
  `discard_prebuilt_page`; `spawn_victim` → `kill`/`waitpid`; route
  `execute` → `disarm` → `destroy`; quarantine sockets released after W1b
  repair (multicast). Verified identical in source and in the
  `do_one_write` disasm tail (§6).
* New boundary: `unwind_pi_state` runs **after every race participant is
  joined** (threads.cpp join/stop is unchanged and precedes `attack_write`'s
  return) and **before the first stage that escalates** (W2). Disasm: at all
  4 `run<M>` instantiation sites the call sits between W1 completion
  (`timer_mark`/verify) and `attack::slab_drain`/`spawn_victim` (§8.5).
* Path coverage: `w1` → Continue = the only path reaching escalation; the
  unwind gate runs there unconditionally. `w1` → Failed/Done returns without
  any later manipulation — the words may stay nonzero, but nothing consumes
  them and the process is terminating (kernel `futex_exit_release` owns the
  residue); escalation is never started on unproven state in any path.
  Chain-round retries re-run the race and re-dirty the words **after** the
  gate by design: the pass5 guarantee is the pre-escalation state, per spec.
* Historical panic guard (AGENTS.md: PI-memory reclaim regressions): pass5
  removes no reclaim call and moves none; `discard_prebuilt_page` and the
  route destroy paths byte-identical in the funnels reviewed.

### 8.5 Disassembly order verification (beyond the 8-function gate)

Baseline = fresh `3e928bfa` build (same toolchain, same strip); see §6 for the
`cmp_disasm` verdict. Additional order checks on the prep/recovery code:

* `select_stack_build_fdsets`: a standalone symbol in **both** builds
  (794 insns cur) — the deposit was never part of `waiter_thread`'s inlined
  body in either build, which is why that function is shape-identical
  (LAYOUT-SHIFT only). Its call sequence shows exactly 8
  `classify_write` calls (6 = the 5.10 branch's tree×2/pi×2/task/lock words,
  2 = the 6.6 branch's task/lock), each followed by its `mode=allow/reject`
  `gl_log`; the checks sit before the inlined deposit stores, and a reject
  returns `-1` before any store (source control flow at the `if (bad) return
  -1;` cut). The `pselect_put_waiter_word` loop and word table are untouched
  (deposit order preserved).
* `unwind_pi_state` (136 insns, new): called at 4 sites (one per `run<M>`
  instantiation path — Multicast ×2, Select, Tcp); each site reads
  `W1 finish (timer_mark/verify/gl_log) → bl unwind_pi_state →
  attack::slab_drain → spawn_victim` — the designed W1→unwind→W2 order in
  machine code.
* `attack_write<M>`: §6 (tail `prepare → route → status` order preserved).
* `w2_fast_repair_activate`: classify → abort-or-log → `run_main_route_threads`
  (the bypass caller now funnels through the same verdict before the direct
  route fire).

Invariant satisfied: attack code and its preparation/recovery keep their
relative order; the only insertion points are the designed fail-closed cut
(before deposit/route) and the designed cleanup boundary (W1→W2).

### 8.6 Stage-flow diagram (L-level: state + cleanup boundary)

> Superseded by the authoritative diagram in `DIAGNOSIS5.md` §6.6
> (pass6 adds the zero-page hard-reject class and the owner `chain_futex`
> release to this flow).

```mermaid
flowchart TD
    subgraph stages [backend run<M> stage sequence]
        setup[run_setup] --> w1["w1: SELinux route + W1b repair"]
        w1 --> gate{"unwind_pi_state:<br/>wait/target/chain futex == 0?"}
        gate -->|restored| drain[attack::slab_drain]
        gate -->|"word stuck (live owner)"| skip["escalation=skip stage=w2<br/>mode=abort reason=futex-unwind-failed<br/>return Failed"]
        drain --> w2["w2 chain: spawn → VR tag clear → cred write → verify"]
        w2 --> w3["w3: flags/mode writes + seccomp probe"]
        w3 --> handoff[frontend root_child handoff]
    end

    subgraph funnels [every kernel write passes a fail-closed funnel]
        st["stage target build<br/>(child_task + known offset)"] --> pre{"retry_write_stage<br/>classify"}
        pre -->|abort| stop["mode=abort va= class= reason=<br/>no write issued"]
        pre -->|allow| aw{"attack_write<br/>classify + va/len/class log"}
        aw -->|abort| stop
        aw -->|allow| dep{"select deposit:<br/>8 word checks"}
        dep -->|reject| fail37["route fail(37):<br/>no fd_set, no pselect, no walk"]
        dep -->|allow| race["PI race → induced stores"]
    end

    w1 -.-> st
    w2 -.-> st
    w3 -.-> st
```


