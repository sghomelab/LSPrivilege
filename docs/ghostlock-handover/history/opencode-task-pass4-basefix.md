# Pass 4 — resolve fake-lock zero-page VA through the RUNTIME kernel base (crash #10)

You are the coder seat for the GhostLock select_stack race on POCO F5 (marble).
Branch: `fix/pi-layout-5.10.236` (already checked out @ 5b9481fd). Repo root: `/tmp/gl-path2/gl-build`.
Commit AFTER EVERY meaningful step. Push the branch when done. Keep the change surgical
(same scale as pass 3: one file ideally, +tens of lines).

## Ground truth from the device (bugreport-pass3.zip forensics — treat as fact)

Pass 3 made `mode=zero` the default fake-lock target. The device run engaged it
(`lock_target mode=zero` path taken) and panicked IMMEDIATELY at the first PI walk:

```
Unable to handle kernel paging request at virtual address ffffffc08298e000
ESR = 0x96000005 (DABT current EL), WnR = 0 (READ)
[ffffffc08298e000] pgd=0000000000000000   <- NOT MAPPED AT ALL
pc : rt_mutex_adjust_prio_chain+0x188/0x1948
Comm: libghostlock.so   T29879  CPU1  uptime 12943s
x27 = x24 = ffffffc08298e000              <- the planted pointer itself
Call trace: adjust_prio_chain <- adjust_pi <- __sched_setscheduler <- sched_setattr
Code: f9401f9b b8bfc288 11000508 b9000288 (b8bfc368)
```

### The arithmetic that convicts us

- Profile asset comment says: `empty_zero_page = 43573248  # 0x0298e000 -> ffffffc00a98e000`
  i.e. the intended VA is **0xffffffc00a98e000** = base(0xffffffc008000000) + 0x0298e000.
- But `symbol_image()` (src/core/kernel/runtime_struct_offsets.h:23) computes
  `KIMAGE_TEXT_BASE + offset`, and the compiled-in `KIMAGE_TEXT_BASE` is
  **0xffffffc080000000** → produces **0xffffffc08298e000**, which is UNMAPPED (pgd=0).
- Two base conventions collide. The profile offsets were derived against a
  0xffffffc008000000-style base; the code constant adds 0xffffffc080000000.
- 0x78000000 (~1.9 GB) apart — far outside any plausible arm64 KASLR slide window.
  This is not a random-slide problem; the static constant is categorically wrong
  for this kernel's observed image region.

### Evidence the real image region is ~0xffffffc008xxxxxx, NOT 0xffffffc080000000

From the SAME bugreport and the live run log:
- W1 SELinux target detected at runtime this run: `0xffffffc02aa42b90` (BELOW the static base).
- Kernel stack VAs in oopses: `ffffffc04e403c40`, `ffffffc052b9bc40`.
- Per-cpu base: `ffffffc040db5040`.
- All consistent with an image anchored near 0xffffffc008000000 (+ slide), NOT 0xffffffc080000000.

## Your job

1. **Find how the runtime detects the actual kernel base / slide.** The W1 target and the
   `g_slide_tree_target` / `g_slide_pi_target` globals (select_stack_route.cpp:158-160) already
   work off a runtime-detected base. Trace that machinery (`addresses.phys_load()`,
   `data_alias(...)`, `slide_init_task_image()`, whatever resolves image VAs correctly) and reuse
   THE SAME path to resolve `empty_zero_page` — do NOT introduce a new hardcoded base.
   If a helper already converts profile offsets → correct image VAs, use it for the zero page too.

2. **Fix the zero-page target resolution** so `lock_target mode=zero` plants a VA inside the
   REAL mapped image (expected around 0xffffffc00a98e000..f000 region per the profile comment,
   but derived at runtime, not hardcoded). The all-zero semantics that make the walk safe are
   unchanged — only the base arithmetic is corrected.

3. **Add a fail-closed guard.** Before planting the zero-page fake lock, validate the candidate
   VA lies within the detected kernel image span (you have phys_load / image-base info). If the
   candidate is OUTSIDE the span or unmapped-by-convention, log `mode=guard` and fall back to the
   legacy spray-page target instead of panicking the kernel. A wrong-but-mapped fallback beats a
   right-but-unmapped panic every time. Never let a bad VA reach the PI walk.

4. **Audit every other `symbol_image()` consumer** (init_task, init_cred, root_task_group,
   selinux_enforcing, selinux_blob_sizes, …) for the same base-convention defect. They likely
   share it. If they do, fix them via the same runtime-base helper in the same pass; if some are
   already correct, note why. Do not silently leave known-wrong VAs in place.

5. **Keep the instrumentation.** The `pselect lock_target mode=… lock=… fake_lock=… tree_pc=…
   tree_left=… task=… lockzero_used=…` dump must still print, now showing the CORRECTED lock VA.
   Add the detected image base / span to the dump so the next boot's log confirms the base
   resolution directly.

## Verification before you finish

- Build clean (the repo's normal build entrypoint); no new warnings in touched files.
- Static sanity: with the marble profile offsets, your resolved zero-page VA must land in
  0xffffffc00a98e000..0xffffffc00ab8e000-ish (the profile-comment region), NOT 0xffffffc08298e000.
  Write a tiny assertion/log line proving the arithmetic if a unit hook exists; otherwise document
  the expected value in the commit message.
- Commit messages must cite crash #10 and the exact fault VA (ffffffc08298e000) and the corrected
  target. Refs: pass4, crash #10.

## Deliverables
- Branch `fix/pi-layout-5.10.236` pushed (new commit(s) on top of 5b9481fd).
- Summary appended to a new `DIAGNOSIS3_PASS4.md` in the repo root: the base-collision derivation,
  the runtime-base path you reused, the guard logic, and the audited symbol_image() consumers.
- Final commit SHAs reported back.

Expected next-boot log line: `pselect lock_target mode=zero lock=ffffffc00a98eXXX` (in the real
image region) with NO `rt_mutex_adjust_prio_chain` panic. If the guard ever fires you'll see
`mode=guard` — that is the safety net working, report it rather than treating it as failure.