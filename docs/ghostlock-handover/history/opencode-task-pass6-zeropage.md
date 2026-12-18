# Pass 6 — zero-page eviction + restorable chain lock (root-cause fix for crash #11)

## Evidence basis (tonight's trial, artifacts/pass5-trial1.txt — read §"Device evidence" below before coding)

Single run on marble 5.10.236 (pass5 head cd8c4eb7):
1. Route completed clean (`clean=1/1 success=1`, T+5016ms), `[+] SELinux permissive` reached.
2. Write guard allowed every induced write (`class=image`/`sprayed`; ZERO write-side aborts).
3. Unwind worked as designed: wait/target futex clean; **chain_futex stuck** — word=2147508095
   (0x80005F7F, dead-owner tid + private bit), `FUTEX_UNLOCK_PI` from our main thread → **EPERM
   (errno=1)** because a non-owner cannot unlock a PI futex. Fail-closed: `escalation=skip
   stage=w2 mode=abort reason=futex-unwind-failed`; process exited code=1. **No W2/W3 writes ever issued.**
4. **~0.5s after route completion the userspace collapse cascade began anyway**: system_server
   (pid 2268, android.display tid) Fatal SIGSEGV fault addr **0xffffffd4**; m.android.phone
   HeapTaskDaemon fault **0x12**; then every newly spawned process dies at loader init
   (sigaction+348 / libc exit+28 tombstones ~every 5s through end of capture).
5. Kernel dmesg CLEAN throughout (no panic/oops/stall/lockup lines) — kernel control flow healthy;
   the poisoning is in MEMORY CONTENTS.
6. Owner-confirmed outcomes: the process's controlled exit (code=1) did NOT save the system —
   degradation continued (~2.5 min of service-start failures and crash loops) until the **screen
   went blank (~20:38 SGT, full halt)**. TWO exploit attempts occurred in this single boot; both
   routes completed cleanly and both reached permissive — the app process itself survived each
   (its pages were already faulted in), while freshly-spawning processes kept dying.

## Diagnosis (crash #11 root cause, high confidence)

The race's lock-word + waiter-enqueue stores land in `empty_zero_page + 0x40*n` (the GL lockzero
slots). **empty_zero_page is the source page for every userspace zero-fill fault** (.bss/.data).
After the race, any process touching a freshly-zeroed page receives waiter-node/tree bytes instead
of zeros → field accesses at small offsets fault (0x12, 0xffffffd4 signatures match exactly) →
loader-init deaths cascade system-wide. This is ESCALATION-INDEPENDENT (tonight proved it: cascade
occurred with escalation skipped), timing-exact (onset = route completion), and explains the common
post-route phase of ALL eleven crashes. Pass 5's guard did not catch it because the zero page sits
inside the admitted image span — membership was checked, SHAREDNESS was not.

## Tasks (finish-and-ship; do NOT re-research)

1. **Zero-page hard-reject class** (write_guard.hpp + session classify):
   any target VA within `[zero_page_base, zero_page_base+4096)` → `class=zero-page`, ALWAYS reject
   (`reason=zero-page-shared`), fail-closed, `mode=abort` line. Ordering: zero-page check runs
   BEFORE image-span admit (a zero-page target must never be admitted as `image`). Host test added.
2. **Evict the lock region off the zero page**: move the fake lock word + waiter-enqueue slots to
   the proven sprayed page (already covered by WriteTargetProof). Choose offsets that do not
   collide with existing spray-page usage (tree nodes at +0x100/+0x108, fake_w0 +0x300,
   fake_task +0x400 — e.g. lock area from +0x500 up; keep the slot budget fail-closed as-is).
   CONSTRAINT: W1 flip semantics unchanged — the byte0 store to `request->target` (selinux_state
   alias) stays exactly as-is; only the lock/enqueue BACKING moves. Update lock_target/deposit
   logging keys consistently (pass3/4 keys preserved; values now reflect the new backing).
   If evicted layout breaks route success (W1 flip fails), try ONE alternative offset layout;
   if still broken, STOP and record it in the summary — design decision goes to the owner.
3. **chain_futex restorability**: the race OWNER thread must `FUTEX_UNLOCK_PI(&chain_futex)`
   BEFORE exiting (override the GL_KEEP_LOCK skip for chain_futex specifically — it was the source
   of the dead-owner word). Unwind stays as VERIFIER (expect `before=0 clean=1` on all three words);
   keep skip-and-report if any word still reads nonzero. Rationale recorded in comment: non-owner
   unlock returns EPERM (observed tonight, errno=1).
4. **Verification**: host tests (new zero-page reject test + eviction test + existing suite green);
   NDK arm64 build zero warnings in touched TUs; lint-tidy at baseline; cmp_disasm review of changed
   functions documented in the diagnosis doc.
5. **Docs**: write `DIAGNOSIS5.md` at repo root — crash #11 root cause (the evidence chain above),
   pass-6 changes, and the expected next-boot log shape:
   SUCCESS = all three `unwind futex=` lines `before=0 clean=1`, escalation PROCEEDS past w2
   (W2/W3/handoff lines appear), phone stays healthy (no zygote signal-11 storm), root shell lands.
   FAILURE signatures documented per stage.
6. **Commit after each verified step; push `fix/pi-layout-5.10.236` at the end** (must include all
   new commits). Write `/tmp/gl-path2/pass6-summary.md` (outcome, commits, verification, trial expectations).

RULES: never revert others' changes; keep every instrumentation key intact; if recon exceeds ~20 min
without a commit, checkpoint what you have and continue incrementally.
## Baseline note
Branch head may already be `e8794062` (docs-only commit from an interrupted earlier attempt on another model) — treat it as a valid starting point; do not revert it. Working tree was clean at handover.
