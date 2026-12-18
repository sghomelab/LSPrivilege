# Pass 3 — PI-chain / fake-object layout repair (marble / 5.10.236)

Branch: `fix/pi-layout-5.10.236` (pushed to origin), based on `fix/eagain-failsafe` @ bdfb0fbd.
Commits: `99181cb4` (docs, root-cause), `5b9481fd` (fix + instrumentation).
Repo: `/tmp/gl-path2/gl-build`. Full derivation: `DIAGNOSIS3_PASS3.md` at repo root.

## 1. What was wrong at page+0x10

Crash #9 (the route-completing run, mid-W2 attempt 2/15) is:
`rt_mutex_adjust_prio_chain+0x3f0`: `LDR x8,[x27,#0x10]` → x8 = 0xc00, then
`LDR x9,[x8,#0x38]` → fault at 0xc38. x27 = ffffff88e4a30000 (a 32 KB-aligned
slab address = the **fake lock at the reclaimed page base**).

Two facts pin it down:

1. **The field at +0x10 is `rb_leftmost`** of the flat 5.10 `rt_mutex`
   (wait_lock@+0x00, rb_root@+0x08, **rb_leftmost@+0x10**, owner@+0x18). The
   two-instruction sequence is the inlined `rt_mutex_top_waiter(lock)` =
   `rb_first_cached(&lock->waiters)` (a direct `[lock+0x10]` load, no loop)
   followed by `BUG_ON(w->lock != lock)` (reads `[w+0x38]`). With
   `rb_leftmost = 0xc00` (a small non-pointer), the BUG_ON deref `[0xc00+0x38]`
   panics.

2. **The waiter field offsets are correct (no layout drift).** The 5.10 flat
   `rt_mutex_waiter` (tree@+0x00, pi_tree@+0x18, task@+0x30, lock@+0x38,
   prio@+0x40, deadline@+0x48) matches what the writer plants. So the crash is
   **not** a struct-offset bug — it is stale data at the lock.

**Root cause:** the fake lock sits at the reclaimed page base (`fake_lock =
payload_base + LOCK_OFF(0xe80) = base`). The spray zeros the fake-lock header,
but the page-reclaim handshake is **not reliable**: the developer already
VM-measured "stamps [are] absent from the leaked page; its base holds the mm
template" (the `GL_SEL_LOCKZERO` comment in select_stack_route.cpp). When the
page base holds mm-template residue, `[base+0x10]` (rb_leftmost) is nonzero
(0xc00) instead of 0.

The trigger is the consumer thread's `sched_setattr` on the waiter tid
(threads.cpp: "trigger = the nice change alone"): that call walks the
waiter's `pi_blocked_on` chain — which dangles at the poisoned stack waiter
**by design** (the `FUTEX_CMP_REQUEUE_PI` EDEADLK leaves it) — and erases
through the fake lock to perform the write. The route's own attempt 2 rebuilds
a fresh page; that page's base was unstamped, so the trigger walked
`[base+0x10] = 0xc00` → panic. This is "route succeeds (attempt 1), state left
inconsistent, next setaff kills" (DIAGNOSIS3). The recurring SLUB object
(fffff8823222500 in x19/x5 across all 9 crashes) confirms the reclaimed page is
a reused slab object whose prior occupant left the template at the base.

**Rejected fix:** a post-race "ghost disarm" to clear the dangling
`pi_blocked_on`. It runs after the trigger already fired (too late), and the
dangling `pi_blocked_on` is the intended write mechanism — clearing it would
break the write primitive. (An initial draft of this was written and reverted.)

## 2. What changed

`src/core/route/select_stack_route.cpp` (+36 −2):

- **Default the fake-lock target to `empty_zero_page`.** The existing
  `GL_SEL_LOCKZERO` mechanism already pointed `waiter->lock` (word 9) at
  `empty_zero_page` — **all-zero by definition** — but was gated behind an env
  override and never enabled on marble. New helper
  `lockzero_target_enabled()` returns true when the profile provides
  `empty_zero_page` (marble's 5.10.236 profile sets it:
  `ffffffc00a98e000`) unless `GL_SEL_LOCKZERO=0`/off/no forces the legacy
  spray-page target for debugging. Word 9 and `lockzero_exhausted()` now key off
  this single gate.
- **Why it is safe:** with the zero page, `wait_lock`=0 (trylock ok),
  `rb_leftmost`=0 (top_waiter returns NULL → **no BUG_ON deref**), `owner`=NULL
  (owner-NULL exit), and the walk proceeds to the erase. The actual data write
  (`*(TARGET)=VALUE`) still lands on the real target; the in-lock tree writes
  land in the zero page (harmless numbers). A fresh 0x40 slot per route
  invocation (64-slot rotation, budget 44) keeps the walk off slots dirtied by
  earlier invocations.
- **Instrumentation:** `select_stack_build_fdsets` now logs the exact values
  placed in the fd_set so a device run confirms the fix from logs alone.

No new env var, no race redesign, write-primitive geometry unchanged. The
change is native-only; the Kotlin side is untouched.

## 3. What next boot's logs must show

On every select attempt, the new route-setup line must read `mode=zero`:

```
pselect lock_target mode=zero lock=<ffffffc00a98e000 + 0x40*n> fake_lock=<spray base>
    tree_pc=<VALUE> tree_left=<TARGET> task=<init_task alias> lockzero_used=<n>
```

- `mode=zero` + `lock=` in the `ffffffc00a98e000..ffffffc00a98f000` range proves
  the walk's fake-lock target is the all-zero page (the fix is active). The
  walk then reads `[lock+0x10] = 0` (NULL) and **cannot** hit the BUG_ON deref.
- `lockzero_used` should climb monotonically (one fresh 0x40 slot per attempt)
  and stay ≤ 44 for a clean run; if it exhausts, the route fails cleanly and the
  stage retry relaunches (not a panic).
- **No kernel panic** in `rt_mutex_adjust_prio_chain` / `rt_mutex_top_waiter`
  across W1+W2+W3. The existing `trigger_diag` / `requeue_diag` / `route_done`
  dumps (from the prior pass) continue to record the race state.

If a run instead shows `mode=spray` (i.e. `empty_zero_page` was not picked up,
or `GL_SEL_LOCKZERO=0` was set), the fix is not active and the crash vector
remains — treat that as a profile/wire issue, not a race issue.

## 4. Build / verification evidence

- **Host:** `make -C src native-host-tests` — my file compiles clean; all 24
  runnable host tests PASS (incl. `select_stack_route_test`,
  `route_policy_test`, `pi_race_test`). Two pre-existing environment failures,
  unrelated to this change: `tcp_zerocopy_route_test` (ARM `yield` inline asm
  cannot assemble on x86) and `cpp_link_probe_test` (host `cc1` not
  executable). Both fail identically on baseline bdfb0fbd.
- **NDK:** `make -C src ghostlock` (aarch64-linux-android35, -O2 -flto,
  `-Wall -Wextra -Wconversion -Wsign-conversion`) — links
  `build/native/ghostlock`. `select_stack_route.cpp` compiles with **zero
  warnings**. The only 2 warnings are pre-existing in
  `tcp_zerocopy_route.cpp` (`GL_TCP_LOCKOFF` block, `-Wsign-conversion`), in a
  file unmodified from bdfb0fbd — out of scope (no unrelated-module changes).
- **cmp_disasm (8 attack functions):** built a bdfb0fbd baseline in a worktree
  and compared `python3 tools/cmp_disasm.py <baseline> build/native/ghostlock`.
  Result: the 8 functions (`owner_thread`, `waiter_thread`, `consumer_thread`,
  `run_main_route_threads`, `do_kernel5_fake_lock_route`, `do_one_write`,
  `multicast_owner_worker`, `multicast_waiter_worker`) are **logically
  unchanged**. The reported LAYOUT-SHIFTs and one SHAPE-DIFF in
  `run_main_route_threads` are a **pure LTO layout shift**: my added code moved
  the .data section by 0x180, so global-access immediates shift uniformly
  (verified: `heap+0xc08`→`+0xa88`, `0x4a000+0xe80`→`+0xd00`, all Δ=0x180). A
  normalized (offsets+symbols stripped) diff of the whole function is identical
  except the next symbol's header address. The attack code and its resource
  prep/reclaim order are unchanged → invariant holds.
- **`gradlew :app:assembleRelease`** could **not** be run: this sandbox has no
  JDK (only a minimal JRE, no `javac`), so Kotlin compilation is impossible
  here. This change is native-only and the Kotlin sources are untouched, so the
  full app would package the same verified native binary. **Owner must run the
  full `./gradlew :app:assembleRelease` + device gate before merging.**

## 5. Device gate (owner-run)

Per AGENTS.md, an attack-critical change requires a device gate before the
profile is marked supported. Owner steps:
1. Cold boot, fixed CPU pair, single route (select_stack), KernelSU not loaded.
2. Run the exploit to completion (W1+W2+W3).
3. Confirm the `pselect lock_target mode=zero` lines and **no panic**.
4. Archive the result under `docs/analysis/device-gates/` (format per
   documentation-standards.md). `KERNEL-PANIC-01` is a known env/timing flake —
   a causal claim needs same-build cold-reboot repro, not a single panic.
