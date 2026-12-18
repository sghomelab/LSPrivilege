# Pass 3 — PI-chain layout repair for marble / 5.10.236 (fake_page+0x10 slot)

You are the coder seat for the GhostLock select_stack race on POCO F5 (marble).
Branch: `fix/pi-layout-5.10.236` (already checked out, based on `fix/eagain-failsafe` @ bdfb0fbd).
Repo root: `/tmp/gl-path2/gl-build`. Commit AFTER EVERY meaningful step (local model runs
have been killed mid-flight before; never leave work uncommitted). Push the branch when done.

## Evidence (from bugreport forensics — treat as ground truth)

Nine kernel panics on 2026-12-17, ALL with the same signature family:

```
Comm: libghostlock.so
pc variants: rt_mutex_adjust_prio_chain+0x188 / +0x3f0,
             rb_insert_color (via adjust_prio_chain+0x5a8),
             rb_erase (via adjust_prio_chain+0x4f4)
Call trace: rt_mutex_adjust_prio_chain -> rt_mutex_adjust_pi
            -> __sched_setscheduler -> __do_sys_sched_setattr -> syscall
Kernel: 5.10.236-android12-9-00003-gfb24cf99ad97-ab14313284
```

The crash is NOT in our trigger/pselect walk. It is the kernel's standard
priority-inheritance maintenance running when a ghostlock thread calls
`sched_setattr` AFTER the race mutated rt_mutex/PI state. The route completes
(`route_done success=1` observed in the run whose log ended in crash #9), then
the NEXT `sched_setscheduler` over the corrupted chain detonates.

### Crash #9 register decode (decisive)

Faulting instruction (arm64, from the oops `Code:` line): `f9401d09` = `LDR x9, [x8, #0x38]`
with **x8 = 0x0000000000000c00**. Preceding instruction `f9400b68` = `LDR x8, [x27, #0x10]`
with **x27 = ffffff88e4a30000** — a page-aligned slab address = our planted fake page.

Sequence: kernel read the 8-byte field at **fake_page + 0x10**, got **0xc00**
(a small non-pointer value), then dereferenced **[0xc00 + 0x38]** → panic at 0xc38.

Note: 0x38 is exactly the `waiter->lock` word offset documented for the flat 5.10
waiter layout in `/tmp/gl-path2/README.md` (task@+0x30, lock@+0x38, prio@+0x40).
So the PI walk very likely read fake_page+0x10 expecting a POINTER (a waiter/task
or rb-tree/list link), got garbage, and then tried `garbage->lock` at +0x38.

Other crash variants fit the same story: NULL@0x0 / NULL@0x8 (zeroed link fields),
garbage paging request `003be23f2a1f03f1` (non-pointer junk in a link slot).
Recurring register values across crashes (#5/#6 and #9 share x19/x5 = ffffff8823222500)
show the corrupted chain lives in a recurring SLUB allocation — deterministic, not random.

## Hypotheses (both converge on the same fix class)

- **(a) Stale geometry:** profile offsets were measured on a 5.10.198-era image;
  on 5.10.236 the struct layouts shifted, so the slot at fake_page+0x10 must hold
  a pointer but our build writes a non-pointer there.
- **(b) Dangling waiter:** the EDEADLK-requeue design leaves a half-removed waiter
  in the rb-tree/list that teardown never cleans; the first post-route `sched_setattr`
  walks into freed memory.

## Your job

1. **Map the writer side.** In `src/core/race/threads.cpp`, `src/core/race/pi_race.cpp`,
   and `src/core/session/runtime_config.cpp`, find every place that builds the fake
   objects (fake_lock / fake_w0 / fake_task / fake page contents) and document byte-offset
   by byte-offset what gets written where, relative to the planted page base. Identify
   specifically what lands at **page+0x10** and **page+0x38** under the current profile
   (`compact_waiter = 1`, `waiter_shift = -2`, `waiter_prio_off = 64`; see
   `/home/node/.openclaw/workspace-main/projects/poco-f5-rooting/profile-pr2.conf`).

2. **Derive the reader side from source.** Fetch/consult the device-exact kernel source
   (AOSP `android12-5.10`, tag `5.10.236_r00` — same vetting done in DIAGNOSIS2):
   `kernel/rtmutex.c` (`rt_mutex_adjust_prio_chain`, `rt_mutex_adjust_pi`),
   `include/linux/rtmutex.h` (`struct rt_mutex_waiter`, `struct rt_mutex_base`),
   and the relevant `task_struct` fields (`pi_waiters`, `pi_top_task`, `pi_blocked_on`).
   Determine EXACTLY which fields the PI walk reads starting from a waiter node —
   in order — and what type/value each must hold. Cross-check the README's flat-5.10
   offsets (task@+0x30, lock@+0x38, prio@+0x40) against the 5.10.236 tag; report any drift.

3. **Fix the mismatch.** Depending on what you find:
   - correct the field layout our writer produces (offsets/values at +0x10 etc.), OR
   - make teardown leave the PI chain self-consistent (remove/demolish the requeued
     waiter from the rb-tree before any further `sched_setattr`), OR both.
   Keep the change minimal and surgical. Do NOT redesign the race.

4. **Instrument for verification.** Add key=value diagnostic dumps (same style as the
   existing `requeue_diag` / race-state dumps) that print, at route-setup time, the
   exact values written to page+0x10 / page+0x38 / the waiter link slots, and at
   teardown time whether the dangling waiter was removed. The next device run must
   be able to confirm the fix from logs alone.

5. **Build check.** `./gradlew :app:assembleRelease` (or the repo's established build
   command) must pass. Unit tests if the repo has them for the touched modules.

## Reference material (read first)

- `/home/node/.openclaw/workspace-main/projects/poco-f5-rooting/DIAGNOSIS3.md` — full forensics
- `/tmp/gl-path2/README.md` — cupid working-patch context incl. flat-5.10 waiter layout
- `/tmp/gl-path2/ghostlock-cupid-working.patch` — the five-fix reference patch
- `DIAGNOSIS.md`, `DIAGNOSIS2.md` in repo root — earlier passes' findings
- Upstream discussion: https://github.com/LSPosed/LSPrivilege/issues/1008 (comment 7794990851 has the crash table)

## Constraints

- You author ALL code. Do not ask me to write it.
- No device testing by you — Hajar/owner handle on-device runs.
- Do not touch CI config, version numbers, or unrelated modules.
- Commit messages: conventional commits, reference "pass3" and the crash #9 evidence.
- Final deliverable: pushed branch + a summary (what was wrong at +0x10, what you changed,
  what the next boot's logs must show to confirm). Write the summary to
  `/tmp/gl-path2/pass3-summary.md`.