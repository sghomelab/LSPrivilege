# Pass 6.5 trial verdict + pass 6.6 candidate directions (DRAFT — awaiting owner decision)

Status: diagnosis only. No repo code written, no build queued, no device trial scheduled.
Owner decision pending: (a) proceed with pass 6.6 addressing the landing-verification gap,
or (b) pause exploit development; pass 6.5 stands as final artifact.

## 1. Trial facts (trial65, head 963513df)

- Build: CI run 50223045736 success; APK SHA256 023346ca…, ZIP 6404b884… (verified intact
  on 2026-12-18 post-restart).
- Device outcome: phone rebooted (bootreason `reboot\nreboot`). Last durable trace line:
  `trigger_diag tag=sched_setattr tid=28290 nice=1 call=1 … requeue_errno=35 pi_blocked_on=1 elapsed_ms=1333`.
- Source-side gates ALL passed on the fatal attempt: `lock_slot_zerocheck=ok slot=ffffff8804fd2000`,
  RTMXHDR `root=leftmost=ffffff8804fd3a00 owner=0 wait_lock=0`, PLANT_RECYCLED never fired,
  all deposit_checks class=sprayed/image allow.

## 2. Three crash signatures (bugreport65 → dumpstate_board.txt)

| # | task | signature | decode |
|---|------|-----------|--------|
| 1 | T24918 (~line 16706) | Oops 9600000f @ user VA 0x596054cdb8 | x27=ffffff880fb32000, x8=0x596054cd80; fault = x8+0x38 |
| 2 | T28288 (~line 73565) | Oops 9600000f @ user VA 0x5ce0802348 | pc=rt_mutex_adjust_prio_chain+0x3f0; code `(f9401d09)` = `LDR x9,[x8,#0x38]`; x8=0x5ce0802310 (=fault−0x38); **x27=x24=ffffff8804fd2000 = exact plant_page**; chain: rt_mutex_adjust_pi ← __sched_setscheduler ← sched_setattr; PAN set → kernel read of user page faults |
| 3 | minidump #12 (T12448) | `kernel BUG at kernel/locking/rtmutex_common.h:60!` | `BUG_ON(w->lock != lock)` in rt_mutex_top_waiter |

(+ minidump #13 T16: paging request @ 0x004296ff8dc37600 — same garbage-pointer family.)

Note: fault addresses and x8 in signatures 1–2 are USER-space VAs in the same region as the
app's futex uaddrs (0x5ce083aeXX). The +0x38 offset is exactly `rt_mutex_waiter.lock`.

## 3. Layout verification (AOSP android12-5.10, /tmp/gl-path2/aosp-hdrs/)

- `rb_root_cached` = `{ rb_root.rb_node +0x08, rb_leftmost +0x10 }` (rbtree.h:125-128);
  `rb_first_cached` reads rb_leftmost (+0x10).
- `struct rt_mutex` = `{ wait_lock +0x00, waiters +0x08, owner +0x18 }` (rtmutex.h:30).
- `build_rt_mutex_header` writes {0, node, node, owner} at +0x00/+0x08/+0x10/+0x18 — order
  MATCHES AOSP. Builder is layout-correct against source.
- Node: tree_entry `__rb_parent_color=1` (black root), children NULL; pi_tree_entry
  self-parent (RB_CLEAR_NODE equivalent); `lock`@+0x38 = slot; prio@+0x40 = deposit prio.

## 4. Hexmap evidence (gl_trace65.log)

- Select-convention window off 0x2e80–0x2fc0: ALL ZERO in early attempts; NON-ZERO kernel
  pointers at +0x08/+0x10 of each 0x40-stride slot by the final attempt (LE decode:
  ffffff8804fd3a00/50/a0/f0, ffffff8804fdba40/b90 — consistent with stamped headers/nodes).
- TCP-convention window: zeros throughout except mirrored region.
- `requeue_errno=35` (EAGAIN) appears on BOTH successful no-plant routes and fatal attempts
  → NOT an inconsistency discriminator. Corrected prior hypothesis.

## 5. Decoded mechanism (what the kernel saw at trigger)

Signatures 1–2: the PI walk dereferenced a waiter/node pointer whose value landed in USER
space while base registers held our exact plant page; the faulting read is at node+0x38
(`waiter->lock`). Signature 3: top-waiter lock mismatch on some enclosing lock.

Two readings, not separable from userspace with current primitives:
- R1 landing miss/recycle: the page the kernel consumed at trigger time was not our deposited
  image (recycled between deposit and trigger, or wrong page derived); the walk chased
  whatever was there — contents included user-derived data.
- R2 wrong-context reach: our node was reached from a different enclosing lock, where
  node->lock == slot ≠ walked lock ⇒ BUG_ON; variants chase stale/mixed links.

Both converge on: **source-side correctness ≠ kernel-side consumption.**

## 6. Structural blocker

No kernel-memory read primitive exists in the repo (profile offsets come from a prebuilt
GLK1 document via stdin/file; kernelsnitch leaks mm_struct identity via futex timing side
channels, not arbitrary reads). The integrity re-read covers the SOURCE buffer only; the
kernel-side landing has never been verifiable (documented blind spot since DIAGNOSIS6 §2).
Pass 6.6 cannot add true kernel readback without a new primitive — that is a capability
question for the owner, not a code fix.

## 7. Candidate directions if owner chooses (a)

1. Shrink/quarantine the deposit→trigger window (re-verify source immediately before arming;
   eliminate intervening work that lengthens the race).
2. Attempt-local canaries detectable WITHOUT panic (fail closed before the walk is invited).
3. Tighten slot freshness: zero-check + stamp + arm as one uninterrupted critical section.
4. Investigate whether slide_scan/heap.current.base derivation can be pinned deterministically
   (landing-miss elimination rather than detection).
Each direction still costs a device trial cycle (install → run → possible reboot → bugreport
pull). Owner previously stated he cannot keep doing trials; quantify cost before committing.

## 8. If owner chooses (b) — closure plan

- Pass 6.5 stands as final artifact: APK/ZIP + hashes delivered; branch fix/pi-layout-5.10.236
  head 963513df synced with origin; this draft becomes the closing record (commit to repo via
  OpenCode loop only if owner wants the diagnosis preserved upstream).
- Upstream issue LSPosed/LSPrivilege#1008 forensics comment already posted 2026-12-17.
- PR #53 (nurlogic-devflow) merge remains an open owner action, unrelated to GhostLock.

## 9. Environment notes

- Gateway restarts repeatedly kill in-flight watchers/execs (container restarted ~5+ times in
  ~16h per daily memory); host-side durable fix still pending Mas.
- Run 5aa929c0 (this session's prior turn) aborted by restart 2026-12-18T04:36:05Z; all task
  side effects verified complete (memory record, artifacts, delivered question). The two
  ERROR entries (trajectory-flush / terminal-session-persistence, stale lock
  state.c3867134fe5820b9.lock) are gateway-internal restart artifacts, self-resolved by the
  restart. Nothing to retry.