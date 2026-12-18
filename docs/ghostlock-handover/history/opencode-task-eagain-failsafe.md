# Task 2: make the EAGAIN failure path fail-safe + add race-state diagnostics

## Repo state
- Working dir: /tmp/gl-path2/gl-build (remote origin = https://github.com/sghomelab/LSPrivilege.git)
- Current branch: fix/consumer-pinning @ ffe77801 (your own previous fix — pin verify + GL_CONSUMER_CPU; KEEP it)
- Create NEW branch `fix/eagain-failsafe` from fix/consumer-pinning. Do NOT rewrite history or force-push anything.

## New device evidence (POCO F5 / marble, kernel 5.10.236-android12-9, HyperOS 3)
With the pinning fix installed and CPU pair 0,1 explicitly selected in the app UI:
- Log: `main thread running on cpu=0`, `consumer thread running on cpu=1 (pinned=1 allowed=1)` — pinning correct.
- Race still fails identically: `[route] CMP_REQUEUE_PI ret=-1 errno=35; waiting route_done` followed (after the wait) by kernel panic/reboot on EVERY launch, 8/8 attempts total across configurations.
- Reference: filipnavara's working config on kernel 5.10.136 gets ~55% success PER LAUNCH with CLEAN EXIT on failure (relaunch same boot). Our builds never exit cleanly — they hang at route_done then panic.

## Goals (in priority order)

### A. Fail-safe failure path (highest value)
Today a failed route hangs at `waiting route_done` and the box panics. Make failure graceful:
1. Find where the route_done wait can block forever and what executes afterward that corrupts kernel state (the panic source). Gate it: if route_done does not arrive within a bounded timeout (profile-tunable, sensible default e.g. 10-15s), abort the attack threads and exit the process cleanly with a diagnostic log line — never reach the post-race write stages with stale/garbage race state.
2. Success path sequencing must remain byte-identical. Only failure/timeout paths change.
3. Rationale: filipnavara's methodology relies on clean-exit-and-relaunch (~55%/launch). Clean exits would let ONE boot yield many independent trials instead of one trial per boot — critical for field testing on this device.

### B. EAGAIN diagnostics
At the point CMP_REQUEUE_PI returns -1/EAGAIN, log the full observable state: target/chain futex word values, waiter park confirmation, owner chain_futex lock result, consumer nice value in flight, and elapsed timing. This is the data package filipnavara needs for a measurement pass; make it machine-readable (key=value lines).

### C. Source-level EAGAIN analysis (write DIAGNOSIS2.md)
Trace what makes FUTEX_CMP_REQUEUE_PI return -EAGAIN on android12-5.10 kernels (futex requeue_pi preconditions: target ownership, pi_state consistency, waiter list shape). Compare the patched arming/lock ordering (commit ad5521a7 comments in threads.cpp) against those preconditions and form a hypothesis for why 5.10.236-marble rejects the requeue where 5.10.136-cupid accepts it. Cite file:line. Clearly separate confirmed facts from hypotheses.

## Deliverables
- Branch fix/eagain-failsafe pushed to origin (commits + DIAGNOSIS2.md).
- Commit messages stating exactly which failure paths changed and why the success path is untouched.
- Final report: branch, sha, diffstat, diagnosis summary, and the specific log fields goal B adds.

## Hard constraints
- No changes to: pin logic (ffe77801), profile parsing, route geometry constants, W1/W2 stages except gating them behind the route outcome.
- No secrets in commits/logs. No CI triggers, no PRs, no merges.
- Keep diffs small and reviewable; prefer additive guards over rewrites.