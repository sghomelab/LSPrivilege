# Pass 6.1 summary — lock-slot zeroess: static verification + fail-closed zero-check

**Outcome.** H1 is settled statically and answered with defense-in-depth. The
slot region `[base+0x2000, +0x2fff]` is **not provably zero**: its source bytes
in the payload image are zero by construction (buffer `[0x2e80, 0x3e7f]` —
`memset` + no stamp of either layout reaches it; documented with the full
landing map in DIAGNOSIS6.md §2), but the kernel-side content depends on the
reclaim handshake's **per-4K-page** landing, which is never verified — and
that granularity is the refinement of H1: every stamp the walk derefs lives in
the chunk's **first** 4K page (`0x000–0xd40`) while the slot region is the
**third**, so page 0 can land (route looks healthy) while page 2 keeps
freed-slab/mm-template content (the observed `+0x5a00` template is another
missed page) — matching the trial-1 mid-walk death exactly. The codebase has
**no kernel-content readback** (inventory in DIAGNOSIS6.md §2.4: enforce,
victim comm/uid verbs, KernelSnitch/perf *address* leaks only), so the runtime
check verifies what the code can actually read back — the payload image
windows that land at the slot — and is fail-closed end to end.

**What shipped:** before any word is deposited, every candidate slot's source
windows (both payload-layout deltas × both chunk copies) are scanned;
nonzero ⇒ `pselect lock_slot_zerocheck=fail off=<slot-relative>` and the next
fresh slot (rotation/budget accounting unchanged), bounded 4 attempts, then
`pselect deposit_check mode=abort va=… class=sprayed reason=lock-slot-nonzero`
and the route fails closed — **never proceeds with a non-zero slot**. On pass:
`pselect lock_slot_zerocheck=ok slot=…` before `pre-select`. W1 flip semantics
byte-identical.

**Commits pushed** (on top of pass6 head `48e64531`; remote head `6477050b`):

| commit | content |
|---|---|
| `7250e798` | DIAGNOSIS6.md §1–§5: trial-1 evidence, static verification (landing map, per-4K-page miss model), readback inventory, design |
| `1656b58e` | code: `pick_lock_slot`/`slot_window_first_nonzero` policy in `write_guard.hpp` + `select_stack_route.cpp` integration |
| `e61d7698` | host tests: zeroess invariant (both layouts materialized) + check-logic vectors (detection/off, rotation, bounded abort, unmapped, empty-draw) |
| `6477050b` | gate evidence + deposit-order proof in disasm (DIAGNOSIS6 §6), DIAGNOSIS5 §6.6 funnel diagram updated |

**Verification evidence** (detail in DIAGNOSIS6.md §6):
- Host tests **25/25** (2 pre-existing non-builders unchanged).
- NDK arm64: exit 0, **zero warnings in touched TUs**.
- `lint-tidy`: **3 findings = baseline**, identical lines on a fresh `48e64531`
  build.
- `cmp_disasm` vs `48e64531`: `owner_thread`/`waiter_thread`/`consumer_thread`/
  `run_main_route_threads` **IDENTICAL (strict)**; `do_kernel5_fake_lock_route`
  and `do_one_write` LAYOUT-SHIFT (shape-equal, 1 address operand each);
  missing multicast workers = LTO parity (script counts as failure — known).
- `select_stack_build_fdsets` order proven in machine code: the deposit store
  loop has exactly one entry edge after all 8 deposit checks and the
  zerocheck; the `lock-slot-nonzero` abort block is reached only from the pick
  region and returns before any store.

**Next boot — what to look for** (full branch table in DIAGNOSIS6.md §5):
1. `lock_slot_zerocheck=ok slot=…` before `pselect pre-select attempt=1/4`;
2. then the pass6 success shape (unwind `before=0 clean=1` ×3, escalation past
   w2, healthy phone, root shell).
3. If `lock_slot_zerocheck=fail …` then `=ok`: the rotation dodged a dirty
   window (check working). If `fail` ×4 + `mode=abort reason=lock-slot-nonzero`:
   systematic source-window encroachment (layout drift) — route fails closed,
   phone survives.
4. **If the death reproduces with `zerocheck=ok`**: the image/stamp variant of
   H1 is refuted — the remaining branch is the per-page landing miss
   (crash #9 class; no in-code readback exists for the landing) or race
   variance; distinguish by same-build cold-boot repetition (identical point ⇒
   escalate to owner: landing verification needs a new read primitive) vs
   variance (H2). This branch is stated explicitly in DIAGNOSIS6.md §5.

**Notes:** the two-window/two-chunk scan is mapping-agnostic (it checks the
slot windows under both landing conventions, so a TCP-profile fallback into
the select route is covered too); each drawn candidate still charges the
44-slot fail-closed budget. Nothing else changed — race code is strict-identical
to the pass6 head per `cmp_disasm`.
