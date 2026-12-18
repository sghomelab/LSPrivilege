# Pass 6.4 summary — guard predicate correction + spray-phase audit

**Outcome.** The pass6.3 guard's fatal design flaw is fixed and the death
zone of the new failure (attempt-2's spray phase) is now fully instrumented,
with parent-side exit recording so reboot-vs-kill is decidable without
device-side diagnostics. (1) **R1**: the bit-identity word check was removed
— it aborted EVERY trigger (healthy included) because the futex word
legitimately mutates during PI chain processing, and that measured as 0 route
completions vs 4+ in pass6.2. The guard keeps exactly the two sound
preconditions (parked; `requeue_errno==35`) and word drift becomes forensic:
`CHAINSTATE` now shows `expect_target=/expect_chain=` (arm-time) beside
`cur_target=/cur_chain=` (current). The optional structural-word check was
deliberately not implemented — a PI futex word is tid+flags, not an address,
so the deposit-phase class validators would re-create the same
false-positive class (documented). (2) **R2**: every spray sub-step is
bracketed by durable `SPRAY:*` banners with quarter-progress in the collision
search, so the pass6.3 gap (death right after `[spray] mm spray + kernelsnitch
ready`) localizes to a step; sendmsg ENTER/SYSPOST pairs verified complete.
(3) **R3**: the Kotlin parent durably appends
`PROC_EXIT pid= status=<exited:N|signaled:S> duration_ms=` to
`.ghostlock_native.log` after `waitFor()` — presence/absence × status is the
userspace-kill vs SIGKILL-vs-kernel-reboot discriminator.

**Commits pushed** (base `a7b85b5a` → remote head **`8c7bbfcc`**):

| SHA | content |
|---|---|
| `12642146` | R1 fix(race): word drift forensic-only + CHAINSTATE pure formatter + updated guard vectors (mutated-word PASSES) |
| `a073fafa` | R2 feat(log): spray-phase sub-stage audit (banners, quarter progress, snitch_setup audit) |
| `d18550db` | R3 feat(app): parent-side PROC_EXIT record (fsync'd append after waitFor) |
| `8c7bbfcc` | R4 docs: DIAGNOSIS9 (postmortem, corrected predicate table, spray line-order contract, death-zone map, PROC_EXIT reading, capacity) |

**Gates** (detail in DIAGNOSIS9 §7):
- Host suite **28/28** — key new vector: healthy mutated-word state PASSES
  (incl. zeroed words vs nonzero arming); EBADF/not-parked still abort;
  CHAINSTATE format asserts `expect_*`/`cur_*` + every pass6.3 key.
- NDK arm64: exit 0, zero warnings in touched TUs.
- `lint-tidy`: **3 = baseline**.
- `cmp_disasm` vs `a7b85b5a`: 5 shape-equal + 1 DIFF (`consumer_thread`
  508→507) reviewed as R1-only (−2 identity branches, +1 formatter snprintf,
  spill reshuffling); trigger path untouched. MISSING workers = LTO parity.
- **Owner-level finding:** no JDK in this sandbox — the R3 Kotlin edit is not
  compile-verified here (one `runCatching` block on the existing `waitFor()`
  path; `minSdk 31` covers `Process.pid()`). Please run
  `./gradlew :app:assembleDebug` with the next build.

**Next boot — what to look for** (map in DIAGNOSIS9 §4-5): healthy triggers
now proceed (`CHAINSTATE … guard=pass` with visible `expect≠cur` drift);
if the spray-phase death repeats, the last `SPRAY:`/`STAGE:` line names the
sub-step; `PROC_EXIT` presence/status vs absence decides kill-vs-reboot;
capacity stays >40× headroom at 8 MB.
