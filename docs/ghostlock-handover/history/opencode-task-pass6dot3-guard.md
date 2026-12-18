# Pass 6.3 Task — Trigger Safety Guard + Full Post-Call Audit + Log-fd Shield

Repo: sghomelab/LSPrivilege @ branch `fix/pi-layout-5.10.236`, base head `9e8f2588`.
Session continuity: reuse the existing project OpenCode session (do not fork).
Model: opencode-go/mimo-v2.6-pro (fallback vllm-local/qwen3.8-27b only if primary errors).
Commit after EVERY step below (commit-per-step rule). Push to `fix/pi-layout-5.10.236` when all gates pass.

## Context — what tonight's instrumented trial proved (evidence for you)

Run pid 16316 (trial.log + gl_trace.log, uploaded by orchestrator):
1. ALL pass6.x mechanisms verified live: zero-page reject class, lock-slot eviction
   (`lock_target mode=slot`), on-device source zero-check (`lock_slot_zerocheck=ok`),
   deposit checks accepted, PI chain armed (`waiter_parked=1`, EAGAIN requeue).
2. **The PI route completed cleanly 4+ times in ONE run**: `route_done status=0
   clean=1/1 step=0`, threads exited normally, owner chain_futex released ret=0.
3. W1 SELinux stage retried across attempts (each mechanically clean, goal not
   achieved → retry). The FATAL attempt differed from the healthy ones:
   - healthy: `requeue_errno=35 (EAGAIN)`, trigger fired into armed chain → route done
   - fatal: `requeue_errno=9 (EBADF)` + `pi_blocked_on=0` at trigger_diag, i.e. the
     consumer fired `sched_setattr_tid` into a DEGRADED chain (waiter no longer
     blocked on the PI lock / futex handles invalid) → kernel died inside or at
     entry of that call. Phone rebooted at 00:26:42 SGT (boot.reason.history epoch
     1797524802 + SYSTEM_BOOT dropbox entry 00:26:54 confirm).
4. MY BUG (pass6.2): `open_selected_fds()` dup2-sweep replaces low fds INCLUDING
   the TrialLogSink descriptor right after `STAGE:route_setup_done`; subsequent
   `write()` returns ≤0 and `write_line` silently drops → trial.log ends exactly
   there while the process continues. The protected high-fd sink
   (/data/local/tmp/gl_trace.log, F_DUPFD ≥700) captured everything after. Fix below.

## Requirements

### R1 — Shield persistent log fds from the route fd sweep (bug fix, no behavior change elsewhere)
- TrialLogSink fd must survive `open_selected_fds`' dup2 sweep: at open, re-dup the
  sink fd above the sweep threshold (same trick as trace_fd: F_DUPFD_CLOEXEC at a
  number ≥ PSELECT_ROUTE_NFDS+64), OR maintain an exclusion check inside the sweep.
  Choose the smaller-diff option; document the choice.
- `write_line`: on `write() <= 0`, do NOT silently return — attempt ONE best-effort
  reopen+append of `/data/local/tmp/ghostlock-app/trial.log` and rewrite the line;
  set a sticky `sink_error_` flag surfaced on the next successful line as
  `TRIALLOG_SINK_ERRORRecovered=<0|1> off=<n>`.
- trace_fd already ≥700 — verify it is also outside the sweep range and note it.

### R2 — Post-call audit for every dangerous syscall (instrumentation only)
After EVERY sched_setattr_tid / pselect / futex op (LOCK_PI, CMP_REQUEUE_PI, UNLOCK_PI)
/ sendmsg reclaim call, emit `SYSPOST tag=<same tag as enter> ret=<n> errno=<n>
t=<us since start>` via the durable sink (fsync'd like all gl_log lines).
Enter banners already exist for futex ops; add SYSPOST where missing and make
enter/post pairs share the tag so reconstruction is mechanical.

### R3 — Fail-closed consumer trigger guard (THE ONLY intentional behavior change)
In `consumer_thread` (src/core/race/threads.cpp), before EACH `sched_setattr_tid`
call, verify the armed-chain preconditions:
  - waiter park confirmed (waiter event=park happened; waiter still parked), AND
  - last CMP_REQUEUE_PI result was EAGAIN (errno 35) — the healthy-arm signature, AND
  - target/chain futex words unchanged since arming (compare against the values in
    the FUTEXSNAP taken at arming; store expected copies in PiRace).
If ANY precondition fails: log `TRIGGER-GUARD ABORT attempt=<n> reason=<which>
requeue_errno=<n> pi_blocked_on=<n> target_word=<v> chain_word=<v>` (durable),
mark the attempt failed (`consumer_stop` for this seq or equivalent existing
mechanism), and DO NOT call sched_setattr. Escalate through the existing
attempt/retry machinery so the run continues with a clean re-arm.
Escape hatch: env `GL_TRIGGER_GUARD=0` disables the guard (owner-approved
experiments only; log the disabled state once at startup).
Rationale (DIAGNOSIS8): firing into a degraded chain (tonight: EBADF + not-parked)
panicked the kernel AFTER 4+ healthy completions in the same run. The guard turns
every future fatal trial into an informative, survivable abort.

### R4 — Consolidated CHAINSTATE line per armed attempt
One durable line per attempt at trigger time:
`CHAINSTATE attempt=<n> wait=<w> target=<t> chain=<c> parked=<0|1> requeue_errno=<n>
requeue_ret=<n> owner_chain_done=<0|1> consumer_inflight=<0|1> guard=<pass|abort:reason>`
so healthy-vs-degraded diffs are single-line readable.

### R5 — W1 goal-verification logging
Tonight's run retried W1 after `route_done status=0 clean=1/1` — log WHY each
attempt retries: `W1VERIFY attempt=<n> outcome=<achieved|not_achieved>
check=<what was probed> observed=<value> expected=<value>`. Find the existing
verification path in the W1 stage code and instrument its decision point(s);
do not change the verification logic itself.

### R6 — Fatal signal handlers (native process)
sigaction for SIGSEGV/SIGBUS/SIGABRT/SIGFPE/SIGPIPE: handler writes
`SIGNAL recv sig=<n> tid=<tid> addr=<void*> si_code=<n> t=<us>` durably (async-safe
write to the sink fd via pre-formatted buffer or write(2) of a static-format string —
keep it minimal and async-signal-safe), then re-raise default disposition.
Registers nothing else; no unwinding. Purpose: never again confuse a userspace kill
with a kernel panic.

### R7 — Capacity + docs
- Raise trial-log cap to 8 MB if the density needs it (state the choice; keep the
  LOG_TRUNCATED marker semantics).
- DIAGNOSIS8.md: tonight's evidence table (healthy vs fatal attempt signatures),
  guard rationale + failure modes of the guard itself (false-positive aborts?),
  fd-shield mechanism, and an outcome-signature map for the NEXT trial
  (which last-line signatures mean which branch: guard-abort / SYSPOST-missing /
  SIGNAL recv / route_done repetition / etc.).

## Gates (all required before push)
1. Host test suite green, including NEW tests:
   - sink-fd shield simulation (fd swept → writes still land / recovery path works)
   - guard predicate vectors (healthy state → pass; EBADF → abort; word-changed → abort;
     not-parked → abort; GL_TRIGGER_GUARD=0 → bypass logged)
   - SIGNAL handler registration smoke test
2. NDK arm64 build exit 0, zero warnings in touched TUs.
3. lint-tidy: findings == baseline (3) or better; new findings fixed, not waived.
4. cmp_disasm vs 9e8f2588: review every DIFF; expected deltas = R1-R6 only; any
   non-instrumentation opcode delta must be explained in DIAGNOSIS8 §gates.
5. Commit messages conventional (fix/test/docs/feat prefixes as appropriate).

## Deliverables
- Code + tests + commits pushed to `fix/pi-layout-5.10.236`
- DIAGNOSIS8.md committed
- Final summary comment listing commit SHAs + gate results