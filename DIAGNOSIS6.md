# Pass 6.1 — lock-slot zeroess: static verification + runtime zero-check

## 1. Trial-1 evidence (pass6 head `48e64531`, boot 2026-12-17 21:35 SGT)

Logcat `pass6-log.txt`; phone hard-rebooted mid-route.

* Eviction WORKED at the deposit level:
  `pselect lock_target mode=slot lock=ffffff880fb32000 fake_lock=ffffff880fb30000`
  (lock = page base + 0x2000), all six deposit checks `class=sprayed/image
  mode=allow`, ZERO `class=zero-page` lines, zero write-guard aborts.
* The run died abruptly during the FIRST `pselect pre-select attempt=1/4`:
  last lines `route setup shift=-2` → `pre-select attempt=1/4 compact=1 +0ms`
  → `[route] trigger_diag ... pi_blocked_on=1 elapsed_ms=1059`, then logcat
  ends mid-syscall. No `post-select`, no `route done`, no unwind lines. Phone
  panicked and rebooted (capture stops dead, no graceful-shutdown markers).
* Contrast pass5 trial: route COMPLETED (clean=1/1) twice, then userspace
  collapsed ~0.5s later (the zero-page poisoning, fixed by pass6).

## 2. Static verification (task 1): is the slot region provably zero?

### 2.1 The landing map

`support::prepare_skb_payload` (`src/core/support/util.cpp`) builds the page
image in the send buffer `heap.skb_buffer` and stamps it per ORDER3 chunk
(`chunk ∈ {0, 0x8000}`, `chunk_bias = SKB_FRAG_BIAS = 0`). The established
empirical landing convention (pass3 tuning, crash #9 comments):

```
kernel page offset = buffer offset + SKB_DATA_DELTA   (mod 0x8000)
SKB_DATA_DELTA = -0xe80  (select/compact layout)   0  (TCP layout)
```

witnesses: `fake_lock = base - 0xe80 + LOCK_OFF(0xe80) = base + 0` ← buffer
`0xe80`; `fake_w0 = base + 0x300` ← buffer `0x1180`; `fake_task = base + 0x400`
← buffer `0x1280`. Therefore the pass6 slot region `[base+0x2000, base+0x2fff]`
receives **buffer bytes `[0x2e80, 0x3e7f]`** (chunk 0; the chunk-1 copy at
`+0xae80` is stamped identically).

### 2.2 What is in those buffer bytes

`memset(skb_buf(), 0, SKB_SEND_SIZE)` zeroes the whole buffer before stamping;
the stamps are (buffer offsets):

| stamp | select/compact | TCP layout |
|---|---|---|
| lock zeros (old fake lock) | `0xe80..0xea0` | `0xe80..0xea0` |
| fops table | `0xf80..0x1080` | — |
| cred copy (W2) | `0x1080..0x1180` | `0x6800..0x6900` |
| fake waiter (w0) | `0x1180..0x11f0` | `0x1180..0x11f0` |
| right/left nodes | `0x1240..0x1280` | — |
| fake task | `0x1280..0x1bc0` (worst-case `pi_blocked_on +0x938`) | `0x5800..0x6140` |

No stamp, bookkeeping or rotation write reaches `0x2e80..0x3e7f` in either
layout — **the source bytes are zero by construction**. Note this window sits
in a wide zero band (buffer `0x1bc0..0x8000`), so even a ±1-page drift of the
landing convention keeps the slot region fed from zero source bytes.

### 2.3 What the kernel page can hold instead (the H1 gap)

The zeroess of the KERNEL region is **conditional on the reclaim handshake
landing the payload on the leaked page — and that landing is never verified**:

* The handshake frees the mm_struct slab and re-sends the buffer so the freed
  pages are reused as skb fragment pages (`sendmsg(reclaim_sv, ...)`,
  `SKB_RECLAIM_SENDS`). On a hit the page holds the buffer image. On a miss the
  page retains freed-slab content: SLUB freelist pointers at freed-object heads
  and mm-template residue (crash #9 measured: "stamps absent, base holds the
  template"; this boot: "a leaked mm_struct template at +0x5a00").
* mm_struct objects (`MM_STRUCT_SZ = 0x500`) can sit at any slab offset; a
  template at `0x1e00..0x2300` or `0x2300..0x2800` lies **inside the slot
  window**. The observed `+0x5a00` template proves page-level misses happen in
  this very chunk while other pages work.
* **Granularity is the key refinement of H1:** the skb-frag landing is
  per-4K-page, and ALL select-layout stamps live in the chunk's FIRST 4K page
  (buffer `0xe80..0x1bc0` → page `0x000..0xd40`), while the slot region is the
  chunk's THIRD 4K page. So page 0 can land (every stamp the walk derefs works,
  the route looks healthy) while page 2 misses and the slot region holds
  garbage — the walk then follows garbage at `slot+0x10` (rb_leftmost) or wedges
  on a nonzero spinlock word. This matches the trial: death mid-walk at the
  first armed route, in an otherwise well-formed run.

**Verdict: NOT provably zero.** The guarantee is conditional (zero *iff* the
corresponding 4K page of the chunk got a payload frag). Per the task
constraints the runtime check is added (§3). 

### 2.4 Readback inventory (why the check scans what it scans)

There is no kernel-content readback in the codebase (searched exhaustively):

* `attack/ops.hpp`: effect readbacks only — `/sys/fs/selinux/enforce` (W1
  verify), `/proc/self/status` seccomp bit.
* `session/victim_process.cpp`: the `'M'`/`'C'` verbs read the child's
  `task->comm` (16 bytes at `child_task + TASK_COMM_OFF`) and uid — fixed-offset
  readbacks of a known task, not arbitrary memory.
* `kernelsnitch/`: the futex-hash side channel leaks **addresses** (mm_struct
  pointer; `__mm_candidate_matches` hashes the candidate pointer), and
  `perf_find_task` (`attack/ops.cpp`) leaks task pointers from perf register
  samples. Neither reads content.
* No `pagemap`/`kcore`/`/dev/mem`/`process_vm_*` users; `hexdump` has no
  callers; the `prebuilt` page API is lifecycle-only.

The one thing the code CAN read back is the **payload image itself**
(`heap.skb_buffer`) — the buffer the codebase treats as the page image
(`prepare_skb_payload` stamps "the page" into it). The zero-check therefore
verifies, at deposit time, that the source bytes mapping to the slot region are
zero for the landing conventions of BOTH layouts. That is the deterministic
half of H1 (stamp encroachment from profile-varying task offsets — e.g. a
`fake_task` stamp reaching buffer `0x2e80` — layout drift, buffer corruption).
The nondeterministic half (per-page landing miss) has no in-code readback; the
branch it leaves open is stated in §5 so the next boot's log decides it.

## 3. The fix (task 2)

`attack/write_guard.hpp` (pure, kernel-free, host-tested):

* `slot_region_first_nonzero(window, len)` → offset of the first nonzero byte,
  or `kSlotZeroOk`.
* `pick_lock_slot(page_base, first_slot, payload, payload_len, max_attempts)` →
  `{slot, bad_off, attempts, ok}`: draws fresh slots in the existing rotation
  and, per candidate, scans all four source windows
  (delta `-0xe80`/`0` × chunk `0`/`0x8000`); a window with any nonzero byte
  rejects that candidate and the next fresh slot is drawn, bounded by
  `max_attempts` (4).

`route/select_stack_route.cpp` (deposit path, before any word is placed):

* pass: `pselect lock_slot_zerocheck=ok slot=<va>`;
* fail per candidate: `pselect lock_slot_zerocheck=fail off=<slot-relative
  first nonzero byte> slot=<va>`;
* exhaustion: `pselect deposit_check mode=abort va=<va> class=sprayed
  reason=lock-slot-nonzero name=lock` and `select_stack_build_fdsets` returns
  -1 → route `fail(37)` — **never proceed with a non-zero slot**.

W1 flip semantics byte-identical (the target words are untouched); the slot
budget/rotation accounting is unchanged (each draw still charges
`g_lockzero_slots`).

## 4. Tests (task 3)

`src/core/tests/write_guard_test.cpp` additions:

* zeroess invariant: both layouts' full stamp maps are materialized and every
  slot window of the 44-slot run is asserted zero under both landing
  conventions (the fixed-vector guard against future stamp moves);
* check logic: a planted nonzero byte is detected at the right `off`, the next
  fresh slot is chosen, bounded attempts abort (`ok=false`) exactly at the
  bound, and a clean payload picks the first slot.

## 5. Next-boot signatures (task 5)

Expected success shape (pass5/6 keys all preserved):

1. `pselect lock_target mode=slot ...` and `pselect lock_slot_zerocheck=ok
   slot=...` **before** `pselect pre-select attempt=1/4`;
2. no `lock_slot_zerocheck=fail`, no `class=zero-page`, no `mode=abort`;
3. route completion + `owner chain_futex release ret=0 errno=0` +
   `unwind futex=… before=0 clean=1` ×3 + escalation past w2 (pass6 §4 shape).

Branch table:

| observation | conclusion |
|---|---|
| `lock_slot_zerocheck=fail off=…` then `=ok` on a later slot | transient encroachment in one slot window; the rotation dodged it (check working) |
| `lock_slot_zerocheck=fail` ×4 then `mode=abort … reason=lock-slot-nonzero` | systematic encroachment of the source window (layout drift / stamp move) — route fails closed, phone survives |
| `lock_slot_zerocheck=ok` + death at the same mid-walk point again | the source bytes were zero ⇒ the **image/stamp variant of H1 is refuted**; remaining candidates: the per-page landing miss (crash #9 class — no in-code readback exists for the landing, this is the "deeper layout issue" branch) or race variance. Distinguish by: same build + cold-boot repetition (identical point ⇒ miss-class, escalate to owner: landing verification needs a new read primitive) vs variance (different points/outcomes ⇒ H2 race variance). |
| `lock_slot_zerocheck=ok` + route completes + healthy phone | H1 closed; crash #11 fix stands |

## 6. Verification evidence (task 4)

* Host tests (`build/host-test/*_test`): **25/25 pass** — including the new
  `write_guard_test` vectors (§4). The 2 pre-existing non-building x86
  binaries are unchanged (`tcp_zerocopy_route_test` aarch64 `yield` asm;
  `cpp_link_probe_test` missing `cc1`).
* NDK arm64 (`make -C src ghostlock`): exit 0, **zero warnings in touched
  TUs** (`write_guard.hpp`, `select_stack_route.cpp`); only the 2 pre-existing
  `tcp_zerocopy_route.cpp` sign-conversions.
* `make -C src lint-tidy`: **3 findings = baseline**, identical lines on this
  tree and on a fresh `48e64531` baseline build (`kernelsnitch/utils.h:152`,
  `backend.cpp:570`, `backend.cpp:633`).
* `tools/cmp_disasm.py` vs a fresh `48e64531` build (same toolchain):

  ```
  IDENTICAL owner_thread (98 instructions, strict)
  IDENTICAL waiter_thread (1129 instructions, strict)
  IDENTICAL consumer_thread (346 instructions, strict)
  IDENTICAL run_main_route_threads (561 instructions, strict)
  LAYOUT-SHIFT do_kernel5_fake_lock_route: 174 instructions, 1 annotated address operands differ
  LAYOUT-SHIFT do_one_write: 137 instructions, 1 annotated address operands differ
  MISSING multicast_owner_worker: base=False cur=False
  MISSING multicast_waiter_worker: base=False cur=False
  ```

  The race/lifecycle functions are strict-identical (pass6.1 touches no race
  code); the two LAYOUT-SHIFTs are shape-equal (address operands only — the
  added log string references). The MISSING workers are absent in both builds
  (LTO parity; the script counts them as failure — known owner-level quirk).
* `select_stack_build_fdsets` (the changed function, outside the 8-target
  list) reviewed instruction-by-instruction against the baseline build —
  deposit ordering invariant proven in machine code:
  * the deposit stores (`str x8, [x10, w9, uxtw #3]` = `fdset_put_word`,
    loop at `0x35804..0x35878`) have **exactly one entry edge**
    (`0x3578c → 0x357bc`), taken after all 8 `check_deposit_word` sites and
    the zerocheck decision;
  * the new abort block (`0x35880`: `reason=lock-slot-nonzero` line →
    `mov w0, #-1` → epilogue) is reached only from the pick region (4 edges:
    `0x350ec`, `0x35128`, `0x35220`, `0x3524c` — draw failure / exhausted /
    span-guard cases) and never falls into the store loop;
  * the per-word `check_deposit_word` abort paths (e.g. the `"lock"` word at
    `0x35790`) return -1 before the loop; the compiler's placement of the
    independent first check (`tree_pc`) before the pick block is a pure
    reordering of read-only checks and is safe: every abort still precedes
    every store;
  * the W1 flip target words (`tree_left`/`pi_left` = `request->target`) are
    byte-identical to the pass6 head (source and call skeleton).
* The deposit path is `#if defined(__ANDROID__)` — host tests cover the pure
  policy (`pick_lock_slot` / `slot_window_first_nonzero`) instead; the TU is
  NDK-build-verified and device-gated at the next boot.

## 7. Commits

(branch `fix/pi-layout-5.10.236`, on top of pass6 head `48e64531`)

* `7250e798` — this document §1–§5 (evidence, static verification, design)
* `1656b58e` — code: `write_guard.hpp` pick/scan policy +
  `select_stack_route.cpp` integration
* `e61d7698` — test: `write_guard_test` zeroess invariant + check-logic
  vectors
* this documentation commit — §6 gate evidence (+ DIAGNOSIS5 §6.6 diagram
  updated with the zerocheck funnel step)
