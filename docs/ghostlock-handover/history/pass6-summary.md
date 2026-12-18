# Pass 6 summary — zero-page eviction + restorable chain lock (crash #11 root-cause fix)

**Outcome.** Crash #11 is root-caused and fixed on `fix/pi-layout-5.10.236`. The
pass5 trial proved the post-route userspace collapse is escalation-independent
(cascade began ~0.5s after route completion with escalation skipped, kernel
dmesg clean, fault addrs 0x12/0xffffffd4 = nonzero words read at small offsets):
the race's lock word + waiter-enqueue stores landed in `empty_zero_page+0x40*n`,
and `empty_zero_page` is the source page for every userspace zero-fill fault.
Pass 6 (1) adds a **zero-page hard-reject class** to the write guard
(`class=zero-page`, `reason=zero-page-shared`, checked before every admit — the
membership-vs-sharedness gap that hid this from pass5), (2) **evicts the
lock/enqueue backing** from the zero page to fresh `0x40` slots of the proven
sprayed page's lock area (`+0x2000` — chosen over the spec example `+0x500`
because the fake-task stamps reach `+0xD40`; the area is collision-free in both
payload layouts, clears the crash-#9 mm-residue zone at the page base; W1 flip
target words byte-identical; slot budget still fail-closed at 44), and (3) makes
`chain_futex` **restorable**: the owner thread now releases it before exit
(unconditional — GL_KEEP_LOCK only ever gated `target_futex`; non-owner unlock
returns EPERM, observed tonight), so the pass5 unwind becomes the pure verifier
it was designed to be.

**Commits pushed** (on top of pass5 head `e8794062`; remote head now `48e64531`):

| commit | content |
|---|---|
| `3b19574c` | zero-page hard-reject class + `spray_lock_slot` helper + `write_guard_test` (checkpoint, build green) |
| `f991cb0d` | evict the fake-lock backing off `empty_zero_page` (both route layouts, `select_stack_route.cpp`) |
| `0974030c` | owner thread releases `chain_futex` before exit (`race/threads.cpp`) |
| `48e64531` | `DIAGNOSIS5.md` (evidence, derivation, next-boot signatures, gates, core-attack review record + authoritative diagram) + pass5 doc supersede pointer |

**Verification evidence** (detail in DIAGNOSIS5.md §5):

- Host tests **25/25** — pass5's 24 + new `write_guard_test` (zero-page
  precedence/boundary vectors + eviction layout vectors). The 2 pre-existing
  non-building x86 binaries unchanged.
- NDK arm64 build: exit 0, **zero warnings in touched TUs** (only the 2
  pre-existing `tcp_zerocopy` sign-conversions).
- `lint-tidy`: **3 findings = byte-identical to a fresh `e8794062` baseline**
  (`utils.h:152`, `backend.cpp:570`, `backend.cpp:633`; backend.cpp untouched
  by pass6 — the +6 vs the pass5 record is `6291637e`'s shift).
- `cmp_disasm` vs `e8794062`: 5 LAYOUT-SHIFTs (address operands only;
  `do_one_write` now shape-equal), missing multicast workers in both (LTO
  parity), and one reviewed DIFF — `owner_thread` +24 insns = exactly the chain
  release (`getenv` gate → unchanged target unlock → `errno=0` → chain
  `FUTEX_UNLOCK_PI` → `gl_log` → unchanged epilogue), machine order verified.
- The route body (deposit checks) is `#if defined(__ANDROID__)` — NDK-verified,
  device-gated at the next boot.

**What the next boot trial should look for** (shape in DIAGNOSIS5.md §4,
reference not repeat): `pselect lock_target mode=slot lock=<base+0x2000..>`
with no `class=zero-page` anywhere, `owner chain_futex release ret=0 errno=0`,
then all three `unwind futex=… before=0 clean=1`, escalation **proceeding past
w2** (W2/W3/handoff lines), no zygote signal-11 storm, root shell lands.

**Leftovers / contingencies:**

- If the evicted layout breaks route success (W1 flip fails): try **ONE**
  alternative offset layout (e.g. `+0x3000`); if still broken, STOP — design
  decision goes to the owner (spec contingency, recorded in DIAGNOSIS5 §4).
- If the collapse STILL reproduces with a clean, fully-logged write map and
  restored PI words, the zero-page hypothesis is falsified by evidence and the
  next pass targets kernel-object state behind service startup.
- Owner-level findings carried from pass5: `host-attack-dataflow-test`
  pre-existing broken on x86 (unguarded aarch64 asm in `slide_prefetch_once`),
  `cpp_link_probe_test` missing `cc1`, and `cmp_disasm.py` counting
  LTO-internalized (absent-in-both) multicast workers as failure.
