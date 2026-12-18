# Pass 6.1 task — verify/guarantee the evicted lock-slot region is zero at route time

## Context (device evidence, pass6 trial 1, boot 2026-12-17 21:35 SGT)

Pass 6 shipped three fixes (remote head `48e64531`): zero-page hard-reject write
class, eviction of the fake-lock/enqueue backing from `empty_zero_page` to a fresh
slot at sprayed-page `+0x2000`, owner-thread `chain_futex` release pre-exit.

Device trial 1 results (logcat `pass6-log.txt`, phone hard-rebooted mid-route):

- The eviction WORKED at the deposit level:
  `pselect lock_target mode=slot lock=ffffff880fb32000 fake_lock=ffffff880fb30000`
  (lock = page base + 0x2000), all six deposit checks `class=sprayed/image mode=allow`,
  ZERO `class=zero-page` lines, zero write-guard aborts.
- BUT the run died abruptly during the FIRST `pselect pre-select attempt=1/4`:
  last lines were `route setup shift=-2` -> `pre-select attempt=1/4 compact=1 +0ms`
  -> `[route] trigger_diag ... pi_blocked_on=1 elapsed_ms=1059`, then logcat ends
  mid-syscall. No `post-select`, no `route done`, no unwind lines. Phone panicked
  and rebooted (logcat capture stops dead; no graceful-shutdown markers).
- Contrast pass5 trial: route COMPLETED (clean=1/1) twice, then userspace collapsed
  ~0.5s later (the zero-page poisoning we fixed).

## Hypotheses (in priority order)

H1 (systematic): the `+0x2000` slot region of the sprayed page is NOT guaranteed
all-zero at route time. The design comment says "fresh slot of the sprayed page's
lock area, all-zero spray; the walk reads rb_leftmost=0 -> NULL". The collision
check covered fake-task stamps reaching +0xD40, but nobody verified the ZEROESS of
+0x2000..+0x2fff against the actual runtime payload: the same page hosted a leaked
mm_struct template at +0x5a00 this boot, previous sprays wrote templates/stamps
into candidate pages, and `prepare_kernel_page` retried twice before landing.
If any byte in the slot region is nonzero when the kernel's PI walk reads it, the
walk follows a garbage pointer -> oops -> panic. This would reproduce EVERY boot
at the same spot.

H2 (lost race): the race simply landed badly this boot; kernel oops is the normal
failure class. Would NOT reproduce consistently.

Distinguish: H1 predicts repeated identical mid-pre-select deaths; H2 predicts
variance. We need ONE more boot to tell — meanwhile settle H1 statically.

## Your tasks (repo-only, no device needed)

1. **Static verification**: trace the spray payload construction for BOTH route
   layouts. Determine exactly which bytes land at page+0x2000..page+0x2fff at
   route time, including: mm_struct template extent, kernelsnitch stamps,
   fake_task/fake_w0 regions, any reservation/rotation bookkeeping. Answer:
   is the slot region provably all-zero when `mode=slot` is selected? Cite the
   code that guarantees it (or the gap that fails to).
2. **Fail-closed runtime check**: if the guarantee is missing or conditional, add
   a zero-check of the slot region before depositing the route (use whatever
   readback mechanism the codebase already has — kernelsnitch/readback helpers).
   On non-zero: log `lock_slot_zerocheck=fail off=<first-nonzero-offset>` and
   pick the next fresh slot (bounded attempts, fail-closed abort with explicit
   reason if none). Never proceed with a non-zero slot. On pass, log
   `lock_slot_zerocheck=ok`.
3. **Host test**: cover the zeroess invariant + the new check logic (both layouts,
   slot-selection rotation, abort path).
4. **Gates**: full host test suite green (currently 25/25), NDK arm64 build clean,
   lint-tidy at baseline (3 known findings), cmp_disasm reviewed. Commit after
   each deliverable step (doc first, then code, then tests; push last).
5. **DIAGNOSIS6.md**: record the trial-1 evidence, the static verification result,
   what the fix adds, and the next-boot signatures to look for
   (`lock_slot_zerocheck=ok` before `pre-select`; if the death reproduces WITH
   zerocheck=ok, H1 is falsified and the failure is race-variance or a deeper
   layout issue — state that branch explicitly).
6. Push branch `fix/pi-layout-5.10.236`. Do NOT merge anything.

## Constraints

- One hypothesis per change. No speculative refactors.
- Keep W1 flip semantics byte-identical.
- If static analysis proves the slot IS guaranteed zero, do NOT add the runtime
  check anyway ONLY IF you can cite the guarantee precisely; otherwise add it —
  defense-in-depth is cheap here and the cost of a wrong guess is another dead
  boot trial.