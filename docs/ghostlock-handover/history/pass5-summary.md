# Pass 5 summary — post-W1 stabilization (trace / validate / unwind / fail-closed)

**Outcome.** All pass-5 work is implemented, verified, committed, and pushed
to `fix/pi-layout-5.10.236`. The pass adds: a
fail-closed write guard (`src/core/attack/write_guard.hpp` +
`ExploitSession::classify_write`/`write_proof`) classifying every induced
kernel write target (sprayed page / detected image span / proven child-task
struct region / unproven direct-map-alias→reject / other→reject) with
`mode=abort va= class= reason=` logging and no write ever issued on reject;
deposit-time validation of all six address-bearing select words (H-C net for a
stale/reclaimed `fake_right`); a pre-escalation UNWIND that restores the three
race futex words to 0 via the kernel's dead-owner `FUTEX_UNLOCK_PI` fixup and
skips-and-reports (`escalation=skip stage=w2 mode=abort`) if any word will not
read back 0 (H-B net; `GL_KEEP_LOCK` override is logged); and a logcat mirror
inside `gl_log` (tag `GhostLock`, `-llog`) so every instrumentation line —
all pass3/4 keys kept intact, plus additive `va=/len=/class=` — survives UI
death.

**Commits pushed** (on top of pass4 head `3e928bfa`):

| commit | content |
|---|---|
| `a64cbc19` | trace doc: every kernel write + futex/syscall op, route completion → end of run (DIAGNOSIS3_PASS5.md §1–§5) |
| `6f6cee45` | implementation: write guard + proof arming, funnel validation, deposit checks, multicast fast-repair check, unwind, logcat mirror, host shim/stub wiring |
| `6291637e` | fix: explicit `GL_KEEP_LOCK` override line in the unwind log |
| `cd8c4eb7` | docs: verification evidence + `cmp_disasm` review |
| `e8794062` | docs: core-attack-code review record (ownership table, UAF, cleanup order, disasm order evidence) + L-level stage-flow diagram |

**Verification evidence** (full detail in DIAGNOSIS3_PASS5.md §6):

- Host tests: **24/24 pass**; 2 pre-existing non-building x86 binaries
  (unchanged from pass4: `tcp_zerocopy` aarch64 `yield` asm, `cpp_link_probe`
  missing `cc1`).
- NDK arm64: `make -C src ghostlock` exit 0, **zero warnings in touched TUs**
  (only the 2 pre-existing `tcp_zerocopy` sign-conversions).
- `lint-tidy`: **3 findings = pass4 baseline** (same two backend findings
  line-shifted by the insertions, `kernelsnitch/utils.h:152` unchanged).
- `cmp_disasm` vs fresh `3e928bfa` build: 5 LAYOUT-SHIFTs (address operands
  only), missing multicast workers in both (LTO parity), and one reviewed
  SHAPE-DIFF on `do_one_write` (= `attack_write<SelectPolicy>`): head = the
  intended classify + write-map log + fail-closed abort; tail (prepare →
  route → status) unchanged in content and order; all
  `g_exploit_session` member offsets verified identical (the one +0x10 delta
  is the `.bss` static right after the session, pushed by the 16-byte
  `write_proof` field).
- Note: the host data-flow harness (`host_attack_dataflow-test`) is
  pre-existing broken on x86 (unguarded aarch64 asm in `slide_prefetch_once`,
  present at pass4); not part of the 24-test gate. Its new WIP dependencies
  (futex shim constant + `futex_op` stub) are wired and syntax-checked.
- Core-attack-code review record (AGENTS.md mandate) in
  DIAGNOSIS3_PASS5.md §8: Rust-style ownership/lifecycle table for every
  touched object, UAF check (pass5 allocates/frees nothing; the exploit
  primitives are narrowed, never extended), cleanup-order check (unwind at
  the post-join / pre-escalation boundary in all 4 `run<M>` instantiations,
  verified in disasm; existing prep/recovery order byte-preserved), and an
  L-level Mermaid stage/flow diagram of the new unwind boundary and the
  fail-closed funnels.

**Next boot trial.** Look for the log shape predicted in
DIAGNOSIS3_PASS5.md §5 (reference, not repeated here): the `=== <stage> ===`
lines now carry `va=/len=/class=`, one `pselect deposit_check name=… va=…
len=8 class=… mode=allow` line per address word, `unwind futex=… before=…
after=0` lines after the W1 route, and — only if the guard catches something —
`mode=abort va=… class=… reason=…` with the stage stopping before any write.
All of it is now mirrored to logcat (tag `GhostLock`), so the write map
survives even if the phone collapses again. If the userspace-collapse cascade
still reproduces with a clean, fully-logged write map and restored PI words,
H-A (an unchecked write) is falsified by evidence and H-B (residual PI state)
is narrowed to the rt_mutex-chain invariants documented in §3, pointing the
next pass at kernel-object state behind service startup rather than at the
write path.
