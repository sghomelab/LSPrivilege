# Pass 6.2 task — APK self-persisting trial log (crash-surviving observability)

## Why (owner constraint, hard)

Device trials keep dying within SECONDS of tapping Run (kernel panic mid-route,
instant reboot). Owner-side capture protocols (streaming logcat windows, timed
post-freeze grabs) have failed three times tonight: host-side redirects delivered
0-byte files after the crash-reboot, and `dmesg` is denied while SELinux stays
enforcing (klogctl needs the policy flip the route never reaches). The owner runs
the trials physically and cannot juggle multiple CMD windows against a device that
reboots unannounced. He proposed the fix himself: **the exploit must write its own
debug log to persistent storage, so after ANY outcome the only step is one `adb
pull` + upload.** Make that real.

## Requirement

The exploit process writes a persistent trace log covering the FULL run sequence:

1. **Path:** `/data/local/tmp/ghostlock-app/trial.log` (the runtime home dir the
   app already creates for `.ghostlock_root.sh` — reuse it; truncate/create fresh
   at each exploit start so every trial yields exactly one clean file).
2. **Content:** mirror EVERY existing `gl_log`/`pr_info` line the run emits
   (startup context, profile resolution, W1 attempts, spray progress, prepare_kernel_page
   retries, route thread lifecycle, ALL deposit_check lines, lock_target line incl.
   lock_slot_zerocheck verdict + chosen slot, route setup words, pre-select/post-select
   attempt results, route_done, chain_futex release, unwind lines, escalation stages,
   exit paths). Each line: monotonic ms timestamp + thread id + the existing message.
3. **Durability discipline (the whole point):** the file must be flushed AND
   fsync'd (O_SYNC on open, or explicit fsync) at minimum:
   - after every stage transition line,
   - after each deposit_check / zerocheck verdict,
   - IMMEDIATELY BEFORE entering each dangerous syscall (pselect pre-select, any
     armed route attempt), and immediately AFTER it returns with its errno/result.
   Rationale: if the kernel panics INSIDE the syscall, the last persisted line must
   be "entering pre-select attempt=N" — that alone localizes the death. If it dies
   elsewhere, the last flushed line localizes that too. No buffering window longer
   than one stage may exist at any moment.
4. **No behavior change:** zero alterations to exploit logic, word values, ordering,
   timings, or gating. Pure observability. logcat output stays exactly as-is (the
   file is additive). W1 flip semantics byte-identical. cmp_disasm diff vs head
   `6477050b` must show ONLY the logging additions.
5. **File size guard:** cap the log (e.g., ring/stop at 4 MB with a final
   `LOG_TRUNCATED` marker) so a runaway loop can't fill /data.

## Gates (same standard as pass6/6.1)

- Host test suite green (25/25 + any new test for the logger's flush/ordering
  contract if cheaply host-testable; otherwise document why not).
- NDK arm64 build clean, zero new warnings.
- lint-tidy at baseline (3 known findings).
- cmp_disasm reviewed: logging-only deltas.
- Commit-after-each-step; push branch `fix/pi-layout-5.10.236`. Do NOT merge.

## Deliverables

1. Code + tests + gates (commits).
2. `DIAGNOSIS7.md` (short): the capture-failure history that motivated this, the
   log format, the fsync placement map (which lines are durable-before-danger),
   and the NEW owner trial protocol in one paragraph (tap run -> anything happens
   -> phone reboots or not -> `adb pull /data/local/tmp/ghostlock-app/trial.log`
   -> upload). State explicitly what the last-line signatures mean for each death
   branch (mid-syscall vs post-route vs unwind-stage).
3. Push. Report remote head.

## Constraints

- One hypothesis per change — this pass changes NO exploit semantics.
- Do not touch the slot-selection/zero-check logic from pass6.1.
- Keep the diff tight and reviewable; this is instrumentation, not a fix pass.
## ADDENDUM (owner directive 2026-12-17 22:44 SGT): MAXIMUM diagnostic density

Owner will run ONE boot per build; each trial must yield a COMPLETE conclusion,
not another round of questions. Instrument at maximum useful density in the death
zone and everywhere cheap. Specifically ADD to requirement 2:

1. **Stage banners**: machine-readable `STAGE:<name> t=<us>` markers (fsync'd) at
   every phase boundary — exploit start, W1 attempt N begin/end, spray begin/ready,
   prepare_kernel_page attempts, heap-spray done, route threads created, waiter
   parked, owner started, REQUEUE_PI issued, deposit phase, lock-slot pick +
   zerocheck verdicts, route setup words, pre-select attempt N ENTER/RETURN,
   post-select, route_done, chain release, unwind per-word results, escalation
   stages W2/W3/handoff, exit paths. The last STAGE line in a crashed trial must
   uniquely identify the death point.
2. **Per-syscall audit** on the whole route path (futex LOCK_PI/REQUEUE_PI/UNLOCK_PI,
   pselect/select, sendmsg reclaim): entry args summary, return value, errno,
   microsecond timestamps, fsync'd before the call AND after the return.
3. **Userspace futex word snapshots**: target/chain/wait futex words are userspace
   addresses — atomically read and log their values before and after every armed
   attempt and around each thread lifecycle event, so kernel-side modifications
   are visible from our side.
4. **Slot-region source hexdump**: at deposit time, dump the full 4KB source window
   that maps to the chosen slot region (both landing conventions) into the log, so
   post-run analysis can compare exactly what the kernel should have received.
5. **Spray/reclaim handshake detail per attempt**: candidate page addresses,
   reclaim send count, which pages were believed landed, mm_struct leak address.
   Landing-miss evidence should be inferable from the source side.
6. **Thread events**: create/park/start/block/wake/exit for waiter/owner/consumer
   with TIDs and cpu affinity confirmations.
7. Keep the 4MB ring guard; raise the cap to 8MB if needed to fit the density
   (state the choice in DIAGNOSIS7). Log volume is NOT the constraint — ambiguity
   is. Every line must carry timestamp+tid so reconstruction is exact.

Verification gate addition: unit/host test asserting the STAGE-banner ordering
contract for a simulated run (cheap fake-clock test if feasible; otherwise document).
