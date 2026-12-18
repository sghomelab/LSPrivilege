# Pass 6.6 — canary inventory + atomic arm ("discriminate, don't guess")

## 1. Trial65 verdict (evidence, not re-litigated)

All source-side gates passed on the fatal attempt: slot zerocheck ok,
`STAGE:RTMXHDR plant_page=ffffff8804fd2000 root=leftmost=ffffff8804fd3a00
owner=0 wait_lock=0`, `PLANT_RECYCLED` never fired, all deposit_checks allow.
Last durable line: `trigger_diag tag=sched_setattr … requeue_errno=35
pi_blocked_on=1 elapsed_ms=1333`. Bugreport65:

* T28288: Oops @ **user VA** 0x5ce0802348; `pc=rt_mutex_adjust_prio_chain+0x3f0`;
  faulting `LDR x9,[x8,#0x38]` (`waiter->lock`); x8=0x5ce0802310 (user VA);
  **x27=x24=ffffff8804fd2000 = the exact plant_page**.
* T24918: same `+0x38` shape, different user VA.
* Minidump #12: `BUG_ON(w->lock != lock)` (rtmutex_common.h:60).

Three live readings: **C1** coverage gap (the walk consumed a page field we
never wrote), **R1** landing miss/recycle (page contents replaced between our
last user-space read and kernel consumption), **R2** wrong-context reach (our
node reached from a different enclosing lock). Pass 6.6 makes the next trial
separate them mechanically.

## 2. Walk-visible field inventory (android12-5.10, file:line cited)

Source set (fetched to `/tmp/gl-path2/aosp-hdrs/`):
`rtmutex.c`, `rtmutex.h`, `rtmutex_common.h`, `rbtree.h`,
`rbtree_augmented.h`, `lib/rbtree.c`. Non-debug layout confirmed by the
device oops offsets (DIAGNOSIS10 §2).

### 2.1 Fake rt_mutex header (the lock: slot `page+0x2000+0x40i`, or the
legacy page base for multicast/TCP/fallback)

| off | field | accessed by (file:line) | written by us | canary |
|-----|-------|--------------------------|---------------|--------|
| +0x00 | `wait_lock` | trylock read+write `rtmutex.c:585`; unlock write `rtmutex.c:705` | **0** (qspinlock unlocked) | no |
| +0x08 | `waiters.rb_root.rb_node` | enqueue descent `rtmutex.c:272-291`; `rb_link_node` write `rbtree.h:69-76`; erase root-write `rbtree_augmented.h:169-180` | **node ptr** | no |
| +0x10 | `waiters.rb_leftmost` | `rt_mutex_top_waiter` ×3 (`rtmutex_common.h:53-62`; `rtmutex.c:660`, `rtmutex.c:697-704`); `rb_erase_cached` check+write `rbtree.h:144-149` | **node ptr** | no |
| +0x18 | `owner` | `rt_mutex_owner` `rtmutex_common.h:108` at `rtmutex.c:624`, `rtmutex.c:697` ([6]/[9]) | **0** ([9] clean exit) | no |
| +0x20..+0x3F | slot tail | UNKNOWN-ACCESS (conservative: no confirmed access in any path) | no | **CANARY** |

### 2.2 Planted node (`page+0x3A00+0x50i`)

| off | field | accessed by | written by us | canary |
|-----|-------|-------------|---------------|--------|
| +0x00 | `tree_entry.__rb_parent_color` | `RB_EMPTY_NODE` `rtmutex.c:297`; erase `rbtree_augmented.h:225`; insert `rb_red_parent` `rbtree.c:74-77`; `rb_link_node` write | **1** (NULL\|RB_BLACK) | no |
| +0x08 | `rb_right` | erase `rbtree_augmented.h:203`; enqueue link read `rtmutex.c:272-289` | **0** | no |
| +0x10 | `rb_left` | erase `rbtree_augmented.h:204`; enqueue link read | **0** | no |
| +0x18 | `pi_tree.__rb_parent_color` | `RB_EMPTY_NODE` in `rt_mutex_dequeue_pi` `rtmutex.c:328-336` ([11] path — unreachable with owner=0; conservative) | **self-parent** (RB_CLEAR_NODE) | no |
| +0x20/+0x28 | `pi_tree` children | [11] `rt_mutex_enqueue_pi` descent `rtmutex.c:305-326` (conservative) | **0** | no |
| +0x30 | `task` | [9] `wake_up_process(rt_mutex_top_waiter(lock)->task)` `rtmutex.c:704` | **init_task alias** | no |
| +0x38 | `lock` | `BUG_ON` `rtmutex_common.h:60`; `[3]` `rtmutex.c:537`; `[4]` `rtmutex.c:579` | **slot VA** | no |
| +0x40 | `prio` | `rt_mutex_waiter_less/equal` `rtmutex.c:234-268`, `[3]` `rtmutex.c:569` | **140** | no |
| +0x48 | `deadline` | `rt_mutex_waiter_less/equal` deadline branch (only under `dl_prio`; conservative) | **0** | no |

### 2.3 VALUE node (`page+0x100`, the erase's parent/scratch) + neighbors

| off | field | accessed by | written by us | canary |
|-----|-------|-------------|---------------|--------|
| +0x00 | `__rb_parent_color` | conservative (fixup parent walk `rbtree.c` `____rb_erase_color` — unreachable: case 2 returns `rebalance=NULL` `rbtree_augmented.h:225-231`) | **0** | no (byte-untouched) |
| +0x08 | `rb_right` | erase **write** `*(VALUE+8)=TARGET` (`rbtree_augmented.h:169-180` `__rb_change_child`) | **primitive scratch** (mutated at walk time by design) | no |
| +0x10 | `rb_left` | `__rb_change_child` compare read `rbtree_augmented.h:171` | **0** | no |

### 2.4 Adjacent / unowned span (the C1 surface)

Every other 8-byte-aligned word of the planted page chunk is **unowned**:
the legacy-header tail, the VALUE→W0 gap, the W0→nodes gap, the fake-task
interior gaps, the fake-task→slots gap, the slot tails, the slots→nodes gap
and the nodes→chunk-end gap. Per the conservative rule these are
walk-visible whenever a pointer drifts (trial65 proved it does) and they
carry **CANARIES** — except the byte-untouched exclusions below.

**Byte-untouched exclusions** (multicast/TCP/legacy routes consume them;
W1 words and the words[] table are out of scope by constraint). The fill
protects the **exact stamp windows of both layouts** — so the true gaps
between stamps DO get canaries (that is where C1 lives), and every stamped
byte keeps its exact value (the fill runs first, the stamps win):

| buffer window | content |
|---|---|
| `[0x100,0x118)` | VALUE node (TCP home) |
| `[0xe80,0xea0)` | legacy lock header |
| `[0xf80,0x11f0)` | fops table + cred copy + W0 waiter (select) |
| `[0x1240,0x1280)` | right/left VALUE nodes |
| `[0x1280,0x1bc0)` | fake task stamps (select) |
| `[0x5800,0x6140)` | fake task stamps (TCP) |
| `[0x6800,0x6900)` | cred copy (TCP) |

**Canary holes are therefore layout-known and decode-visible**: in the select
layout the page offsets `0x100..0x370` (fops/cred/W0 homes), `0x3C0..0xD40`
(nodes + fake task), `0x4980..0x52C0` and `0x5980..0x5A80` and
`0x7280..0x7298` (the other layout's homes, via the delta wrap) carry
byte-untouched data instead of canaries; a fault at a hole offset is
immediately recognizable as **not-C1** (it lands on stamped/other-layout
bytes). Everything else — including the legacy-header tail
`0x020..0x0FF`, the W0→nodes gap `0x370..0x3BF`, and `0xD40` onward
outside the plant areas — is canary-filled.

## 3. Canary scheme

```
canary(page_offset) = 0xCA66_0000_0000_0000 | (page_offset & 0xFFFF)
```

* **Non-canonical kernel pointer** (bits 63:48 ≠ 0xffff) ⇒ a walk consuming
  one faults immediately; **outside every user VA range** (0xCA66… ≫ the
  39-bit user ceiling 0x80_0000_0000 and the 48-bit ceiling) ⇒ a canary
  fault is never confused with a real user-VA fault (trial65's ambiguity).
* **Unique per field**: `fault_addr & 0xFFFF` is the page-relative 8-byte
  offset of the consumed word ⇒ field identification is arithmetic.
* Fill rule: every 8-byte word of each buffer chunk outside the §2.4
  exclusions gets `canary(page_off)`, written BEFORE the existing stamps and
  the pass6.5 plant (stamps win over canaries; the plant windows keep their
  headers + node images, their tails carry canaries).
* The pass6.5 `PLANT_RECYCLED` probe and the new trigger-time re-read both
  verify the canary words against `canary(off)` — a mutated canary is
  **field-precise recycle evidence**. Canaries are static plant data and do
  NOT enter the pass6.4 guard comparison set (same rule as the pass6.5
  header fields).

## 4. Atomic arm (the deposit→trigger window)

Trial65 left 1333 ms unmonitored between deposit and trigger. The consumer's
trigger path becomes one uninterrupted critical section:

```
[re-read: slot header + node + legacy header + ALL canaries vs expected]
        -> [zerocheck: the slot window match, same compare]      (pure memcmp)
        -> [stamp: trigger_diag + ARM_TIMING built into stack buffers]  (snprintf)
        -> t_arm = clock_gettime                                   (vDSO)
        -> sched_setattr syscall                                   (THE only syscall)
-> after: flush trigger_diag (enter), SYSPOST, ARM_TIMING
```

No logging I/O, no futex ops, no sleeps inside the window; `clock_gettime`
is vDSO (not a syscall). `ARM_TIMING deposit_to_reread_us=… reread_to_arm_us=…`
reports both deltas separately (measured on device at the next trial; the
host-side estimate is in §6).

## 5. Outcome-decode contract (next trial — mechanical, no hypothesis churn)

| Signature | Verdict | Next action |
|---|---|---|
| Clean chain exit (root, uid=0) | DONE | — |
| Fault at canary-derived VA (`field = fault & 0xFFFF`) | **C1** coverage gap, exact field | pass6.7: write that field (likely 1-pass fix) |
| `PLANT_RECYCLED` on a canary field | **R1** recycle, field-precise | window analysis: what ran between plant and that field's last touch |
| Walk base ≠ `plant_page`, plant intact in final user read | **R1** derivation miss (wrong page) | pass6.7: direction-4 deterministic slide_scan/heap.base pinning |
| `BUG_ON(w->lock≠lock)` with our node's identity | **R2** wrong-context | re-derive the enclosing-lock assumption from source |
| Same ambiguous user-VA fault, all canaries intact | New hypothesis — data in hand | the inventory shows what remains |

## 6. Verification (gate record)

* host suite **30/30** — the pass6.5 tree-op simulation re-runs green, plus
  the new `plant_canary_test`: (a) inventory coverage — every walk-visible
  offset is written-by-us or canary-filled; (b) canary fault-prediction —
  each canary's fault VA is unique per field, non-canonical in both address
  halves, and decodes to its offset (`fault & 0xFFFF`); (c) the
  `[CRITICAL-BEGIN]/[CRITICAL-END]` region of `threads.cpp` is statically
  checked to contain **no I/O call** (only the vDSO clock and the bare
  `sched_setattr_raw`), with the buffered-stamp flush asserted after the
  trigger; (d) one flipped canary is reported field-precisely
  (`field=canary off=…`) — the PLANT_RECYCLED evidence path.
* **Measured re-read cost (host estimate)**: the full two-chunk 64 KB
  composite verify (header + node + whole canary surface) runs in
  **≈29 µs** best-of-1000 on the host toolchain — the `reread_to_arm_us`
  budget is 1 ms, so the host-side margin is ≈34×. The authoritative
  device number arrives as `ARM_TIMING deposit_to_reread_us=…
  reread_to_arm_us=… trigger_us=…` on the next trial.
* NDK arm64 cross-compile: exit 0, zero warnings in touched TUs.
* `lint-tidy`: **3 findings = baseline** (`utils.h:152`, `backend.cpp:598`,
  `backend.cpp:661`).
* `cmp_disasm` vs `963513df`: `owner_thread`, `waiter_thread`,
  `do_kernel5_fake_lock_route`, `do_one_write` LAYOUT-SHIFT (shape-equal);
  `consumer_thread` 507→647 and `run_main_route_threads` 692→695 reviewed as
  **canary-fill/inventory/critical-section only** — exactly +2
  `check_rt_mutex_plant` (the re-read), +3 `gl_log` (PLANT_RECYCLED/abort +
  buffered stamp flush + ARM_TIMING), +1 `snprintf` (the buffered stamp),
  +2 vDSO clocks, and spill/arg setup; **no mnemonic deletions** (no
  behavior removed from the trigger path). Deposit stores and the words[]
  table untouched (same invariants as pass6.5).
* CI workflow 456870031: dispatched on the pushed head, polled by RUN id
  (recorded with the delivery report).

## 7. Commits

(branch `fix/pi-layout-5.10.236`, on top of `963513df`)

* `41e2046d` — this document §1–§5 (verdict + inventory + schemes + contract)
* `3a1fd0a6` — canary fill + composite plant verifier + field-precise probe
  (step 2)
* `184ddb3c` — atomic arm (step 3: `sched_setattr_raw`, PiRace stash fields,
  the consumer's syscall-clean critical section + `ARM_TIMING`)
* `b387396c` — gate tests (inventory coverage, canary fault-prediction,
  critical-section static check, mutation detection)
* this commit — §6 gate record (incl. the measured re-read cost)
