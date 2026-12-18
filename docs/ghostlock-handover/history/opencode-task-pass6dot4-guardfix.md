# Pass 6.4 Task — Guard Predicate Correction + Spray-Phase Sub-Stage Audit

Repo: sghomelab/LSPrivilege @ branch `fix/pi-layout-5.10.236`, base head `a7b85b5a`.
Reuse existing project OpenCode session (do not fork). Model opencode-go/mimo-v2.6-pro.
Commit after EVERY step. Push when gates pass.

## Context — what the pass6.3 instrumented run proved (evidence)

Run segment (gl_trace.log lines 4018+, pid fresh install, cpu pair 0/1 verified):
1. **fd shield works**: logging continued past route_setup_done through
   preselect_enter/SYSPOST/post-select/preselect_return — the pass6.2 blindspot
   is fixed and verified on device.
2. **SYSPOST audit works**: sendmsg_pcp/reclaim, futex_lock_pi (ret=0),
   futex_cmp_requeue_pi (ret=-1 errno=35), pselect (ret=0) all logged post-call.
3. **GUARD FALSE-POSITIVE (design flaw in R3)**: attempt 1 chain state was
   HEALTHY by every historical signature — parked=1, requeue_errno=35 (EAGAIN),
   FUTEXSNAP target=2147505881 at enter IDENTICAL to CHAINSTATE target_word at
   check — yet guard aborted with reason=target-word-changed because the word
   differed from the value captured AT ARMING TIME. Diagnosis: the futex word
   legitimately mutates during PI chain processing (that IS the mechanism);
   comparing against the arm-time snapshot makes the guard abort EVERY trigger,
   including healthy ones. Result: zero route completions this run (vs 4+ in
   pass6.2 without the guard). The guard saved the phone but blocked the mission.
4. **Death moved to attempt 2's SPRAY phase**: last line ever written was
   `[spray] mm spray + kernelsnitch ready (cpu=8) +346ms`, immediately before the
   futex-collision search / mm-leak / sendmsg-reclaim steps that follow in every
   prior healthy run. No SIGNAL recv line (no caught userspace fatal signal).
   Reboot-vs-process-kill UNRESOLVED — owner is offline (sleeping); build must be
   robust to BOTH outcomes without further device-side diagnostics from him.
   Hence R4 below.

## Requirements

### R1 — Correct the trigger-guard predicate (behavior fix)
In `consumer_thread` guard (added pass6.3 R3):
- KEEP: abort when waiter NOT parked.
- KEEP: abort when last CMP_REQUEUE_PI errno is outside the expected-arm set
  {EAGAIN(35), EDEADLK(9→actually 35/EAGAIN healthy; EDEADLK documented variant)}
  — use the profile/existing semantics; EAGAIN passes, EBADF(9) and others abort.
- REMOVE the bit-identity "word unchanged since arming" abort condition. Replace
  with a NON-ABORTING forensic field: CHAINSTATE gains `expect=<arm-time target/
  chain words>` alongside `cur=<current words>` so drift stays visible for analysis
  without blocking healthy triggers. Optionally abort ONLY if the current word is
  structurally invalid (zero, or outside the sprayed/image address classes the
  deposit phase already classifies) — reuse existing class validators, do not invent
  new ones.
- Keep GL_TRIGGER_GUARD=0 escape hatch and its startup log line.
- Host tests: update guard vectors — healthy mutated-word state must PASS now;
  EBADF must still abort; not-parked must still abort; structurally-invalid word
  (if implemented) aborts; expect=/cur= fields present in CHAINSTATE output.

### R2 — Spray-phase sub-stage audit (instrumentation only)
The death zone is between `[spray] mm spray + kernelsnitch ready` and the first
SENDMSG/collision line. Add durable stage banners + audits through the ENTIRE
spray phase so any future death there localizes to a step:
- `SPRAY:collision_search_begin/end` (with candidate count progress every ~25%)
- `SPRAY:mm_leak_begin/end` (leaked addr)
- Per-sendmsg: ENTER banner already exists (SENDMSG enter/leave) — verify each
  sendmsg kind (pcp, reclaim idx 0..N) has BOTH enter and post(SYSPOST) durability,
  fsync between them.
- Any syscall inside the spray phase (mmap/madvise/futex setup/kernelsnitch probes)
  gets enter+post audit like the route path.
- Goal: NO GAP between consecutive durable lines exceeding ~1 syscall anywhere in
  the spray phase. Document the final line-order contract in DIAGNOSIS9.

### R3 — Parent-side process-exit recording (covers silent kills)
The native process can die by SIGKILL (uncatchable in-process: lmkd, MIUI killer,
shizuku disconnect). The PARENT observes its death regardless:
- In the Kotlin service path that spawns/wait()s the native binary
  (GhostlockUserService.kt / root_child_frontend equivalent): on child termination,
  append durably to the app-side log (`/data/local/tmp/ghostlock-app/.ghostlock_native.log`,
  fsync): `PROC_EXIT pid=<pid> status=<exited:N|signaled:S> duration_ms=<ms>`.
- If the phone REBOOTED instead, this line simply never appears — its ABSENCE plus
  the child log's last line is itself the discriminator (kernel death) once the
  owner pulls boot.reason the next day. Document this reading in DIAGNOSIS9.
- Keep it minimal: one line, no behavior change to spawn/kill logic.

### R4 — Capacity/docs
- Trial-log cap: keep 8 MB; state usage headroom observed (tonight ~50 KB/run).
- DIAGNOSIS9.md: guard false-positive postmortem (why arm-time identity was wrong),
  corrected predicate table, spray-phase line-order contract, death-zone map for
  attempt-2 spray (which sub-step each next-last-line would implicate), and the
  outcome-signature map for the NEXT trial.

## Gates (all required)
1. Host suite green incl. UPDATED guard vectors (mutated-word-passes is the key new test).
2. NDK arm64 exit 0, zero warnings touched TUs.
3. lint-tidy == baseline (3) or better.
4. cmp_disasm vs a7b85b5a: diffs explained = R1/R2/R3 only.
5. Conventional commits; push to fix/pi-layout-5.10.236.

## Deliverables
- Commits pushed, DIAGNOSIS9.md committed, final summary with SHAs + gate results.