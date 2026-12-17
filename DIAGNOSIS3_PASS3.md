# Pass 3 — crash #9 root-cause derivation (marble / 5.10.236)

Crash #9 (decisive): `rt_mutex_adjust_prio_chain+0x3f0`,
`LDR x8,[x27,#0x10]` (x27 = ffffff88e4a30000, page-aligned) → x8 = 0xc00,
then `LDR x9,[x8,#0x38]` → fault at 0xc38.

## Reader side (device-exact 5.10.236 source, vetted)

The two-instruction sequence is the inlined `rt_mutex_top_waiter(lock)`:

```c
struct rb_node *leftmost = rb_first_cached(&lock->waiters); // = lock->waiters.rb_leftmost
if (leftmost) {
    struct rt_mutex_waiter *w = rb_entry(leftmost, struct rt_mutex_waiter, tree_entry);
    BUG_ON(w->lock != lock);   // reads [w+0x38]
}
```

`#define rb_first_cached(root) (root)->rb_leftmost` — no `rb_node` check, no loop.
Flat 5.10 `struct rt_mutex` (CONFIG_DEBUG_* off):

| offset | field                      |
| ------ | -------------------------- |
| +0x00  | `wait_lock` (4B)           |
| +0x08  | `waiters.rb_root.rb_node`  |
| +0x10  | `waiters.rb_leftmost`      |
| +0x18  | `owner`                    |

So x27 = the **lock** and `[lock+0x10]` = `rb_leftmost`. The walk read a
non-NULL `rb_leftmost` (0xc00, a small non-pointer value) and then
dereferenced `[0xc00+0x38]` (`w->lock`) → panic.

The waiter layout matches the README flat-5.10 offsets with **no drift**
(tree_entry@+0x00, pi_tree_entry@+0x18, task@+0x30, lock@+0x38, prio@+0x40,
deadline@+0x48), so hypothesis (a) "stale geometry / layout shift" is
**rejected**: the writer's field offsets are correct for 5.10.236.

## Writer side (current profile: compact_waiter=1, waiter_shift=-2)

`payload_base = base + SKB_DATA_DELTA(-0xe80)`; `fake_lock = payload_base +
LOCK_OFF(0xe80) = base`. **The fake_lock sits at the page base.** Its header
is zeroed at spray time (wait_lock/rb_node/rb_leftmost/owner all 0), so a
fresh page has `rb_leftmost = 0` and `rt_mutex_top_waiter` returns NULL — the
trivial, safe path.

The crash's `rb_leftmost = 0xc00` is therefore **stale**: the page was
reclaimed (SLUB reuse — the recurring object ffff8823222500) and the current
spray's zero did not land at `[base+0x10]`, leaving the previous occupant's
residue. The walk then treats that residue as a waiter pointer.

## Why the page base holds residue (the actionable bug)

The route's own trigger is the consumer thread's `sched_setattr` on the waiter
tid (threads.cpp: `trigger = the nice change alone`): that call walks the
waiter's `pi_blocked_on` chain, which dangles at the poisoned stack waiter by
design (the `FUTEX_CMP_REQUEUE_PI` EDEADLK leaves it), and the walk erases
through the fake lock to perform the write. So the dangling `pi_blocked_on` is
the **intended write mechanism, not a bug** — a post-race "ghost disarm" cannot
fix this (it runs after the trigger already fired, and clearing the dangle would
break the write primitive). Rejected as the fix.

The walk reads the fake-lock header at the target the waiter's `->lock`
(word 9) points at. By default that is `fake_lock = base` — the **reclaimed
page base**. The spray (`prepare_skb_payload`) zeros the fake-lock header
(`LOCK_OFF+{0,8,0x10,0x18}`), but the page-reclaim handshake is **not
reliable**: the developer already VM-measured that "stamps [are] absent from the
leaked page; its base holds the mm template" (select_stack_route.cpp comment on
`GL_SEL_LOCKZERO`). When the base holds mm-template residue, `[base+0x10]`
(`rb_leftmost`) is nonzero (0xc00), `rt_mutex_top_waiter` returns that garbage,
and `BUG_ON(w->lock != lock)` derefs `[0xc00+0x38]` → panic. This is crash #9:
the trigger walks the current attempt's page (rebuilt per attempt), and that
page's base was not stamped.

Crash #9 is "mid-W2 attempt 2/15" — the second attempt's freshly-rebuilt page
had an unstamped base. The recurring SLUB object (fffff8823222500 in x19/x5)
shows the reclaimed page is a reused slab object whose prior occupant left the
template at the base.

## Fix (minimal, uses the pre-existing VM-measured workaround)

The `GL_SEL_LOCKZERO` mechanism already points `waiter->lock` (word 9) at
`empty_zero_page` — **all-zero by definition** — instead of the spray page. With
the zero page: `wait_lock`=0 (trylock ok), `rb_leftmost`=0 (top_waiter returns
NULL, no BUG_ON deref), `owner`=NULL (owner-NULL exit), and the walk proceeds to
the erase; its in-lock tree writes land in the zero page (harmless numbers),
while the actual data write (`*(TARGET)=VALUE`) still lands on the real target.
A fresh 0x40 slot is used per route invocation (64-slot rotation, budget 44) so
the walk never re-reads a slot dirtied by a previous invocation.

It was gated behind the `GL_SEL_LOCKZERO` env override and never enabled on
marble. The fix makes the zero-page target the **default** whenever the profile
provides `empty_zero_page` (marble's 5.10.236 profile sets it:
`ffffffc00a98e000`). `GL_SEL_LOCKZERO=0` (or off/no) restores the legacy
spray-page target for debugging. No new env var, no race redesign, write
primitive geometry unchanged.

## Instrumentation

`select_stack_build_fdsets` now logs the exact values placed in the fd_set so a
device run confirms the fix from logs alone:

```
pselect lock_target mode=<zero|spray> lock=<word9> fake_lock=<spray base>
    tree_pc=<word2> tree_left=<word4> task=<word8> lockzero_used=<n>
```

`mode=zero` proves the walk's fake-lock target is the all-zero page (the fix is
active); `mode=spray` is the legacy crash vector. A clean run shows
`mode=zero` on every attempt and no panic.
