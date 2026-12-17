# Pass 6.4 — guard predicate correction + spray-phase sub-stage audit

## 1. The pass6.3 run: what worked and the one design flaw

Verified live: the R1 fd shield (logging continued past `route_setup_done`
through `preselect_enter`/SYSPOST/`post-select`/`preselect_return` — the
pass6.2 blindspot is closed on device) and the R2 SYSPOST audit
(`sendmsg_pcp/reclaim`, `futex_lock_pi ret=0`, `futex_cmp_requeue_pi ret=-1
errno=35`, `pselect ret=0`).

**Guard false-positive (R3 design flaw):** attempt 1's chain was HEALTHY by
every historical signature — `parked=1`, `requeue_errno=35`, and the target
word at trigger IDENTICAL between the enter FUTEXSNAP and the CHAINSTATE —
yet the guard aborted with `reason=target-word-changed`, because the word
differed from the value captured **at arming time**. The futex word
legitimately mutates during PI chain processing: that mutation IS the
mechanism the exploit drives. Bit-identity against an arm-time snapshot
therefore aborts **every** trigger, healthy or not. Cost measured on device:
zero route completions (vs 4+ in pass6.2 without the guard). The guard saved
the phone and blocked the mission at the same time.

**Death moved to attempt 2's spray phase:** the last line ever written was
`[spray] mm spray + kernelsnitch ready (cpu=8) +346ms`, immediately before
the clone/memfd/reap clusters and the futex-collision search. No `SIGNAL recv`
line (no caught userspace fatal signal). Reboot-vs-process-kill was
unresolvable with the owner offline — hence R2 (sub-step audit) and R3
(parent-side exit record) in this pass.

## 2. Corrected guard predicate (R1)

| precondition | pass6.3 | pass6.4 | rationale |
|---|---|---|---|
| waiter parked (`waiter_waiting`, !`route_done`) | abort `not-parked` | **kept** | firing into a finished/unarmed route is never useful |
| last `CMP_REQUEUE_PI` errno == **35** | abort `requeue-not-armed` | **kept** | 35 is the armed-chain signature (EDEADLK poison; "EAGAIN (errno 35)" in the owner brief). EBADF(9) and anything else abort |
| target/chain word == arm-time snapshot | abort `target/chain-word-changed` | **REMOVED — forensic only** | the word legitimately mutates during chain processing; identity was a false-positive machine (§1) |
| structural word validity (optional) | — | **not implemented** | a PI futex word is tid+flags, not an address — the deposit-phase class validators cannot apply without re-creating the same false-positive class. Documented, deliberately omitted |

Drift stays visible without blocking: CHAINSTATE now carries both views —

```
CHAINSTATE attempt=<n> wait=<w> target=<cur> chain=<cur> cur_target=<cur>
           cur_chain=<cur> expect_target=<arm> expect_chain=<arm>
           parked=<0|1> requeue_errno=<n> requeue_ret=<n>
           owner_chain_done=<0|1> consumer_inflight=<0|1>
           guard=<pass|bypass|abort:reason>
```

(`target=/chain=` keep their pass6.3 meaning — current words; `cur_*` is the
explicit spelling the spec asked for; `expect_*` is the arm-time snapshot.)
The line body is a pure formatter (`trigger_chainstate_line`) so the contract
is host-tested. `GL_TRIGGER_GUARD=0` bypass and its startup line unchanged.

## 3. Spray-phase line-order contract (R2)

Sub-stage banners (durable, `STAGE:SPRAY:*` + detail lines) now cover the
whole phase in order:

```
STAGE:spray_begin
SYSCALL enter tag=snitch_setup / SYSPOST tag=snitch_setup   (futex-hash mmap
    + probe-table setup live inside the upstream kernelsnitch constructor -
    audited at call-site granularity, upstream code untouched)
STAGE:SPRAY:mmspray_ready            <- pass6.3's death point was HERE
STAGE:SPRAY:clones_begin -> SPRAY:clones_end pre= leak=1 post=
STAGE:SPRAY:memfds_begin -> SPRAY:memfds_end pre= leak=1 post=
STAGE:SPRAY:reap_begin   -> SPRAY:reap_end n=
STAGE:SPRAY:collision_search_begin
    SPRAY:collision_search_progress pct=25/50/75/100 candidates=cur/total
    [spray] finding futex collisions / still finding ...   (2s beats)
STAGE:SPRAY:collision_search_end
STAGE:SPRAY:mm_leak_begin -> [spray] mm_struct leaked=... -> STAGE:SPRAY:mm_leak_end
STAGE:SPRAY:payload_build_begin -> STAGE:SPRAY:payload_build_end
STAGE:SPRAY:reclaim_setup_begin -> STAGE:SPRAY:reclaim_setup_end
SENDMSG enter tag=sendmsg_pcp ... / SYSPOST tag=sendmsg_pcp   (pass6.3 pair)
STAGE:SPRAY:release_begin -> STAGE:SPRAY:release_end   (pin + memfd closes)
STAGE:SPRAY:reclaim_sends_begin
    SENDMSG enter/SYSPOST tag=sendmsg_reclaim idx=0..N       (pass6.3 pairs)
STAGE:SPRAY:reclaim_sends_end
[spray] payload ready -> STAGE:spray_ready
```

**Contract:** every dangerous syscall keeps its ENTER/POST pair (sendmsg pcp
+ reclaim per-index, all durable via gl_log's O_SYNC sink — verified both
directions present). Between consecutive durable lines there is **at most
one syscall, except inside the count-loops** (clone/memfd/reap clusters),
where the gap is bracketed by `*_begin`/`*_end` with counts. That exception
is deliberate: per-iteration durable writes would perturb the slab spray
they exist to observe (the spray's whole mechanism is page-cache/SLUB
rhythm). A death inside a loop therefore localizes to that loop's syscall
stream, not to a single iteration — acceptable at the observed frequencies.

## 4. Death-zone map (attempt-2 spray)

| next-to-last line seen | implicates |
|---|---|
| `STAGE:SPRAY:mmspray_ready` (nothing after) | the clone/memfd/reap cluster entry — clone stream or the `snitch_setup` SYSPOST gap |
| `SPRAY:clones_end` | memfd cluster (`open_memfd` loop) |
| `SPRAY:memfds_end` | reap cluster (`kill_child`/`waitpid`) |
| `SPRAY:reap_end` / `STAGE:SPRAY:collision_search_begin` | the collision-search wait (child probe loop) |
| `SPRAY:collision_search_progress pct=X` | the search stalled/failed between X% and the next milestone |
| `STAGE:SPRAY:collision_search_end` | `snitch.scan()` entry (the mm-leak bruteforce) |
| `STAGE:SPRAY:mm_leak_begin` | inside the leak pass (kernelsnitch scan) |
| `STAGE:SPRAY:mm_leak_end` | payload build (`prepare_skb_payload`) |
| `STAGE:SPRAY:payload_build_end` | reclaim setup (socketpair/setsockopt/fcntl) |
| `STAGE:SPRAY:reclaim_setup_end` | the pcp sendmsg (its own ENTER line should be next) |
| `SYSPOST tag=sendmsg_pcp` | the release cluster (pin + memfd closes) |
| `STAGE:SPRAY:release_end` | the reclaim send loop (ENTER `tag=sendmsg_reclaim` should follow) |
| `SYSPOST tag=sendmsg_reclaim idx=k` | the loop's next send or `payload ready` bookkeeping |

## 5. Parent-side exit record (R3) and how to read it

`GhostlockUserService.kt` now appends (fsync'd) to
`/data/local/tmp/ghostlock-app/.ghostlock_native.log` after `waitFor()`:

```
PROC_EXIT pid=<pid> status=<exited:N|signaled:S> duration_ms=<ms>
```

* `status` follows the UNIX convention Java's `waitFor` returns (signal kill
  ⇒ `128+sig`: 137=SIGKILL, 139=SIGSEGV, 143=SIGTERM).
* **`PROC_EXIT` present + `SIGNAL recv` in trial.log** = userspace kill (the
  in-process recorder fired first).
* **`PROC_EXIT` present + `status=signaled:9` and no `SIGNAL recv`** = SIGKILL
  from lmkd/MIUI killer/shizuku (uncatchable in-process — this line is the
  only record).
* **`PROC_EXIT` ABSENT** = the parent never observed an exit ⇒ the phone
  rebooted (kernel death); the child log's last line (per the §4 map) then
  localizes the kernel-side step. Owner pulls `boot.reason` the next day to
  confirm.

## 6. Capacity (R4)

The cap stays **8 MB**. Observed usage ~50 KB/run at pass6.2 density; the
pass6.3/6.4 audit density is ~2-4× that (SYSPOST/SPRAY banners) — still
≤ ~200 KB/run, i.e. **>40× headroom** before `LOG_TRUNCATED`. Marker
semantics unchanged.

## 7. Gates

* Host suite **28/28** including the updated guard vectors: the key new one —
  **healthy mutated-word state PASSES** (incl. zeroed words vs nonzero arming
  snapshots) — plus EBADF/not-parked still abort, bypass semantics, and the
  CHAINSTATE format asserting `expect_*`/`cur_*` together with every
  pass6.3 key.
* NDK arm64: exit 0, zero warnings in touched TUs.
* `lint-tidy`: **3 findings = baseline** (`utils.h:152`, `backend.cpp:598`,
  `backend.cpp:661`).
* `cmp_disasm` vs `a7b85b5a`: 5 LAYOUT-SHIFT (shape-equal) + 1 DIFF
  (`consumer_thread` 508→507) — reviewed as **R1-only**: exactly −2 identity
  compare branches (the removed word checks), +1 `snprintf` (the extracted
  CHAINSTATE formatter), and stack-spill reshuffling for the wider guard
  state; the trigger call path and every non-logging opcode are untouched.
  `run_main_route_threads`/`owner_thread`/`waiter_thread`/`do_kernel5`/
  `do_one_write` shape-equal. MISSING multicast workers = LTO parity.
* The spray instrumentation (`util.cpp`) is logging-only by construction
  (banner/audit lines around unchanged syscall sequences).
* **Owner-level finding:** this sandbox has no JDK, so the R3 Kotlin change
  is not compile-verified here (no `gradlew` run possible). The edit is one
  `runCatching` block on the existing `waitFor()` path (`minSdk 31` covers
  `Process.pid()`); please run `./gradlew :app:assembleDebug` on the owner
  side as part of the next build.

## 8. Commits

* `12642146` — fix(race): word drift forensic-only (R1) + host vectors
* `a073fafa` — feat(log): spray-phase sub-stage audit (R2)
* `d18550db` — feat(app): parent-side PROC_EXIT record (R3)
* this commit — evidence + this document (R4)
