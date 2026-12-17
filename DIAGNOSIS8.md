# Pass 6.3 — trigger safety guard, full post-call audit, log-fd shield

## 1. Tonight's evidence (trial.log + gl_trace.log, pid 16316)

All pass6.x mechanisms verified live (zero-page reject, `lock_target
mode=slot`, `lock_slot_zerocheck=ok`, deposit checks, armed PI chain) and the
PI route **completed cleanly 4+ times in one run**
(`route_done status=0 clean=1/1 step=0`, owner `chain_futex release ret=0`).
W1 retried per attempt — each mechanically clean. The fatal attempt differed
from the healthy ones on exactly the chain state:

| field | healthy attempts | fatal attempt |
|---|---|---|
| `requeue_errno` (CMP_REQUEUE_PI) | **35** (EDEADLK — the armed-chain poison; the owner brief labels it "EAGAIN (errno 35)") | **9 (EBADF)** |
| `pi_blocked_on` (derived: `errno==EDEADLK`) | 1 | **0** |
| waiter state | parked on the armed chain | **no longer blocked** on the PI lock / futex handles invalid |
| trigger outcome | `sched_setattr_tid` drove the walk → `route done` | kernel died inside/around `sched_setattr_tid` → reboot 00:26:42 SGT (confirmed by `boot.reason.history` epoch 1797524802 + SYSTEM_BOOT dropbox 00:26:54) |

Firing the consumer trigger into a **degraded** chain is what killed the
kernel — after 4+ healthy completions in the same run. That is the whole
rationale for the guard.

**Own bug found in the same trial (pass6.2):** `open_selected_fds()`'s dup2
sweep replaces every fd < `PSELECT_ROUTE_NFDS` (320) right after
`STAGE:route_setup_done`, clobbering the TrialLogSink fd; `write()` then
returned ≤0 and `write_line` silently dropped, so `trial.log` ended there
while the run continued. The ≥700 `trace_fd` (the same shield R1 now applies
to the sink) captured everything after — which is how the above table exists.

## 2. The guard (R3 — the only intentional behavior change)

Before **each** `sched_setattr_tid`, `consumer_thread` verifies the armed-chain
preconditions (pure predicate, `race/trigger_guard.hpp`):

1. `not-parked`: waiter armed (`waiter_waiting`) and route not done;
2. `requeue-not-armed`: last `CMP_REQUEUE_PI` errno != **35**;
3. `target-word-changed` / `chain-word-changed`: futex words drifted from the
   snapshots taken at arming (the pre-requeue `FUTEXSNAP` moment; copies live
   in `PiRace::armed_target_word/armed_chain_word`).

Any failure logs `TRIGGER-GUARD ABORT attempt=<n> reason=<which>
requeue_errno=<n> pi_blocked_on=<n> target_word=<v> chain_word=<v>`, ends the
seq (`consumer_go=0`) and **does not call** `sched_setattr`. The existing
counters then degrade the attempt (`outcome_with_counters`: calls>0,
success==0 → `ROUTE_RETRYABLE`) and the stage retry re-arms cleanly — the
fatal case becomes an informative, survivable abort.

`GL_TRIGGER_GUARD=0` disables the guard (owner-approved experiments only;
logged once at consumer start as `TRIGGER-GUARD disabled by
GL_TRIGGER_GUARD=0`, and CHAINSTATE then reports `guard=bypass`).

**Guard failure modes (honest accounting):**

* *False-positive aborts* are possible in three ways, all conservative (they
  cost a retry, never safety): (a) the words legitimately change between
  arming and trigger (kernel side owns them — that IS the drift the guard
  refuses); (b) a healthy requeue that returned 0 instead of 35 aborts as
  `requeue-not-armed` (35 is the observed healthy signature; a success return
  is an unproven shape and the guard refuses it by design); (c) a late trigger
  arriving after `route_done` aborts as `not-parked` even though the route
  already won — harmless, the attempt is over anyway.
* *False negatives* (guard passes, kernel dies anyway) remain possible for
  causes the three predicates cannot see (a degraded chain whose words and
  requeue errno happen to look armed). The guard reduces the fatal surface to
  exactly that residual; SYSPOST/CHAINSTATE/HEXMAP lines localize it if it
  happens.
* *Bypass risk* is limited to an operator setting `GL_TRIGGER_GUARD=0`; the
  bypass is logged at startup and visible per attempt (`guard=bypass`).

## 3. Post-call audit (R2) and CHAINSTATE (R4)

Every dangerous syscall on the route path now has a mechanical enter/post
pair sharing a `tag=` key; the post line is uniform:

```
SYSPOST tag=<futex_lock_pi|futex_unlock_pi|futex_cmp_requeue_pi|sched_setattr|
            pselect|sendmsg_pcp|sendmsg_reclaim> ret=<n> errno=<n> t=<us>
```

Enter banners carry the same tag (`FUTEXOP enter tag=…`,
`trigger_diag tag=sched_setattr`, `pre-select … tag=pselect`,
`SENDMSG enter tag=…`). The WAIT_REQUEUE_PI park stays deliberately unaudited
inside the call (race window). Per armed attempt the trigger emits one durable

```
CHAINSTATE attempt=<n> wait=<w> target=<t> chain=<c> parked=<0|1>
           requeue_errno=<n> requeue_ret=<n> owner_chain_done=<0|1>
           consumer_inflight=<0|1> guard=<pass|bypass|abort:reason>
```

so healthy-vs-degraded is a single-line diff. R5 adds the W1 retry reason at
the goal check: `W1VERIFY attempt=<n> outcome=<achieved|not_achieved>
check=selinux_enforce observed=<byte> expected=0` (verification logic
unchanged).

## 4. Log-fd shield (R1)

`TrialLogSink` re-dup's its fd to **≥700** (`F_DUPFD_CLOEXEC`) at open — the
same proven shield `trace_fd` uses (also ≥700, outside the sweep's [0,320)
range; verified and noted per R1). A failing `write()` is never silently
dropped: one best-effort reopen+append + rewrite, with a sticky error
surfaced next to the next successful line as
`TRIALLOG_SINK_ERRORRecovered=<0|1> off=<n>` (`off` = durable bytes at the
error; the marker is emitted adjacent to the recovered/next line — the spec's
"surfaced on the next successful line" — and is written immediately after
that line's write returns).

**Capacity (R7):** the cap stays at the pass6.2-chosen **8 MB** — the R2/R3
density (SYSPOST + CHAINSTATE per trigger) is ~2× the pass6.2 line volume but
orders of magnitude under it (the trigger bursts are hundreds of lines per
attempt, not thousands of KB); the `LOG_TRUNCATED` marker semantics are
unchanged.

## 5. Fatal-signal recorder (R6)

`sigaction(SA_SIGINFO)` for SIGSEGV/SIGBUS/SIGABRT/SIGFPE/SIGPIPE writes
`SIGNAL recv sig=<n> tid=<n> addr=<hex> si_code=<n> t=<us>` to the sink fd
(async-signal-safe: raw `write(2)`, hand-rolled formatting, `clock_gettime`,
`syscall(SYS_gettid)`) and re-raises with the default disposition. Purpose:
a userspace kill can never again be mistaken for a kernel panic. The fd slot
is read at delivery time and kept in sync by the sink's open/reopen (write
recovery included).

## 6. Outcome-signature map (NEXT trial)

| last / distinctive lines | conclusion |
|---|---|
| `TRIGGER-GUARD ABORT … reason=…` then retry lines | the guard did its job: the trial SURVIVED a state that previously panicked the kernel; `reason=` names the failed precondition |
| `CHAINSTATE … guard=abort:…` without the ABORT line | impossible by construction (same verdict) — parser bug |
| `SYSPOST tag=sched_setattr` absent after `trigger_diag tag=sched_setattr` | death inside `sched_setattr_tid` (the residual fatal window — the guard passed, chain looked armed) |
| `SIGNAL recv sig=…` | userspace kill (app-side) — NOT a kernel panic |
| `W1VERIFY … outcome=not_achieved` before each retry | W1 goal misses, now with the observed enforce byte |
| `route_done status=0 clean=1/1` repeated + no `SIGNAL`/abort | healthy retries; phone stays up |
| `TRIALLOG_SINK_ERRORRecovered=…` | the sweep/fd hit anyway — recovery ran; file continues |
| trial.log ends mid-run with NO marker/SIGNAL | kernel panic in flight; the last `SYSPOST`/`STAGE`/`CHAINSTATE` line localizes it (the pre-6.3 `gl_trace.log` pattern) |

## 7. Gates

* Host suite **28/28** (26 prior + `trigger_guard_test` + `trial_signal_test`):
  sink shield/recovery/marker placement, guard vectors (healthy, bypass,
  bypass-over-degraded, not-parked ×2, EBADF abort, non-35 abort, word drift ×2,
  precedence), signal registration smoke + exact async-safe line format +
  teardown.
* NDK arm64: exit 0, zero warnings in touched TUs.
* `lint-tidy`: **3 findings = baseline** (`utils.h:152`, `backend.cpp:598`,
  `backend.cpp:661`) — no new findings (the pass6.2 snprintf lesson applied:
  the signal line core hand-formats instead of calling snprintf in-handler,
  which is also the async-safe requirement).
* `cmp_disasm` vs `9e8f2588` (final binary):
  `owner_thread`/`waiter_thread`/`do_kernel5_fake_lock_route`/`do_one_write`
  LAYOUT-SHIFT (shape-equal); `consumer_thread` DIFF 375→508 and
  `run_main_route_threads` DIFF 678→692 — reviewed as **R2–R4 only**:
  `consumer_thread`'s delta is exactly the guard predicate (ldar/cmp/cbz/ccmp/
  cset loads + branches), the 4 new `gl_log` lines (CHAINSTATE, ABORT, the
  inlined sched_setattr SYSPOST, the disabled warning), `snprintf` ×2
  (guard token), `getenv` ×1 (GL_TRIGGER_GUARD), `clock_gettime` ×1 (µs
  stamps), and the abort path's two `stlr` (consumer_go/inflight reset);
  `run_main_route_threads`'s delta is the three arming/`requeue_ret` stores
  plus spill pairs (zero call deltas). The burst loop and the `sched_setattr`
  call itself are untouched; W1 flip word values/ordering byte-identical;
  deposit store loops unchanged. MISSING multicast workers = LTO parity.
* All other touched code (`futex_op`, `sched_setattr_tid`, sendmsg audits,
  `verify_selinux_stage`, sink) is logging-only except the documented R3
  predicate.

## 8. Commits

* `fa9da5ea` — fix(log): log-fd shield + write recovery (R1)
* `5aab20e8` — feat(log): uniform SYSPOST audit with shared tags (R2)
* `14d72a43` — feat(race): trigger guard + CHAINSTATE (R3/R4)
* `ed9db76d` — feat(log): W1VERIFY decision line (R5)
* `d5967e01` — feat(log): fatal-signal recorder (R6)
* this commit — evidence + this document (R7)
