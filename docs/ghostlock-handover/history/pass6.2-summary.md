# Pass 6.2 summary — APK self-persisting trial log (crash-surviving observability)

**Outcome.** The exploit now writes its own persistent, crash-surviving trace:
every `gl_log`/`pr_*` line is mirrored to `/data/local/tmp/ghostlock-app/trial.log`
with a `[+<ms>ms] [tid <tid>]` prefix, as ONE O_SYNC write per line — durable at
`write()` return, so there is never a buffering window wider than one line and
the LAST persisted line localizes the death point of any crashed trial. The file
is truncated fresh per exploit process (one clean file per trial) and stops at
**8 MB** with a final `LOG_TRUNCATED` marker (room reserved inside the cap).
Owner protocol after any outcome: `adb pull /data/local/tmp/ghostlock-app/trial.log`
→ upload. Nothing else (DIAGNOSIS7 §4).

**Maximum-density additions** (owner addendum): `STAGE:<name> t=<us>` banners at
every phase boundary (exploit_start, spray, prepare_page, per-stage attempt
begin/end, route threads, waiter park, requeue_pi_issued, deposit,
lockslot_zerocheck_done, route_setup, preselect_enter#N/return#N, route_done,
handoff, exit/exit_fail_stop — the last STAGE uniquely identifies the death
point); per-syscall audit (`FUTEXOP enter/leave` for LOCK_PI/UNLOCK_PI/
CMP_REQUEUE_PI with args/ret/errno/word/µs; `SENDMSG enter/leave` for pcp +
per-reclaim-send; `pselect pre/post-select` bracketing with `ret=` and a new
additive `errno=`); userspace futex-word snapshots (`FUTEXSNAP`) around every
armed attempt and thread lifecycle event; `THREAD` events with TID + CPU; the
full 4KB slot-region source window hexdumped under both landing conventions
(`HEXMAP`) at deposit time; `HEAP` spray/reclaim detail (leak, base, sends,
believed-landed page).

**Commits pushed** (on top of pass6.1 head `6477050b`; remote head **`9e8f2588`**):

| commit | content |
|---|---|
| `7bd3bf56` | logger core (`support/trial_log.hpp` sink/format, `gl_log` mirror, structured emitters, futex/sendmsg audit) + `trial_log_test` |
| `6aac3178` | instrumentation sites (all STAGE/thread/snapshot/HEXMAP/HEAP lines) |
| `7de9ccb2` | fix(log): single-`snprintf` formatter — killed the one new clang-tidy finding (same host vectors) |
| `9e8f2588` | DIAGNOSIS7 (format, durable-before-danger map, owner protocol, last-line death-branch signatures, gates) |

**Verification** (detail in DIAGNOSIS7 §6):
- Host suite **26/26** (new `trial_log_test`: format/newline/cap, persist-order
  contract read back after every write, size guard + marker, fake-clock STAGE
  ordering contract).
- NDK arm64: exit 0, zero warnings in touched TUs.
- `lint-tidy`: **3 findings = baseline** (the one new analyzer finding this
  pass introduced was fixed, not waived).
- `cmp_disasm` vs `6477050b` (final binary): 4 DIFF + 2 LAYOUT-SHIFT, all
  reviewed **logging-only** — opcode-multiset checks show every non-logging
  opcode count-identical (`consumer_thread`: exactly +6 bl/+6 adrp/+6 add/
  +11 mov); inline `syscall(SYS_futex…)` became the audited `futex_op` with
  identical args; the deposit store loops are 2/2 identical scaled stores;
  W1 flip word values/ordering untouched.
- No exploit semantics changed. Race-critical windows kept free of durable
  I/O (park event precedes `waiter_waiting.store(1)`; owner `chain_acquired`
  follows the chain lock; WAIT_REQUEUE_PI is deliberately not audited inside
  the call) and `errno` is preserved around every audit line.

**Death-branch signatures** (DIAGNOSIS7 §5, reference not repeat): last line =
`FUTEXOP enter cmd=12` / `pselect pre-select` ⇒ death inside the armed syscall;
`preselect_return#N` without `route_done` ⇒ post-syscall route window; `unwind
futex=…`-in-flight ⇒ unwind stage; `STAGE:exit` ⇒ clean exit (kernel-side damage
after it = the pass5 crash-#11 pattern).
