# Pass 6.5 — fake rt_mutex header consistency (walk-safe plant)

## 1. Forensic verdict (pass6.4 device run — not re-litigated)

Pass 6.4 run: `guard=pass` on a healthy chain, zero route completions, death at
the FIRST trigger (last durable line `trigger_diag tag=sched_setattr …
pi_blocked_on=1`; no PROC_EXIT, no SIGNAL recv ⇒ kernel panic). Bugreport
oops decode (8 records, all `Comm=libghostlock.so`): the walk
(`rt_mutex_adjust_prio_chain` ← `rt_mutex_adjust_pi` ← `__sched_setscheduler`
← `__do_sys_sched_setattr`) died in three families:

| family | × | decode | mechanism |
|---|---|---|---|
| A | 2 | `LDR x8,[x27,#0x10]` → 0xc00 → `LDR x9,[x8,#0x38]` | `lock->waiters.rb_leftmost` (+0x10) held garbage → treated as waiter node → `waiter->lock` (+0x38) deref |
| B | 4 | `rb_insert_color` rebalance, NULL/garbage parent deref | `rt_mutex_enqueue` rebalanced over inconsistent links |
| C | 2 | `rb_erase+0x24`, x9=x11=`943be23f2a1f03e1` (SLUB freelist-hardened signature) | the erase/relink chased freed/reused slab bytes ("stale heap data inside our linkage fields") |

Crash #9's register decode confirms the layout: `[fake_page+0x10]` =
`lock->waiters.rb_leftmost`; `0xc00` (non-pointer) followed as a node;
`[x8+0x38]` = `waiter->lock` → panic. x27 is page-aligned — consistent with
both `base+0` (legacy fake_lock) and `base+0x2000` (pass6.1 slot 0).

Payload gap as found: `encode_compact_waiter` populates only `pi_tree_entry`
(+0x18/0x20/0x28), `task` (+0x30), `lock` (+0x38); the rt_mutex **header**
(wait_lock/+0x00, rb_root/+0x08, rb_leftmost/+0x10, owner/+0x18) and the
planted waiter's `tree_entry` (+0x00..+0x17) had no walk-safety-derived
encoding anywhere.

## 2. AOSP source citations (android12-5.10, fetched and decoded)

`include/linux/rtmutex.h` — `struct rt_mutex` (non-debug, confirmed by the
device oops offsets):

```
raw_spinlock_t       wait_lock;   // +0x00
struct rb_root_cached waiters;    // rb_root.rb_node +0x08, rb_leftmost +0x10
struct task_struct   *owner;      // +0x18
```

`kernel/locking/rtmutex_common.h` — `struct rt_mutex_waiter`:

```
struct rb_node  tree_entry;       // +0x00 (__rb_parent_color, rb_right, rb_left)
struct rb_node  pi_tree_entry;    // +0x18
struct task_struct *task;        // +0x30
struct rt_mutex *lock;            // +0x38
int prio;                         // +0x40
u64 deadline;                     // +0x48
```

and the trap that dictates the plant:

```c
static inline struct rt_mutex_waiter *rt_mutex_top_waiter(struct rt_mutex *lock)
{
	struct rb_node *leftmost = rb_first_cached(&lock->waiters);
	if (leftmost) {
		w = rb_entry(leftmost, struct rt_mutex_waiter, tree_entry);
		BUG_ON(w->lock != lock);        // <- planted node's +0x38 == its lock
	}
	return w;
}
```

`include/linux/rbtree_augmented.h` (the constants the spec flagged — fetched,
not guessed):

```c
#define RB_RED      0
#define RB_BLACK    1
#define __rb_parent(pc)  ((struct rb_node *)((pc) & ~3))
#define __rb_color(pc)   ((pc) & 1)
static inline void rb_set_parent_color(struct rb_node *rb, struct rb_node *p, int color)
{ rb->__rb_parent_color = (unsigned long)p | color; }
```

`include/linux/rbtree.h` — `rb_link_node` (parent stored RAW, color 0=RED):

```c
node->__rb_parent_color = (unsigned long)parent;
node->rb_left = node->rb_right = NULL;
*rb_link = node;
```

`lib/rbtree.c` — `__rb_insert` root case (what a single-node tree insert ends
at), and `__rb_erase_augmented` case 2 (our erase node: `rb_right == 0`):

```c
	/* __rb_insert */
	if (unlikely(!parent)) { rb_set_parent_color(node, NULL, RB_BLACK); break; }
	...
	/* __rb_erase_augmented, else if (!child) — node->rb_right == 0 */
	tmp->__rb_parent_color = pc = node->__rb_parent_color;   /* *(TARGET) = VALUE|color */
	parent = __rb_parent(pc);
	__rb_change_child(node, tmp, parent, root);              /* *(VALUE+8 or +0x10) = TARGET */
	rebalance = NULL;                                        /* NO fixup walk */
```

**Derived single-node root encoding** (the spec's "parent = the rb_root
address" hypothesis is WRONG, as the spec anticipated): `rb_link_node` on an
empty tree stores parent NULL (raw 0), then `__rb_insert`'s root case sets
`rb_set_parent_color(node, NULL, RB_BLACK)` ⇒ `__rb_parent_color = 1`
(parent NULL | BLACK=1), `rb_right = rb_left = NULL`. The existing
`put64(p, W0_OFF+0x00, 1)` stamp already matches this encoding.

`kernel/locking/rtmutex.c` walk (numbers = the source's section comments):

* [2] `waiter = task->pi_blocked_on` (the dangling planted waiter);
* [4] `lock = waiter->lock` (+0x38); [5] `raw_spin_trylock(&lock->wait_lock)`
  (+0x00 must read 0 — `qspinlock_types.h`:
  `__ARCH_SPIN_LOCK_UNLOCKED = { .val = 0 }`, `_Q_LOCKED_VAL = 1`); a nonzero
  read spins at `goto retry` (the crash-#9 wedge);
* `prerequeue_top_waiter = rt_mutex_top_waiter(lock)` (+0x10, BUG_ON above);
* [7] `rt_mutex_dequeue(lock, waiter)` → `rb_erase_cached` → **the write
  primitive** (case 2 above; `rb_erase_cached` only touches `rb_leftmost`
  when it equals the erased node — it never does here);
* `rt_mutex_enqueue(lock, waiter)` → `rb_link_node` + `rb_insert_color_cached`;
* [9] `if (!rt_mutex_owner(lock)) { wake-if-top-changed; unlock; return 0; }`
  — **owner NULL ends the chain cleanly after the requeue** (verified in
  source). [10]/[11] (the pi-tree requeue on the owner task) are unreachable
  with owner NULL.

Comparator (`rt_mutex_waiter_less`): `left->prio < right->prio`; the deadline
is only read when `dl_prio(left->prio)`. With the planted node's prio == the
deposit prio (140) the insert goes **right**, `leftmost=false`,
`rb_leftmost` unchanged ⇒ [9] sees pre==post ⇒ **no `wake_up_process` at
all**.

## 3. The plant (what pass6.5 writes)

Erase primitive (unchanged, source-proven confined): the deposited node
`tree_entry = {VALUE, 0, TARGET}` erases with exactly two writes —
`*(TARGET) = VALUE` (color bit 0 because VALUE is 8-aligned) and
`*(VALUE+0x08) = TARGET` — no fixup walk, no reads outside
{node, VALUE+0x08/0x10, TARGET}.

Walk-safe rt_mutex header + single-node tree (new):

```
lock slot i at page +0x2000+0x40i (the pass6.1 evicted backing):
  +0x00 wait_lock        = 0            (qspinlock unlocked — verified)
  +0x08 waiters.rb_node  = &node_i
  +0x10 waiters.rb_leftmost = &node_i   (single node ⇒ leftmost == root)
  +0x18 owner            = 0            (NULL ⇒ the verified [9] clean exit)
node i at page +0x3A00+0x50i:
  +0x00 tree_entry.__rb_parent_color = 1   (NULL|RB_BLACK — derived above)
  +0x08 tree_entry.rb_right = 0
  +0x10 tree_entry.rb_left  = 0
  +0x18 pi_tree.__rb_parent_color = &node_i+0x18 (RB_CLEAR_NODE self-parent:
        any dequeue_pi early-returns), +0x20/+0x28 = 0
  +0x30 task  = init_task alias   (+0x38 lock = slot_i VA  ← BUG_ON invariant)
  +0x40 prio  = 140 (== deposit prio ⇒ insert right ⇒ no wake)
  +0x48 deadline = 0
```

**Layout constraints that fixed these offsets** (all derived from the stamp
map of DIAGNOSIS6 §2 and the sources above):

* the node cannot be shared across slots — `BUG_ON(w->lock != lock)` requires
  `node->lock == slot_i`, and the slot rotates per attempt (0..63);
* the node span is 0x50 (walk reads +0x00..+0x48); 64 nodes = 0x1400;
* node area `+0x3A00..+0x4E00` sits in the free zone shared by BOTH payload
  layouts (`[+0x11e8, +0x5800)`; the `+0x500`-style gaps below are occupied by
  the fake-task stamps to `+0xD40`, and the legacy header/value/w0 regions
  stay exactly where they are);
* the legacy page-base lock (`fake_lock = base+0`, the multicast/TCP/legacy
  fallback consumer) gets the same header pointing at the W0 waiter
  (`base+0x300`), whose `+0x38 = fake_lock` already satisfies the BUG_ON and
  whose `tree_entry` is already `{1,0,0}`.

Nothing touches the deposit words (W1 flip `tree_left/pi_left =
request->target` byte-identical), the slot rotation/budget, or any other route.

## 4. Integrity probe (family C/B evidence — and its honest limit)

After the plant and BEFORE the trigger, the route re-reads the **readable**
plant surfaces and compares with the bytes that were written:

* the chosen slot's 0x20 header window and its node span in the payload image
  (`heap.skb_buffer` — the exact bytes the landing should deliver),
* the fd_set waiter words 2..10 (the userspace copy of the stack waiter).

Any mismatch logs `PLANT_RECYCLED … off=<first differing offset>` and aborts
the attempt (no trigger; the stage retry re-arms with a fresh slot/page).

**Honest limit (same as DIAGNOSIS6 §2.4):** there is no kernel-content
readback in this codebase — the kernel-side copies (the stack waiter frame and
the reclaimed page) cannot be re-read in-process. Two known drift sources
therefore remain invisible at run time: the kernel can clobber the deepest
deposit words of the pselect frame (VM-measured in pass6.2 §94) and the page
can be recycled between plant and trigger (family C). The probe closes the
source-side half; the fresh-slot rotation, the trigger guard and this abort
bound the rest. A `PLANT_RECYCLED` line measures the source-side drift; its
ABSENCE plus a family-A/B/C oops implicates the kernel-side window.

## 5. Guard interaction (spec step 4)

The pass6.4 trigger guard compares only race state (park flag, requeue errno,
and — forensic-only — the futex words). The new header fields are static
plant data and **do not enter the guard comparison set**; `CHAINSTATE` keeps
its `expect_*`/`cur_*` futex words only. The plant verdict is a separate line
(`STAGE:RTMXHDR` / `PLANT_RECYCLED`), never a guard input.

## 6. Verification (filled by the gate runs)

* host: single-node tree-op simulation per the verified `lib/rbtree.c`
  semantics (`rt_mutex_plant_test`) — insert into the planted tree, the
  erase primitive's exact two writes + no fixup path, BUG_ON invariant,
  [9] no-wake outcome, and the plant/verify mismatch vectors;
* NDK arm64 clean (CI is the compile gate — no local toolchain in this
  sandbox), lint baseline, `cmp_disasm` reviewed;
* compact PI route only — multicast/TCP/other routes untouched apart from the
  legacy page-base header (whose consumers keep identical lock semantics).

## 7. Commits

* this document (step 1)
* header writer + wiring (step 2)
* integrity probe (step 3)
* trace/banner updates + host tests (step 4)
