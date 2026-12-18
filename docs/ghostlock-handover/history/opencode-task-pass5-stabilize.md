# Pass 5 task — post-W1 stabilization: validate writes, unwind manipulated state, fail-closed

Repo: /tmp/gl-path2/gl-build · Branch: fix/pi-layout-5.10.236 (head 3e928bfa) · Kernel: marble 5.10.236-android12-9-00003

## Device evidence (2 freezes, deterministic position)
Both boots: exploit runs, PI route completes CLEAN (`route done success=1 clean=1/1`,
`[T+8516ms] PI route done`, `[+] SELinux permissive` is the app's LAST UI line), then
within seconds the phone dies: UI frozen, NO kernel panic, NO oops, NO RCU-stall
(kernel.panic_on_rcu_stall=1 armed and never fired), NO lockup-detector output, empty
pstore, no MIUI kpanic record. Post-mortem dmesg (37 min) shows a userspace collapse
cascade instead:
- EVERY newly-spawned process dies at loader init: SIGSEGV PC=0 inside linker
  `call_constructors` → `__libc_preinit_impl` → `sigaction` (tombstone_30 backtrace)
- `netd`: SIGABRT `FORTIFY: pthread_mutex_destroy called on a destroyed mutex`
- `ipacm`, audio HAL: SIGSEGV fault addr 0x8
- init restart loop ~every 5 s; audit_lost ≈ 600k + rate-limit exceeded; binder
  undelivered transactions / dead targets
- SELinux REMAINED permissive throughout (avc ... permissive=1 lines persist) ⇒ kernel
  exploit state alive; damage is elsewhere
Death-at-loader-init in every fresh process ⇒ corruption of state INHERITED by all
processes (zygote template / shared mappings) or of kernel objects behind service
startup. Not a per-process bug.

Pass 4 context that WORKS and must be preserved: zero-page target resolved via
data_alias/runtime-detected base; span guard logged `img_base=ffffff8028000000
img_end=ffffff8038000000`; `lockzero_used=1`; KASLR slide handled (delta=0x28000000,
direct-map alias addresses ffffff80...). Route completion itself is stable.

## Hypotheses to address (in order)
- H-A: code executed AFTER the permissive flip (cred/root escalation stage or anything
  else in the post-route sequence) performs an unchecked kernel write that trashes
  shared inherited memory or critical kernel objects.
- H-B: residual manipulated rt_mutex/PI waiter state from W1 deadlocks or misroutes
  the NEXT system-wide futex/PI operation (mass binder/audit contention suggests it).
- H-C: write targets computed off the direct-map alias base (ffffff80..., aliases ALL
  physical RAM incl. user pages) land on user-page aliases unintentionally.

## Required changes
1. TRACE: enumerate every kernel write and every futex/syscall op our threads perform
   from route completion through the end of the run (post-flip stages included). Produce
   the list as a doc comment or short markdown section in the repo docs.
2. VALIDATE: every kernel write target passes a range check BEFORE the write. Reuse the
   Pass 4 span-guard pattern. Additionally classify each target: image-text / data /
   direct-map-alias / sprayed-page / other. Any target classified direct-map-alias that
   is NOT provably within the intended struct region must be REJECTED (fail-closed).
3. UNWIND: before the escalation stage proceeds, restore the manipulated
   rt_mutex owner/waiter chain and futex word(s) to their pre-exploit state (or at least
   a self-consistent state the kernel can walk safely). If restoration cannot be made
   safe-with-certainty, make the escalation stage skip-and-report instead of proceeding.
4. FAIL-CLOSED ABORT: any failed validation ⇒ abort the current stage, log
   `mode=abort va=<hex> class=<class> reason=<short>`, and NEVER issue the write.
5. INSTRUMENT: log VA + length + class for EVERY kernel write (key=value style matching
   existing instrumentation). Goal: the next boot trial yields a complete write map even
   if the phone still hangs — that map is the diagnostic payload we need.
   IMPORTANT: the app's UI log view dies with the UI on hang — every instrumentation line
   MUST also be emitted via __android_log_print (tag e.g. "GhostLock") so it survives in
   logcat buffers. Verify the existing route/spray lines already do this; if any only go
   to the UI view, mirror them too.
6. Keep all Pass 3/4 instrumentation keys intact (additive only).

## Gates (same standards as Pass 4)
- Host tests pass (baseline: 24/24; the 2 non-building x86 binaries are pre-existing).
- NDK arm64 build succeeds; zero NEW warnings in touched files.
- lint-tidy: no new findings vs Pass 4 baseline (3 pre-existing).
- Commit after EACH working step (do not batch). Push branch when gates green.

## Style constraints
- Code first, minimal recon: you already know this codebase from Pass 3/4. Scope the
  trace to src/core/route/select_stack_route.cpp, the W1 stage, the backend
  (cve_2026_43499_backend.cpp) post-route path, and whatever escalation stage follows.
- Do NOT change the W1 success path semantics; this pass adds safety around it.
- Summary at /tmp/gl-path2/pass5-summary.md when done: what was traced, what validates,
  what unwinds, expected next-boot log shape.