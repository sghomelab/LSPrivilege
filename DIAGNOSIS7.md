# Pass 6.2 — APK self-persisting trial log (crash-surviving observability)

## 1. Why: capture-failure history

Three consecutive device trials died within seconds of Run (kernel panic
mid-route, unannounced reboot). Every host-side capture was lost: streaming
logcat redirects delivered 0-byte files after the crash-reboot, timed
post-freeze grabs missed the window, and `dmesg` is denied while SELinux is
enforcing (`klogctl` needs the flip the route never reaches). The owner runs
trials physically and cannot juggle windows against a device that reboots at
any moment. Fix (owner's own proposal, made real here): the exploit persists
its own trace, so after ANY outcome the only step is one `adb pull`.

## 2. The log

* **Path:** `/data/local/tmp/ghostlock-app/trial.log` (the app's work dir).
  Created/truncated fresh on the first line of each exploit process — one
  clean file per trial. O_APPEND (forked helpers interleave safely), O_SYNC.
* **Content:** every `gl_log`/`pr_*` line of the run (all of them funnel
  through `gl_log`: stdout, logcat tag `GhostLock`, the legacy
  `gl_trace.log`, and now this file are written from the same call), plus the
  structured pass6.2 lines below. Line format:

  ```
  [+<ms since start, 8 digits>ms] [tid <tid>] <existing message>
  ```

  Structured additions (all also on stdout/logcat):
  `STAGE:<name> t=<absolute monotonic us>` phase banners;
  `THREAD name=<waiter|owner|consumer> event=<start|park|woke|chain_acquired|exit> tid=.. cpu=..`;
  `FUTEXSNAP tag=<where> wait=.. target=.. chain=..` userspace word snapshots;
  `FUTEXOP enter/leave cmd=.. uaddr=.. ret=.. errno=.. word=.. t=..us`
  (LOCK_PI / UNLOCK_PI / CMP_REQUEUE_PI; the WAIT_REQUEUE_PI park is
  deliberately NOT audited inside the call — durable I/O must not fall in the
  arm→futex-entry window — and errno is preserved around every audit line);
  `SENDMSG enter/leave kind=<pcp|reclaim idx> ret=.. errno=..`;
  `HEAP leak=.. base=.. send_size=.. reclaim_sends=.. believed=..`;
  `HEXMAP tag=slot_src_conv_<select|tcp> off=.. <32B hex>` — the full 4KB
  source window that maps to the slot region under both landing conventions
  (addendum item 4: post-run comparison of exactly what the kernel should
  have received).
* **Durability:** one O_SYNC write per line — the line is on stable storage at
  `write()` return. There is never a buffering window wider than one line.
* **Size guard:** 8 MB (raised from 4 per the addendum for the diagnostic
  density), then one final `LOG_TRUNCATED` line and silence; the marker's room
  is reserved inside the cap so the file never exceeds 8 MB.

## 3. Durable-before-danger map

Everything is durable per line; the critical placements:

| death window | last persisted line | 
|---|---|
| inside `pselect`/`select` (the armed attempt) | `STAGE:preselect_enter#N` + `FUTEXSNAP tag=preselect_enter` + `pselect pre-select attempt=N/…` |
| inside `FUTEX_CMP_REQUEUE_PI` (the arm) | `FUTEXOP enter cmd=12 …` (written before the syscall) |
| inside `FUTEX_LOCK_PI`/`UNLOCK_PI` | `FUTEXOP enter cmd=6/7 …` |
| inside `sendmsg` (spray/reclaim) | `SENDMSG enter kind=…` |
| inside the route threads' race window | `THREAD name=waiter event=park` / `FUTEXSNAP tag=waiter_before_park` / `STAGE:requeue_pi_issued` + `FUTEXSNAP tag=post_requeue` |
| between stages | the `STAGE:<name>` banner of the current stage |

After every dangerous syscall the RETURN is persisted too
(`pselect post-select … ret= errno=`, `STAGE:preselect_return#N`,
`FUTEXOP leave … ret= errno=`, `SENDMSG leave …`), so a death *after* the
call but before the next banner is bracketed to that gap. Race-critical
windows themselves carry no I/O (the park event precedes
`waiter_waiting.store(1)`; the owner's `chain_acquired` event follows the
chain lock).

## 4. Owner trial protocol (new)

Tap Run; let anything happen — the phone may panic, reboot, or complete.
Afterwards, from the host: `adb pull /data/local/tmp/ghostlock-app/trial.log`
and upload it. Nothing else: no logcat windows, no timed grabs, no dmesg.

## 5. Last-line signatures (death branches)

| last lines of `trial.log` | conclusion |
|---|---|
| `FUTEXOP enter cmd=12` or `pselect pre-select attempt=N` (nothing after) | death INSIDE the armed syscall — the PI walk/kernel path; N identifies the attempt. Compare with the preceding `HEXMAP`/`FUTEXSNAP`/`STAGE` lines to reconstruct the exact state the kernel saw. |
| `pselect post-select … ret= errno=` / `STAGE:preselect_return#N` but no `route_done` | death after the syscall returned, in the route bookkeeping/consumer window. |
| `STAGE:route_done` / `unwind futex=…` lines but no `STAGE:exit` | death in the unwind/escalation stage — the unwind per-word lines show which futex word was being restored. |
| `escalation=skip …` / `STAGE:w2…`/`STAGE:w3…`/`STAGE:handoff_begin` | post-escalation phase; the last STAGE names it exactly. |
| `STAGE:exit` / `STAGE:exit_fail_stop` | the process exited under its own control — any subsequent damage is kernel-side after a clean exit (the pass5 crash-#11 pattern). |
| file ends without a STAGE line in flight | death during a stage's body; the surrounding `STAGE:*`/`FUTEXOP`/`SENDMSG`/`HEXMAP` lines bound it to the last entered window. |

## 6. Verification

* Host suite **26/26** (25 prior + `trial_log_test`: line format/newline/cap,
  persist-order contract read back after every write, 8 MB guard +
  `LOG_TRUNCATED`, fake-clock STAGE ordering contract).
* NDK arm64: exit 0, zero warnings in touched TUs.
* `lint-tidy`: **3 findings = baseline** (`utils.h:152`, `backend.cpp:598`,
  `backend.cpp:661` — same two backend findings, line-shifted by the banners).
  One new analyzer finding in the first logger draft (manual line append) was
  eliminated by rebuilding `trial_log_format` on a single bounds-modeled
  `snprintf` — behavior identical (host vectors).
* `cmp_disasm` vs `6477050b`: `owner_thread`/`waiter_thread`/`consumer_thread`/
  `run_main_route_threads` DIFFs and `do_kernel5_fake_lock_route`/
  `do_one_write` LAYOUT-SHIFTs, all reviewed as **logging-only**:
  additions are exactly `gl_log`/`trial_*`/`snprintf`-tag blocks, µs-clock
  arithmetic, hexdump digit code, and inline `syscall(SYS_futex,…)` becoming
  the audited `support::futex_op` call (same args); opcode-multiset checks
  show every non-logging opcode count-identical (`consumer_thread`: +6 bl,
  +6 adrp, +6 add, +11 mov and nothing else); the deposit store loops are
  2/2 identical scaled stores, and all W1 flip word values/ordering are
  untouched. MISSING multicast workers = LTO parity (both absent).
* No exploit semantics changed: word values, ordering, delays and gating are
  byte-identical; only `post-select` gained an additive `errno=` key.

## 7. Commits

* `7bd3bf56` — logger core (`support/trial_log.hpp`, `gl_log` mirror,
  structured emitters, futex/sendmsg audit) + `trial_log_test`
* `6aac3178` — instrumentation sites (STAGE banners, thread events, futex
  snapshots, HEXMAP, spray/heap detail)
* `7de9ccb2` — fix(log): single-`snprintf` `trial_log_format` (the one new
  clang-tidy finding of this pass, eliminated; vectors green)
* this commit — evidence + this document
