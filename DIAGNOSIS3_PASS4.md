# Pass 4 — crash #10 root-cause derivation (marble / 5.10.236)

Crash #10 (decisive): `Unable to handle kernel paging request at virtual
address ffffffc08298e000`, `pgd=0000000000000000`, ESR=0x96000005,
`pc rt_mutex_adjust_prio_chain+0x188`, `x27 = x24 = ffffffc08298e000`
(the planted fake lock), Comm `libghostlock.so`, kernel
`5.10.236-android12-9-00003-gfb24cf99ad97-ab14313284`.

## 1. Base-collision derivation

`symbol_image()` (`src/core/kernel/runtime_struct_offsets.h`) computes

```
image VA = KIMAGE_TEXT_BASE (compiled-in, 0xffffffc080000000) + profile offset
```

The profile offsets anchor at `_text = 0xffffffc008000000` (profile header:
"offset.* are offsets from _text (0xffffffc008000000)"). For
`empty_zero_page = 43573248 = 0x0298e000`:

```
crash value   = 0xffffffc080000000 + 0x0298e000 = 0xffffffc08298e000   (unmapped, pgd=0)
intended      = 0xffffffc008000000 + 0x0298e000 = 0xffffffc00a98e000   (profile comment)
delta         = 0x78000000 (1.9 GB) — far outside any arm64 KASLR window
```

The static `KIMAGE_TEXT_BASE` is categorically the wrong domain for this
kernel's observed image region (oops stacks `ffffffc04e403c40`, idle stacks
`ffffffc0081xxxxx`, per-cpu `ffffffc040db5040`, W1 target below).

## 2. Fix: reuse the existing runtime base/slide path

No new hardcoded base. The zero page is resolved through
`addresses.data_alias()` — the exact helper that resolves the W1 SELinux
target (`cve_2026_43499_backend.cpp` `w1()`), the `slide_*` accessors, and
`init_cred` write targets:

```
data_alias(image_va):
    offset = image_va - KIMAGE_TEXT_BASE                (= profile offset)
    if GL_KERNEL_VBASE set:  vbase + offset             (per-boot detected base,
                                                         derived from simpleperf
                                                         report kernel IPs per the
                                                         workspace runbook)
    else:                    (kernel_phys_load + offset - phys_offset)
                             | P0_PAGE_OFFSET           (direct-map alias of the
                                                         physical image bytes)
```

Both branches produce a mapped VA for the same physical `empty_zero_page`
bytes; all-zero semantics of the walk target are unchanged — only the base
arithmetic is corrected.

Touched sites:

| site | before | after |
| --- | --- | --- |
| `select_stack_route.cpp` word-9 (lockzero) | raw `empty_zero_page()` (or hand-rolled `GL_KERNEL_VBASE` addition) | `profile::empty_zero_page_alias()` = `data_alias(empty_zero_page())` + span guard |
| `tcp_zerocopy_route.cpp` `GL_TCP_LOCKOFF` | same raw/hand-rolled pattern | same helper + span guard |
| `lockzero_target_enabled()` | `empty_zero_page() != 0` — never false (image VA ≥ `KIMAGE_TEXT_BASE` always), so a profile *without* the field would plant at `_text` (code) | gate on offset ≠ 0: profile missing → legacy spray page |

New shared helpers in `profile/accessors.hpp` (same pattern as `slide_*()`):
`empty_zero_page_alias()` and `detected_image_span()`.

## 3. Fail-closed guard (`mode=guard`)

Before planting, the candidate must lie in the **detected image span**:

```
img_span = [data_alias(KIMAGE_TEXT_BASE), data_alias(KIMAGE_TEXT_BASE) + 0x10000000)
contains(va) = lo >= DIRECT_MAP_BASE && va >= lo && va < hi
plus the slot rotation bound: zbase <= hi - 0x1000  (max rotation 0x40*63 = 0xfc0)
```

On failure the route logs
`pselect lock_target mode=guard zero=<va> span=[lo,hi) outside detected
image; using spray page`, falls back to `heap.current.fake_lock` (legacy
spray page), and the instrumentation prints `mode=guard`. A wrong-but-mapped
fallback beats a right-but-unmapped panic; `mode=guard` is the safety net
firing (report, not failure). `mode=spray` still means lockzero disabled via
`GL_SEL_LOCKZERO=0/off/no` or a profile without the field.

Why the crash-#10 VA can never pass:

* env set (`vbase=0xffffffc008000000` or the measured `0xffffffc028000000`):
  span `[vbase, vbase+0x10000000)` — `0xffffffc08298e000` is above `hi`;
* env unset: span `[0xffffff8028000000, 0xffffff8038000000)` — the VA is
  outside;
* `data_alias` failure returns 0 → `contains(0)` false (lo-floor check) → guard.

## 4. Static sanity (resolved VA arithmetic)

| run configuration | resolved `zbase` | in span? |
| --- | --- | --- |
| `GL_KERNEL_VBASE=0xffffffc008000000` (slide 0) | `0xffffffc00a98e000` (+ `0x40*n`) — exactly the profile-comment region | yes |
| `GL_KERNEL_VBASE=0xffffffc028000000` (W1-run detected base) | `0xffffffc02a98e000` (+ `0x40*n`) | yes |
| env unset (crash-#10 condition) | `0xffffff802a98e000` (direct-map alias of phys `0xaa98e000`) | yes |
| old code, any config | `0xffffffc08298e000` | **no → `mode=guard`, spray fallback** |

Expected next-boot line (lockzero path):

```
pselect lock_target mode=zero lock=<detected_image_base + 0x0298e000 + 0x40*n>
    fake_lock=<spray> ... lockzero_used=<n> img_base=<base> img_end=<base+0x10000000>
```

i.e. `lock=ffffffc00a98eXXX` when the detected base is the link `_text`
(`0xffffffc008000000`), `ffffffc02a98eXXX` at the measured
`0xffffffc028000000` base — derived at runtime, never hardcoded; never
`ffffffc08298e000`.

## 5. `symbol_image()` consumer audit

| consumer | status | disposition |
| --- | --- | --- |
| `empty_zero_page()` → select word-9 | **defective raw plant (crash #10)** | fixed: `empty_zero_page_alias()` + guard |
| `empty_zero_page()` → tcp `GL_TCP_LOCKOFF` | same defect | fixed: same helper + guard |
| `selinux_enforcing()` → W1 (`backend:673`) | `data_alias(...)` | correct — the path this fix reuses |
| `selinux_enforcing()` → `slide_scan` off math | `x - KIMAGE_TEXT_BASE` → raw offset, re-anchored per branch | correct (offset math, not a plant) |
| `slide_*_image()` ×6 → `accessors.hpp slide_*()` | `data_alias(...)` | correct |
| `slide_init_task()` → select word-8 `task` | `data_alias(...)` | correct |
| `init_cred_image` → multicast repair ×2, `util.cpp` payload layout, `ops.cpp` log | all `data_alias(...)`-wrapped (log prints image + alias) | correct |
| `g_slide_tree_target` / `g_slide_pi_target` | set via `zero_of`/`direct_of` (same branch logic as `data_alias`, honors `GL_KERNEL_VBASE`) | correct |
| `init_task()`, `init_cred()`, `root_task_group()`, `selinux_blob_sizes()`, `security_hook_heads()` | **zero callers** (grep-verified outside the header; `kernel::INIT_*` constants only in test static_asserts) | documented, untouched: image-domain VAs by design; any future adopter must route them through `data_alias()` exactly like `slide_*()` |

`symbol_image()` itself keeps its semantics (profile offset → image-domain
VA, the required input to `data_alias`); the defect was planting its output
as a final VA. Pre-existing, out of scope: `data_alias_checked` returns 0 for
profile-provided absolute image VAs (e.g. `0xffffffc00a7af5e0` cred refs).

## 6. Verification evidence (this pass)

* `make -C src native-host-tests`: 24/24 built test binaries PASS
  (`tcp_zerocopy_route_test`, `cpp_link_probe_test` cannot *build* on x86 —
  pre-existing: ARM `yield` asm / probe, unchanged from pass3).
* NDK build (`ANDROID_NDK_HOME=/home/node/tools/ondk-r30.1`): success; only
  the 2 pre-existing `-Wsign-conversion` warnings in `tcp_zerocopy_route.cpp`
  (same lines as pass3, shifted by the added comment); zero warnings in
  `accessors.hpp` / `select_stack_route.cpp`.
* `make -C src lint-tidy`: pass3-state baseline = 5 findings
  (`select_stack` ×2 [word-9 `0x40*` widening, `getenv` nullability],
  `backend.cpp` ×2, `kernelsnitch/utils.h` ×1). Pass4 = 3 findings, all
  pre-existing and untouched (`backend.cpp:472`, `backend.cpp:526`,
  `kernelsnitch/utils.h:152`); both `select_stack` findings removed (the
  `getenv` one by deleting the hand-rolled env arithmetic, the widening one by
  `static_cast<uintptr_t>(0x40)`); `tcp_zerocopy`/`accessors` clean.
* `tools/cmp_disasm.py` vs a clean pass3-state build
  (`5b9481fd` worktree, same toolchain) — reviewed annotated differences:
  * `owner_thread`, `consumer_thread`, `do_kernel5_fake_lock_route`,
    `do_one_write`: LAYOUT-SHIFT only (address operands; normalized
    instruction text identical) — LTO data/code layout, self-consistent
    relocations.
  * `run_main_route_threads`: SHAPE-DIFF at 2/561 instructions,
    `ldr x0,[x8]` → `ldr x0,[x8,#0x3c0]` — a global moved +0x3c0 in the data
    section (LTO ordering after the code-size delta; same class as pass3's
    0x180 shift); the load address is linker-relocated per build, instruction
    sequence otherwise identical.
  * `waiter_thread`: 1061 → 1129 instructions — reviewed by BL-target diff:
    the select deposit (`select_stack_build_fdsets`) is inlined through
    `RouteController::execute` into this thread in both builds; the delta is
    exactly the intended fix inlined there: `-1 getenv`, `-1 strtoull`
    (hand-rolled word-9 env arithmetic removed), `+2`
    `image_vbase_override` guarded loads (the two new `data_alias` calls),
    `+1 gl_log` (the new `mode=guard` warning), plus benign register-rename
    churn (`w24`↔`w25`) and the `data_alias` bounds/phys arithmetic. Futex
    syscall sequence, deposit word order, and route thread lifecycle are
    unchanged.
  * `multicast_owner_worker`, `multicast_waiter_worker`: missing from **both**
    binaries (LTO-internalized) — pass3 parity, no regression.
* No device run in this pass (owner runs the device gate); expected log and
  `mode=guard` semantics in §4.

## 7. Commits

* `55aafd05` fix(route): resolve empty_zero_page via data_alias with image-span guard (pass4)
* `0e57ab1b` fix(route): resolve GL_TCP_LOCKOFF zero-page via data_alias with span guard (pass4)

(both on `fix/pi-layout-5.10.236`, on top of pass3 `5b9481fd`)
