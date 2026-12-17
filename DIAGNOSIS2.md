# Requeue `errno=35` on marble — diagnosis (POCO F5 / marble, 5.10.236-android12-9)

Symptom: every exploit attempt on the POCO F5 (marble, SM7475, HyperOS 3,
kernel `5.10.236-android12-9`) logs

```
[route] CMP_REQUEUE_PI ret=-1 errno=35; waiting route_done
```

and then the box panics and reboots (8/8 launches), well before the
`route_done` wait times out. The upstream reference (filipnavara config on a
5.10.136 device, "cupid") succeeds ~55% per launch and **exits cleanly** on
failure, which is what makes many relaunch trials possible per boot.

This note separates confirmed source-level facts from hypotheses. Kernel
citations are against the device-exact AOSP source: `android12-5.10` at
`bbe79bedd1` ("Merge tag 'android12-5.10.236_r00'"), file
`kernel/futex/core.c` (4071 lines, byte-identical to the extracted
`futex_device.c`) and `kernel/locking/rtmutex.c`.

## 1. Errno correction: 35 is EDEADLK, not EAGAIN (confirmed)

On all Linux architectures relevant here, `EAGAIN = 11` and `EDEADLK = 35`.
The observed `errno=35` is therefore `-EDEADLK`. This matters because the two
errors come from different kernel paths with opposite meanings for this
exploit:

- `-EAGAIN` is what `futex_requeue()` returns when the requeue **precondition
  failed** — the cmpval check at `futex/core.c:2027-2030`:
  `if (*uaddr != cmpval) return -EAGAIN`. That would mean `wait_futex` held a
  nonzero word when the requeue fired.
- `-EDEADLK` is what the requeue's **PI chain walk** returns when it detects a
  cycle. Per the design comment at `src/core/race/threads.cpp:90-96`, that is
  the *intended* outcome of the patched arming order: the error path of the
  proxy lock then calls `remove_waiter()` in the requeuer's context, which
  clears the *requeuer's* `pi_blocked_on` instead of the proxied waiter's —
  leaving the waiter's `pi_blocked_on` dangling at its stack waiter, exactly
  the state the trigger walk needs.

So on this codebase, `ret=-1 errno=35` is the requeue **doing its job**. The
failure on marble is downstream of the requeue, not the requeue itself.

## 2. Syscall mapping and preconditions (confirmed)

`src/core/race/threads.cpp:223-225`:

```c
long rq = support::futex_op(&wait_futex, FUTEX_CMP_REQUEUE_PI, 1,
                            reinterpret_cast<void *>(1), &target_futex, 0);
```

maps to `futex(FUTEX_CMP_REQUEUE_PI, nr_wake=1, nr_requeue=1 /* utime→val2 */,
uaddr2=&target_futex, cmpval=0 /* val3 */)`. Preconditions in
`futex_requeue()` (`futex/core.c`):

1. cmpval check `*wait_futex == 0` (line 2027). **No code in the repo ever
   writes a nonzero value to `wait_futex`** — it is reset to 0 in
   `PiRace::reset()` (`src/core/race/pi_race.cpp:14`) and otherwise only the
   two futex ops touch it. The waiter parks expecting `val=0`
   (`threads.cpp:48`). The word stays 0 until process exit: nothing clears it
   (there is no `FUTEX_UNLOCK_PI`/`FUTEX_WAKE` on `wait_futex` anywhere). So
   the cmpval path cannot fire here, and `-EAGAIN` from the cmpval check is
   ruled out for the observed launches.
2. The waiter's `futex_q` must be in the `wait_futex` hash without a
   `pi_state` (`threads.cpp:48` parked it via `FUTEX_WAIT_REQUEUE_PI`;
   `futex/core.c:2129-2134` would return `-EINVAL` otherwise).
3. `target_futex` must be a live PI futex owned by the owner thread:
   `owner_thread` takes it first (`threads.cpp:78`), so `lookup_pi_state()`
   (`futex/core.c:2060-2069`) succeeds and the requeuer proxies the lock for
   the waiter.

## 3. The EDEADLK mechanism, step by step (confirmed)

With the owner already holding `target_futex` **and** — since ad5521a7 —
`chain_futex` (owned by the waiter thread, taken at `threads.cpp:97` before
the requeue):

1. `futex_requeue()` calls `rt_mutex_start_proxy_lock(&pi_state->pi_mutex,
   this->rt_waiter, this->task)` (`futex/core.c:2172-2175`) — the requeuer
   (main thread) starts the acquisition *on behalf of the waiter thread*.
2. `rt_mutex_start_proxy_lock()` → `__rt_mutex_start_proxy_lock()` →
   `task_blocks_on_rt_mutex(lock, waiter, task=waiter_thread)`
   (`rtmutex.c:927-966`): enqueues `rt_waiter` (embedded in the **waiter's
   stack** `futex_q`, `futex/core.c:3197-3200`) on the target pi_mutex and
   sets `waiter_thread->pi_blocked_on = &rt_waiter` (`rtmutex.c:962`).
3. The owner is itself blocked on `chain_futex`, whose owner **is the waiter
   thread**. The chain walk `rt_mutex_adjust_prio_chain()` reaches
   `chain_futex` and the deadlock test fires: `rt_mutex_owner(lock) ==
   top_task` (the walk was started *for* the waiter thread) —
   `rtmutex.c:603-610` → `ret = -EDEADLK`, walk stops immediately.
4. On failure, `rt_mutex_start_proxy_lock()` calls
   `remove_waiter(lock, waiter)` (`rtmutex.c:1813-1815`).
   `remove_waiter()` dequeues the node and clears
   **`current->pi_blocked_on`** — here `current` is the *requeuer*
   (`rtmutex.c:1077`), not the proxied waiter. The waiter thread's
   `pi_blocked_on` is left pointing at its own (about-to-die) stack waiter.
5. Back in `futex_requeue()`, the nonzero return breaks the requeue loop
   without calling `requeue_futex()` (`futex/core.c:2181-2191`): the waiter's
   `futex_q` stays in the `wait_futex` hash, `ret = -EDEADLK` is returned to
   userspace. The waiter is never woken by the requeue; it only wakes on its
   own `FUTEX_WAIT_REQUEUE_PI` timeout (`race_route_wait_ms`, 1000 ms in
   `execution-tuning.conf`).

Residual state on the waiter thread after step 5 — this is the poison the
trigger consumes:

| item | value |
| ---- | ----- |
| `waiter_thread->pi_blocked_on` | `&q.rt_waiter` (waiter's stack frame, detached from all trees) |
| `q.rt_waiter` fields | `task=waiter_thread`, `lock=target pi_mutex` (set at `rtmutex.c:957-959`, not cleared) |
| waiter's `futex_q` | still parked on `wait_futex` hash, until its 1 s timeout |
| `wait_futex` word | 0 (untouched) |
| owner thread | holds `target_futex` + `chain_futex`, sleeping in its stop-loop |

## 4. The 198 → 236 kernel delta is irrelevant to this path (confirmed)

The marble profile's offsets were measured from the OS1.0.13 image
(`5.10.198-android12-9`, profile `5.10.198-…-ab11136126.conf`, commit
d4c9afe2); the device now runs `5.10.236-android12-9`. Diffing the three
device-era snapshots (`18cd39b706` = 5.10.136_r00, `1289e04b48` =
5.10.198_r00, `bbe79bedd1` = 5.10.236_r00):

- `kernel/futex`: 198 → 236 contains **only** the no-MMU `key->private.mm`
  fix (unrelated on an MMU device). 136 → 198 contains the robust/pi
  OWNER_DIED wake refinement (also not on the requeue path).
- `kernel/locking/rtmutex.c`: 136 → 198 is **identical**. 198 → 236 only
  changes `rt_mutex_handle_deadlock()`'s signature (gains a `lock` parameter)
  plus a `raw_spin_unlock_irq(&lock->wait_lock)` in `__rt_mutex_slowlock()` —
  a path this exploit never takes (our failure is in
  `rt_mutex_start_proxy_lock`, not `__rt_mutex_slowlock`).

Conclusion: the futex/rtmutex *code* of the requeue, the poisoning and the
trigger walk is functionally the same on the working 5.10.136 reference, the
profile-source 5.10.198 and the current 5.10.236. The marble panic cannot be
attributed to a kernel code difference between those builds.

## 5. Why it panics on marble and not (deterministically) on cupid (hypotheses)

The trigger is the consumer's `sched_setattr(waiter_tid, nice)`
(`threads.cpp:185`), which runs `pi_update_task(waiter)` →
`rt_mutex_adjust_prio_chain()` starting at the dangling
`pi_blocked_on`. The walk then treats the dead stack waiter as a live tree
node and performs the erase/relink through the payload page — the arbitrary
write. For the walk to *panic* instead of *write*, one of the pointers it
dereferences must be wrong. Ranked hypotheses:

- **H1 — stale geometry (most consistent with the evidence).** The profile's
  route geometry (SLUB stride, `mm_struct` layout, `task_struct` offsets) was
  measured from the older 5.10.198 image. The current HyperOS 3 / 5.10.236
  image can carry a different CONFIG (kernel struct sizes, SLUB tuning,
  panic hardening such as `panic_on_rcu_stall`), shifting where
  `fake_lock`/`fake_w0` land relative to the live `mm_struct` chain. A
  one-field offset makes the walk chase garbage → panic. This is exactly the
  failure mode the payload comments warn about for unstamped words
  (`src/core/support/util.cpp:342-347`, "the watchdog reboots").
- **H2 — hardware/timing.** If the 5.10.136 ~55% reference ran on a
  different SoC, the CPU pair / scheduler timing that makes the race land
  could differ on SM7475; a race that lands "too early/too late" changes
  which kernel state the trigger walk sees.
- **H3 — firmware hardening.** Newer POCO firmware may enable RCU-stall or
  lockup panic thresholds that turn a slow/garbage walk into a reboot instead
  of a benign error.

Discriminating them needs: (a) re-measuring the marble geometry from the
**current** image with `tools/extract_rs` and diffing against the 5.10.198
profile values; (b) capturing the panic text from `dmesg`/pstore on the next
failed launch. Both are field steps; neither is possible from this tree.

## 6. What the fail-safe (goal A) does and does not fix (confirmed)

The process currently sits up to `route_done_timeout_ms` = 300000 ms
(5 min, `src/core/profile/model.h:244-248`, `execution-tuning.conf:17`)
before `fail_stop_dirty_race()` (`src/core/support/util.cpp:49-56`) exits it
with code 70. On marble the panic at ~1 s (trigger walk) beats that deadline
every time, so the planned fail-safe **cannot prevent this panic** — it
eliminates the *non-panic* stall class (route stalls, e.g. the Shizuku
log-pipe backpressure case in TODO(pi-timeout-01)): the wait default will be
12 s (profile-tunable), and the timeout branch will log a machine-readable
race-state line and exit the process (code 70) without ever reaching the
W1/W2/W3 write stages. Clean, fast failure is what enables relaunch trials
in the first place — a prerequisite for collecting the field evidence in §5.
