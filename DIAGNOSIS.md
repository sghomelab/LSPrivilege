# Consumer-thread CPU pinning — diagnosis (POCO F5 / marble, 5.10.236-android12-9)

Symptom: the patched build (`ad5521a7`) logs `consumer thread running on cpu=5`
at startup; the pre-patch build (`7f07ca57`) logged `cpu=1`. Every exploit
attempt then fails in the shared race stage with `CMP_REQUEUE_PI errno=35
(EAGAIN)` before route-specific code runs. The profile intends the pair
`main=0 / consumer=1` (both efficiency cores on this SoC).

## Confirmed source-level facts

1. **The pin uses `sched_setaffinity`, which does not force an immediate
   migration.** `kernel::pin_to_core()` is
   `src/core/kernelsnitch/utils.h:149-154`:
   ```c
   CPU_ZERO(&cpuset); CPU_SET(core, &cpuset);
   SYSCHK(sched_setaffinity(0, sizeof(cpu_set_t), &cpuset));
   ```
   `sched_setaffinity(2)` updates the task's *allowed* cpumask but leaves the
   task on its current CPU until the next reschedule. It returns 0 (success)
   even though the task has not migrated.

2. **The log reads `sched_getcpu()` immediately after the pin, with nothing in
   between to force a reschedule.** `src/core/race/threads.cpp`
   (`consumer_thread`, old line 108-109):
   ```c
   kernel::pin_to_core(race->consumer_cpu);
   pr_info("consumer thread running on cpu=%d\n", sched_getcpu());
   ```
   So the logged number is the core the **scheduler placed the thread on at
   creation**, not the pinned core. `pthread_create` starts the new thread on
   the creating (main) thread's CPU and the CFS/EAS placement of that task is
   *non-deterministic* (it depends on per-core load). The main thread is pinned
   to `main_cpu` at that point (`cve_2026_43499_backend.cpp:730`, and re-pinned
   after each heap spray at `support/util.cpp:673`), but the consumer's initial
   landing core is still chosen by the scheduler and can be a big core.

3. **A hard pin failure would be loud, not silent.** `SYSCHK` on
   `sched_setaffinity` failure calls `pr_error` (`kernelsnitch/utils.h:49-54,
   122-125`), which `exit(-1)`s. The device process *continued* past the log
   and ran the race, so `sched_setaffinity` did **not** fail — the pin to the
   requested core succeeded; only the *reported/actual-at-log-time* core is
   wrong. This rules out a silent `sched_setaffinity` error as the cause.

## Most likely mechanism

The consumer thread's **initial placement core (captured by the premature
`sched_getcpu()`) is not the pinned core.** Two sub-cases, both fixed by this
change and disambiguated by the new log line:

- **(a) Migration lag (scheduler non-determinism).** The pin target is the
  correct `consumer=1`, but `sched_getcpu()` at log time reads the scheduler's
  initial placement (a big core, e.g. 5) before the thread migrates. The
  pre/post-patch difference is then just the scheduler landing the new thread
  on different cores between runs — the pin itself was always correct. If the
  thread is still on the big core when the `consumer_go` burst fires, the PI
  walk timing/geometry is off → `EAGAIN`.

- **(b) `consumer_cpu` resolves to a big core on this SoC.** If the GLK1
  profile's `recommended_consumer_cpu` (or the runtime fallback) is `5` rather
  than `1` on this device, the thread is *correctly* pinned to 5, which breaks
  the intended `0/1` efficiency-core pairing. The native parse
  (`profile/model.h:239`, `runtime_config.cpp:52-64`) is unchanged between the
  two commits and the diff is native-only (no Kotlin), so the GLK1 bytes should
  be identical — but the *effective* value on the device is what the new log
  will reveal.

Either way the thread is not guaranteed to be on the intended core **before the
race window opens**, and the old log could not tell which core was intended
vs. actual.

## What this change does (`src/core/race/threads.cpp`, `consumer_thread`)

- **Force + verify the pin:** after `pin_to_core`, read the mask back with
  `sched_getaffinity`, retry the pin once if the target core is not allowed,
  then `sched_yield()` so the kernel actually migrates the thread to the pinned
  core *before* the thread enters its wait loop and the burst can fire.
- **Accurate log:** now prints the actual CPU, the intended `pinned=` core, and
  the full `allowed=` cpuset, e.g.
  `consumer thread running on cpu=1 (pinned=1 allowed=0-7)`.
- **Field override:** `GL_CONSUMER_CPU=<n>` overrides the profile's consumer
  core for A/B testing on-device (consistent with the existing `GL_*` field
  knobs such as `GL_KEEP_LOCK` / `GL_KERNEL_VBASE`).

The next on-device run's log line disambiguates (a) vs (b):
- `pinned=1 ... cpu=1` → pin is correct and now stable; if the race still fails
  the cause is elsewhere (e.g. the select_stack waiter layout, not pinning).
- `pinned=5` → the profile/runtime is feeding a big core; re-run with
  `GL_CONSUMER_CPU=1` to confirm the pairing is the fix.

## Verification status

This edit is confined to `consumer_thread` startup (pin verify + yield + log +
env override). It introduces **no new global/mutable state**, no new resource
ownership, and does not alter the PI futex/`sched_setattr` trigger sequence or
waiter/owner lifecycle. Per `AGENTS.md`, `src/core/race/` is attack-path code, so a
full gate is still required before this is considered verified:
`tools/cmp_disasm.py` against a confirmed baseline for the 8 attack functions,
a cold-boot device gate, and a gate record. No C/C++ toolchain or NDK was
available in this environment, so the build was not run here; CI will validate
compilation. The change is additive at thread startup and expected to be
disasm-neutral for the compared attack functions, but that must be confirmed by
`cmp_disasm`.
