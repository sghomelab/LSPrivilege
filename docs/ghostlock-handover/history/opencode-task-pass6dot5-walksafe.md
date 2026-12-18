# Pass 6.5 Task — Fake rt_mutex Header Consistency (Walk-Safe Plant)

Repo: sghomelab/LSPrivilege @ branch `fix/pi-layout-5.10.236`, base head `fb3c22d9`.
Reuse existing project OpenCode session `ses_d7e75b3f6ffeFdr8xjQrqdGsxR` (do not fork).
Model: opencode-go/mimo-v2.6-pro. Commit after EVERY deliverable step. Push last.
SKIP local NDK/toolchain downloads — CI is the compile gate.

## 1. Forensic verdict (evidence-backed, do not re-litigate)

Pass 6.4 device run (gl_trace.log segment line 4401): guard=pass on healthy chain,
zero route completions, death at FIRST trigger (last durable line:
`trigger_diag tag=sched_setattr tid=27606 ... pi_blocked_on=1 elapsed_ms=1326`;
no PROC_EXIT, no signal catcher → system-level death = kernel panic).

Bugreport oops decode (dumpstate_board.txt, 8 records, ALL Comm=libghostlock.so):
call shape `rt_mutex_adjust_prio_chain(+0x188 | +0x5a8→rb_insert_color+0x48 |
+0x4f4→rb_erase+0x24) -> rt_mutex_adjust_pi -> __sched_setscheduler ->
__do_sys_sched_setattr`, all ending `Kernel panic - not syncing: Oops: Fatal exception`.

Fault families:
- A (×2, ESR 96000005): read through NULL base at [reg+0x38].
- B (×4, ESR 96000005): rb_insert_color rebalance, NULL/garbage parent deref.
- C (×2, ESR 96000004): rb_erase, x9=x11=`943be23f2a1f03e1` NON-CANONICAL.
  Middle bytes `3be23f2a1f03` RECUR across independent crashes → SLUB
  freelist-hardened-pointer signature → walk consumed FREED/reused slab memory.

Decisive crash #9 register decode (earlier bugreport):
- `LDR x8, [x27, #0x10]` with x27 = page-aligned slab addr (our fake page / fake lock).
- Result x8 = `0xc00` (small non-pointer) → next instr `LDR x9, [x8, #0x38]` → panic.

### AOSP confirmation (android12-5.10, fetched locally to /tmp/gl-path2/aosp-hdrs/)

`include/linux/rtmutex.h` (non-debug build — confirmed by device oops offsets):
```
struct rt_mutex {
    raw_spinlock_t       wait_lock;   // +0x00 (4 bytes + pad)
    struct rb_root_cached waiters;    // +0x08: rb_root.rb_node @ +0x08, rb_leftmost @ +0x10
    struct task_struct   *owner;      // +0x18
};
```
`kernel/locking/rtmutex_common.h`:
```
struct rt_mutex_waiter {
    struct rb_node  tree_entry;    // +0x00 (__rb_parent_color, rb_right, rb_left)
    struct rb_node  pi_tree_entry; // +0x18
    struct task_struct *task;      // +0x30
    struct rt_mutex *lock;         // +0x38
    int prio;                      // +0x40
    u64 deadline;                  // +0x48
};
```

Mapping the evidence onto these layouts:
- Crash #9's `[fake_page+0x10]` read = **`lock->waiters.rb_leftmost`**. Value 0xc00
  (uninitialized/garbage) was treated as rb_node* → rb_entry → waiter≈0xc00 →
  read `waiter->lock` at +0x38 → panic. Offsets 0x30/0x38 in families A/C match
  `waiter.task`/`waiter.lock` exactly → device kernel uses the NON-DEBUG layout.
- Family B = `rt_mutex_enqueue` → `rb_insert_color` rebalancing over our planted
  `tree_entry` whose `__rb_parent_color`/child links are inconsistent.
- Family C = `rt_mutex_dequeue` → `rb_erase` chasing freed-slab bytes → the planted
  region was recycled between plant and trigger (use-after-free of the page), OR
  stale heap data sits inside our linkage fields.

Current payload gap (`src/core/memory/payload_builder.cpp`):
`encode_compact_waiter` writes ONLY `pi_tree_entry` fields (+0x18/+0x20/+0x28),
`task` (+0x30 via task_offset=48), `lock` (+0x38 via lock_offset=56) at waiter_off=96.
NOTHING populates: the fake rt_mutex header at page base (wait_lock +0x00,
waiters.rb_root +0x08, waiters.rb_leftmost +0x10, owner +0x18) nor the planted
waiter's `tree_entry` (+0x00..+0x17). The PI walk therefore consumes garbage.

## 2. Required changes

### Step 1 — DIAGNOSIS10.md (commitfirst) — document the verdict above with the AOSP source citations
(rtmutex.h struct rt_mutex offsets, rtmutex_common.h waiter offsets, oops family
mapping, crash #9 decode). This doc is the audit trail; keep it precise.

### Step 2 — payload_builder: fake rt_mutex header writer (core fix)

Add `build_rt_mutex_header(unsigned char *page_base, const RtMutexHeaderSpec &spec)`
(or equivalent signature matching existing code style) that populates the page-base
header for the compact route, using the VERIFIED non-debug 5.10 layout:

- +0x00 wait_lock: value 0 (unlocked qspinlock/arm64 ticket-free state; confirm
  against android12-5.10 arch spinlock representation — raw_spinlock_t on arm64 GKI
  is `struct qspinlock { atomic_t val; }` where 0 = unlocked).
- +0x08 waiters.rb_root.rb_node: pointer to the planted waiter's tree_entry node
  (= page_base + waiter_off), i.e. single-node tree root.
- +0x10 waiters.rb_leftmost: SAME pointer (single node => leftmost == root).
- +0x18 owner: the real lock owner task_struct pointer used by the route today
  (pass through from WriteRequest/route context; if unavailable, NULL is ACCEPTABLE
  only if the walk exits cleanly — verify against rt_mutex_adjust_prio_chain [9]:
  `if (!rt_mutex_owner(lock))` ends chain walk after requeue; decide and document).

And populate the planted waiter's tree_entry (+0x00..+0x17 within waiter span):
- __rb_parent_color: parent = address of the rb_root slot that references this node.
  For a single-node tree whose root slot is page_base+0x08, the kernel convention
  (rb_link_node + rb_insert_color on empty tree) sets parent = the rb_root address
  itself... CRITICAL: derive the EXACT expected encoding from
  lib/rbtree.c __rb_insert()/rb_link_node() semantics in android12-5.10 and encode
  parent pointer | color bits (RB_BLACK=1? verify constant in include/linux/rbtree.h
  — grep showed no RB_RED/RB_BLACK defines in the fetched header; they live in
  rbtree_latch.h or are defined elsewhere — fetch and verify before hardcoding).
- rb_right = NULL, rb_left = NULL (single node).
Cross-check: rb_erase(&waiter->tree_entry, &lock->waiters) must succeed on this
structure without touching freed memory (family C proof), and a subsequent
rb_insert_color rebalance must not deref NULL (family B proof).

Wire it into the compact-route plant path in select_stack_route.cpp so the header
is written atomically BEFORE the waiter fields (or in one buffer pass before the
spray write lands), and log the exact 8-byte values written at +0x00/+0x08/+0x10/
+0x18 via the existing trace mechanism (new STAGE banner, e.g.
STAGE:RTMXHDR plant_page=... root=... leftmost=... owner=...).

### Step 3 — UAF/dangling probe (family C mitigation evidence)

Family C shows freed-slab bytes being consumed. Add a post-plant integrity re-read:
after the spray write completes and BEFORE trigger, re-read the 64 bytes at
page_base and the waiter span; log any field that differs from what was written
(mismatch => slab recycling between plant and trigger => route must abort with
PLANT_RECYCLED diag instead of triggering into garbage). This converts a panic
into a logged, survivable abort and gives us the recycle-window measurement.

### Step 4 — guard interaction

The pass6.4 guard compares futex words at trigger time (word drift = forensic-only,
guard passes). Ensure the new header fields do NOT enter the guard comparison set
(they are static plant data, not race state). Document in DIAGNOSIS10.md.

## 3. Constraints

- Do NOT change profile format or wire protocol unless strictly required; if the
  header spec needs new conf fields, add them as OPTIONAL with sane defaults so
  existing profiles (profile-mc.conf) keep working — marble profile must produce
  the verified layout without manual edits beyond what's already there.
- Keep all pass6.4 instrumentation (guard predicate fix, spray sub-stage audit,
  PROC_EXIT record, fd shield, SYSPOST audit).
- Commit order: DIAGNOSIS10.md -> header writer + wiring -> integrity probe ->
  trace/banner updates. Push branch at the end. Report head SHA + files changed.
- If any AOSP constant cannot be verified from source (e.g. RB color bit values),
  STOP and report rather than guessing — a wrong color bit reproduces family B.

## 4. Verification gates (before push)

1. Unit-level: simulate single-node tree ops per lib/rbtree.c semantics in a small
   host test (no kernel needed): build the byte image per step 2, run the rb_erase
   + rb_insert_color pointer-chase logic mentally/via test, assert no NULL/garbage
   deref path exists.
2. Compile gate: CI workflow 456870031 on the pushed branch must go green.
3. No behavior change outside the compact PI route (multicast/other routes untouched).
