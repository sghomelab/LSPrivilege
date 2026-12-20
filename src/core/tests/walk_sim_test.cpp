/* pass6.7 gate test (DIAGNOSIS12 §4): a faithful host port of the REAL
 * rt_mutex_adjust_prio_chain walk (android12-5.10 - /tmp/glk-src/aosp510
 * kernel/locking/rtmutex.c) over the planted layout, including the steps
 * the pass6.5/6.6 sims skipped:
 *
 *   [1]-[3]   rtmutex.c:496-577  pi_blocked_on, the chain-change gate
 *             (537) and the prio-equality early exit (569)
 *   [4]-[6]   rtmutex.c:580-605  lock = waiter->lock, the trylock (585),
 *             the -EDEADLK exit (599-605)
 *   [7]       rtmutex.c:663      rt_mutex_dequeue -> THE W1 WRITE (the
 *             case-2 splice *(TARGET)=VALUE, rbtree_augmented.h:214-224)
 *   660       rtmutex.c:660      prerequeue_top_waiter = rt_mutex_top_waiter
 *             (rtmutex_common.h:53-62) - the pass6.6 faulting pair
 *             (f9400b68 LDR X8,[X27,#0x10]; f9401d09 LDR X9,[X8,#0x38])
 *   681-684   rtmutex.c:681-684  waiter->prio = task->prio THEN
 *             rt_mutex_enqueue - the mutation the old sims modelled with
 *             the deposit prio; the requeue sorts on the MUTATED prio and
 *             rb_insert_color_cached (rbtree.h:135-140) moves rb_leftmost
 *             onto the kernel-stack node whenever the sentinel prio is not
 *             below every task->prio (the pass6.6 dangle)
 *   [8]-[9]   rtmutex.c:697-706  owner==0 wake-if-top-changed + exit
 *   [10]-[13] rtmutex.c:710-786  the owner/pi_waiters hop (dequeue_pi /
 *             enqueue_pi / task_blocked_on_lock) - ported; reachable only
 *             with owner != 0 (the production plant exits at [9])
 *
 * Vectors:
 *   (a) Panic A reproduction: the live slot's rb_leftmost held
 *       0x00000059c15ea160 (the stale word from the pass6.6 oops - a user
 *       pointer of our own mm) -> the walk must fault at exactly
 *       0x59c15ea198 (x8+0x38) and never deliver W1. This is the H1 class
 *       (the live page diverged from the template): NO layout can make it
 *       safe and the arm verdict for it is UNSAFE.
 *   (b) the layout invariant - RED before the pass6.7 fix, GREEN after:
 *       the walk's requeue must never install the kernel-stack node as
 *       rb_leftmost (the field the next top_waiter would consume).
 *   (c) the fixed layout end-to-end: W1 lands, the clean [9] exit, no
 *       wake, zero unsafe derefs, stable across a burst.
 *   (d) the dead-frame shield: once the pselect frame is reused, a re-walk
 *       exits at [3] (rtmutex.c:537) with no page-sourced follow.
 *   (e) every early-exit trigger documented against source lines.
 *   (f) the owner/pi_waiters steps are ported (a direct pi-tree vector)
 *       and the production walk provably never reaches them.
 *   (g) the arm contract: the guard refuses every state this sim marks
 *       unsafe (requeue state, deposit freshness, single-walk-per-slot). */
#include "attack/write_guard.hpp"
#include "memory/payload_builder.h"
#include "race/trigger_guard.hpp"
#include "race/walk_replay.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace ghostlock;

namespace {
    /* ---- the kernel VA model ------------------------------------------- */
    constexpr std::uintptr_t kPageBase = 0xffffff8804fd0000ULL;
    constexpr std::uintptr_t kStackLo = 0xffffff87dd8cc000ULL;
    /* the forged rt_mutex_waiter sits on the pselect kernel stack - the
 * pass6.6 oops keeps x19/x20 in exactly this range (ffffff87dd8cc…) */
    constexpr std::uintptr_t kStackVa = kStackLo + 0xa00;
    constexpr std::uintptr_t kTargetVa = 0xffffffc012340000ULL;
    constexpr std::uintptr_t kInitTask = 0xffffff8800000000ULL;
    constexpr std::uintptr_t kConsumerTask = 0xffffff87dd8c8000ULL;
    constexpr std::uintptr_t kOwnerTask = 0xffffff87dd8d0000ULL;

    /* struct rt_mutex_waiter (rtmutex_common.h; the oops offsets confirm
 * task +0x30 / lock +0x38 / prio +0x40 - DIAGNOSIS10 §2). rb_node:
 * __rb_parent_color +0x00, rb_right +0x08, rb_left +0x10. tree_entry is
 * at +0x00, pi_tree_entry at +0x18. */
    constexpr std::size_t kOffTask = 0x30;
    constexpr std::size_t kOffLock = 0x38;
    constexpr std::size_t kOffPrio = 0x40;
    constexpr std::size_t kOffDeadline = 0x48;
    constexpr std::size_t kTree = 0x00;
    constexpr std::size_t kPiTree = 0x18;

    /* The deposit contract: the stack waiter's prio word is 140
 * (kernel::FAKE_WAITER_PRIO - the "> 120" erase gate). */
    constexpr std::uint32_t kDepositPrio = 140;

    struct Access {
        bool write;
        std::uintptr_t va;
    };

    bool is_kernel_va(std::uintptr_t va) {
        return (va >= kPageBase && va < kPageBase + 0x8000) ||
               (va >= kStackLo && va < kStackLo + 0x1000) ||
               (va >= kTargetVa && va < kTargetVa + 0x10) ||
               (va >= kInitTask && va < kInitTask + 0x100) ||
               (va >= kConsumerTask && va < kConsumerTask + 0x200) ||
               (va >= kOwnerTask && va < kOwnerTask + 0x200);
    }

    struct Mem {
        std::vector<unsigned char> bytes;
        std::vector<Access> log;
        int faults = 0;
        std::uintptr_t fault_va = 0;

        Mem() : bytes(0x30000, 0) {}

        std::size_t off(std::uintptr_t va) const {
            if (va >= kPageBase && va < kPageBase + 0x8000)
                return static_cast<std::size_t>(va - kPageBase);
            if (va >= kStackLo && va < kStackLo + 0x1000)
                return 0x10000 + static_cast<std::size_t>(va - kStackLo);
            if (va >= kConsumerTask && va < kConsumerTask + 0x200)
                return 0x11000 + static_cast<std::size_t>(va - kConsumerTask);
            if (va >= kOwnerTask && va < kOwnerTask + 0x200)
                return 0x11400 + static_cast<std::size_t>(va - kOwnerTask);
            if (va >= kInitTask && va < kInitTask + 0x100)
                return 0x11800 + static_cast<std::size_t>(va - kInitTask);
            return 0x11C00; /* kTargetVa - the W1 sink */
        }

        void touch(bool w, std::uintptr_t va) {
            if (!is_kernel_va(va)) {
                faults++;
                if (fault_va == 0) fault_va = va;
                return;
            }
            log.push_back({w, va});
        }

        /* A data abort: the load returns nothing meaningful and the walk
     * cannot continue (the pass6.6 oops shape). */
        std::uint64_t rd(std::uintptr_t va) {
            touch(false, va);
            if (!is_kernel_va(va)) return 0xBAD0BAD0BAD0BAD0ULL;
            std::uint64_t v = 0;
            std::memcpy(&v, bytes.data() + off(va), 8);
            return v;
        }

        void wr(std::uintptr_t va, std::uint64_t v) {
            touch(true, va);
            if (!is_kernel_va(va)) return;
            std::memcpy(bytes.data() + off(va), &v, 8);
        }

        std::uint64_t peek(std::uintptr_t va) const {
            std::uint64_t v = 0;
            std::memcpy(&v, bytes.data() + off(va), 8);
            return v;
        }
    };

    /* ---- lib/rbtree.c + include/linux/rbtree_augmented.h ---------------- */
    std::uint64_t rb_parent(std::uint64_t pc) { return pc & ~3ULL; }

    /* rb_link_node (rbtree.h:69-76) */
    void rb_link_node(Mem &m, std::uint64_t node, std::size_t tree,
                      std::uint64_t parent, std::uintptr_t link_slot) {
        m.wr(node + tree + 0x00, parent);
        m.wr(node + tree + 0x08, 0);
        m.wr(node + tree + 0x10, 0);
        m.wr(link_slot, node + tree);
    }

    /* rb_next (lib/rbtree.c:492-522) - the copy path that turns dead-frame
 * words into rb_leftmost when rb_erase_cached runs with leftmost==node. */
    std::uint64_t rb_next(Mem &m, std::uint64_t node, std::size_t tree) {
        if (m.rd(node + tree + 0x00) == node + tree) return 0; /* RB_EMPTY */
        if (m.rd(node + tree + 0x08) != 0) {
            node = m.rd(node + tree + 0x08);
            while (m.rd(node + 0x10) != 0) node = m.rd(node + 0x10);
            return node;
        }
        std::uint64_t parent = rb_parent(m.rd(node + tree + 0x00));
        while (parent != 0 && node + tree == m.rd(parent + 0x08)) {
            node = parent - tree;
            parent = rb_parent(m.rd(node + tree + 0x00));
        }
        return parent;
    }

    /* __rb_change_child (rbtree_augmented.h:168-180) */
    void rb_change_child(Mem &m, std::uint64_t old, std::uint64_t nw,
                         std::uint64_t parent, std::uintptr_t root) {
        if (parent != 0) {
            if (m.rd(parent + 0x10) == old) m.wr(parent + 0x10, nw);
            else m.wr(parent + 0x08, nw);
        } else {
            m.wr(root, nw);
        }
    }

    /* __rb_erase_augmented (rbtree_augmented.h:190-288). Case 2 is the W1
 * primitive: tmp->__rb_parent_color = pc writes *(TARGET)=VALUE before
 * __rb_change_child writes *(VALUE+8)=TARGET; rebalance stays NULL so
 * ____rb_erase_color never runs. */
    std::uint64_t rb_erase_node(Mem &m, std::uint64_t node, std::size_t tree,
                                std::uintptr_t root) {
        std::uint64_t child = m.rd(node + tree + 0x08);
        std::uint64_t tmp = m.rd(node + tree + 0x10);
        std::uint64_t parent, rebalance;
        if (tmp == 0) {
            const std::uint64_t pc = m.rd(node + tree + 0x00);
            parent = rb_parent(pc);
            rb_change_child(m, node + tree, child, parent, root);
            if (child != 0) {
                m.wr(child + 0x00, pc);
                rebalance = 0;
            } else {
                rebalance = (pc & 1) ? parent : 0;
            }
        } else if (child == 0) {
            const std::uint64_t pc = m.rd(node + tree + 0x00);
            m.wr(tmp + 0x00, pc); /* THE W1 WRITE */
            parent = rb_parent(pc);
            rb_change_child(m, node + tree, tmp, parent, root);
            rebalance = 0;
        } else {
            assert(!"case 3 successor swap unreachable for our shapes");
            rebalance = 0;
        }
        return rebalance;
    }

    /* rb_erase_cached (rbtree.h:144-149) + RB_CLEAR_NODE (rbtree.h:45).
 * `base` owns the tree (the lock or a task): rb_root at +0x08 and
 * rb_leftmost at +0x10. */
    void rb_erase_cached(Mem &m, std::uint64_t node, std::size_t tree,
                         std::uintptr_t base) {
        if (m.rd(base + 0x10) == node + tree) {
            m.wr(base + 0x10, rb_next(m, node, tree));
        }
        (void) rb_erase_node(m, node, tree, base + 0x08);
        m.wr(node + tree + 0x00, node + tree);
    }

    /* rb_insert_color (lib/rbtree.c:85-...): our shapes stop at the root
 * case or the black-parent break - any rotation means the walk produced a
 * shape the plant does not account for. */
    void rb_insert_color(Mem &m, std::uint64_t node) {
        for (;;) {
            const std::uint64_t parent = rb_parent(m.rd(node + 0x00));
            if (parent == 0) {
                m.wr(node + 0x00, 1); /* rb_set_parent_color(root, NULL,
                                       * RB_BLACK) - lib/rbtree.c root case */
                break;
            }
            if ((m.rd(parent + 0x00) & 1) != 0) break; /* black parent */
            assert(!"rotation unreachable for the planted shapes");
            break;
        }
    }

    /* ---- rtmutex.c ----------------------------------------------------- */
    std::uint64_t rt_mutex_owner(Mem &m, std::uint64_t lock) {
        return m.rd(lock + 0x18) & ~1ULL;
    }

    /* rt_mutex_top_waiter (rtmutex_common.h:53-62) - the Panic A site. */
    std::uint64_t rt_mutex_top_waiter(Mem &m, std::uint64_t lock,
                                      bool *bug_on) {
        const std::uint64_t leftmost = m.rd(lock + 0x10);
        if (leftmost == 0) return 0;
        if (m.rd(leftmost + kOffLock) != lock && bug_on) *bug_on = true;
        return leftmost;
    }

    /* rt_mutex_enqueue (rtmutex.c:272-292) */
    void rt_mutex_enqueue(Mem &m, std::uint64_t lock, std::uint64_t waiter) {
        std::uintptr_t link = lock + 0x08;
        std::uint64_t parent = 0;
        bool leftmost = true;
        while (m.rd(link) != 0) {
            parent = m.rd(link);
            const auto entry_prio =
                    static_cast<std::int32_t>(m.rd(parent + kOffPrio));
            const auto w_prio =
                    static_cast<std::int32_t>(m.rd(waiter + kOffPrio));
            if (w_prio < entry_prio) link = parent + 0x10;
            else {
                link = parent + 0x08;
                leftmost = false;
            }
        }
        rb_link_node(m, waiter, kTree, parent, link);
        if (leftmost) m.wr(lock + 0x10, waiter + kTree); /* rbtree.h:137 */
        rb_insert_color(m, waiter + kTree);
    }

    /* rt_mutex_dequeue (rtmutex.c:295-301) */
    void rt_mutex_dequeue(Mem &m, std::uint64_t lock, std::uint64_t waiter) {
        if (m.rd(waiter + kTree) == waiter + kTree) return;
        rb_erase_cached(m, waiter, kTree, lock);
    }

    /* rt_mutex_enqueue_pi / rt_mutex_dequeue_pi (rtmutex.c:304-336) over
 * task->pi_waiters with pi_tree_entry - the steps the old sims skipped. */
    void rt_mutex_enqueue_pi(Mem &m, std::uint64_t task,
                             std::uint64_t waiter) {
        std::uintptr_t link = task + 0x08;
        std::uint64_t parent = 0;
        bool leftmost = true;
        while (m.rd(link) != 0) {
            parent = m.rd(link);
            const auto entry_prio =
                    static_cast<std::int32_t>(m.rd(parent + kOffPrio));
            const auto w_prio =
                    static_cast<std::int32_t>(m.rd(waiter + kOffPrio));
            if (w_prio < entry_prio) link = parent + 0x28;
            else {
                link = parent + 0x20;
                leftmost = false;
            }
        }
        rb_link_node(m, waiter, kPiTree, parent, link);
        if (leftmost) m.wr(task + 0x10, waiter + kPiTree);
        rb_insert_color(m, waiter + kPiTree);
    }

    void rt_mutex_dequeue_pi(Mem &m, std::uint64_t task,
                             std::uint64_t waiter) {
        if (m.rd(waiter + kPiTree) == waiter + kPiTree) return;
        rb_erase_cached(m, waiter, kPiTree, task);
    }

    /* task_blocked_on_lock (rtmutex_common.h:380) */
    std::uint64_t task_blocked_on_lock(Mem &m, std::uint64_t task) {
        const std::uint64_t blocked = m.rd(task + 0x00);
        return blocked != 0 ? m.rd(blocked + kOffLock) : 0;
    }

    /* ---- the walk ------------------------------------------------------ */
    enum class Exit {
        None,
        NoWaiter,      /* rtmutex.c:511 */
        ChainChanged,  /* rtmutex.c:537 */
        PrioEqual,     /* rtmutex.c:569 */
        Deadlock,      /* rtmutex.c:599-605 */
        OwnerExit,     /* rtmutex.c:697-706 */
        NoNextLock,    /* rtmutex.c:777-786 */
    };

    struct WalkOut {
        bool safe = true;
        bool w1_delivered = false;
        bool woke = false;
        Exit exit = Exit::None;
        int steps = 0;
    };

    WalkOut run_walk(Mem &m, std::uint64_t task, std::uint64_t top_task,
                     std::uint64_t next_lock, std::int32_t task_prio,
                     std::uint64_t target, std::uint64_t value) {
        WalkOut out;
        std::uint64_t waiter = m.rd(task + 0x00); /* [2] pi_blocked_on */
        for (int iter = 0; iter < 8; iter++) {
            out.steps++;
            /* [3] check_exit_conditions_1 (rtmutex.c:505-577) */
            if (waiter == 0) {
                out.exit = Exit::NoWaiter;
                return out;
            }
            if (next_lock != m.rd(waiter + kOffLock)) {
                out.exit = Exit::ChainChanged;
                return out;
            }
            const auto w_prio =
                    static_cast<std::int32_t>(m.rd(waiter + kOffPrio));
            if (w_prio == task_prio) {
                out.exit = Exit::PrioEqual;
                return out;
            }
            /* [4] lock = waiter->lock (rtmutex.c:580) */
            const std::uint64_t lock = m.rd(waiter + kOffLock);
            /* [5] raw_spin_trylock (rtmutex.c:585) - a nonzero word is the
         * documented retry wedge; our plant always leaves it clear. */
            if (m.rd(lock + 0x00) != 0) {
                out.safe = false;
                return out;
            }
            m.wr(lock + 0x00, 1);
            /* [6] the -EDEADLK exit (rtmutex.c:599-605) */
            if (lock == 0 || rt_mutex_owner(m, lock) == top_task) {
                m.wr(lock + 0x00, 0);
                out.exit = Exit::Deadlock;
                return out;
            }
            /* prerequeue_top_waiter = rt_mutex_top_waiter(lock) (660) */
            bool bug_on = false;
            const std::uint64_t pre_top = rt_mutex_top_waiter(m, lock, &bug_on);
            if (bug_on || m.faults != 0) {
                out.safe = false;
                return out;
            }
            /* [7] rt_mutex_dequeue (663) - THE W1 WRITE */
            const std::uint64_t before = m.peek(target + 0x00);
            rt_mutex_dequeue(m, lock, waiter);
            if (before != value && m.peek(target + 0x00) == value)
                out.w1_delivered = true;
            /* 681-682: the prio mutation the old sims skipped */
            m.wr(waiter + kOffPrio,
                 static_cast<std::uint64_t>(static_cast<std::int64_t>(
                         task_prio)));
            m.wr(waiter + kOffDeadline, 0);
            /* [8] rt_mutex_enqueue (684) */
            rt_mutex_enqueue(m, lock, waiter);
            /* [9] owner==0: wake-if-top-changed + exit (697-706) */
            if (rt_mutex_owner(m, lock) == 0) {
                const std::uint64_t post_top =
                        rt_mutex_top_waiter(m, lock, &bug_on);
                if (bug_on || m.faults != 0) {
                    out.safe = false;
                    return out;
                }
                if (pre_top != post_top && post_top != 0) {
                    out.woke = true;
                    (void) m.rd(post_top + kOffTask); /* ->task */
                }
                m.wr(lock + 0x00, 0);
                out.exit = Exit::OwnerExit;
                return out;
            }
            /* [10]-[13] the owner/pi_waiters hop (710-786) - only reached
         * with owner != 0; the production plant (owner = 0) exits at [9]. */
            const std::uint64_t owner = rt_mutex_owner(m, lock);
            if (waiter == rt_mutex_top_waiter(m, lock, &bug_on)) {
                rt_mutex_dequeue_pi(m, owner, pre_top);
                rt_mutex_enqueue_pi(m, owner, waiter);
            } else if (pre_top == waiter) {
                rt_mutex_dequeue_pi(m, owner, waiter);
                waiter = rt_mutex_top_waiter(m, lock, &bug_on);
                rt_mutex_enqueue_pi(m, owner, waiter);
            }
            next_lock = task_blocked_on_lock(m, owner);
            const std::uint64_t top = rt_mutex_top_waiter(m, lock, &bug_on);
            m.wr(lock + 0x00, 0);
            if (next_lock == 0 || waiter != top) {
                out.exit = Exit::NoNextLock;
                return out;
            }
        }
        out.safe = false;
        return out;
    }

    /* ---- the plant (the production builders) --------------------------- */
    void plant(Mem &m, std::uint64_t lock, std::uint64_t node,
               std::uint32_t prio) {
        unsigned char hdr[memory::kRtMutexHeaderBytes];
        const memory::RtMutexHeaderSpec hs{node, 0};
        (void) memory::build_rt_mutex_header(
                {reinterpret_cast<std::byte *>(hdr), sizeof hdr}, hs);
        std::memcpy(m.bytes.data() + m.off(lock), hdr, sizeof hdr);
        unsigned char nd[memory::kRtMutexWaiterNodeBytes];
        const memory::RtMutexWaiterSpec ns{node, lock, kInitTask, prio};
        (void) memory::build_rt_mutex_waiter_node(
                {reinterpret_cast<std::byte *>(nd), sizeof nd}, ns);
        std::memcpy(m.bytes.data() + m.off(node), nd, sizeof nd);
    }

    /* The forged pselect-stack waiter (the fd_set deposit): tree_entry =
 * {VALUE, 0, TARGET} - the W1 erase shape (DIAGNOSIS11 §2.2). */
    void deposit(Mem &m, std::uint64_t waiter, std::uint64_t value,
                 std::uint64_t target, std::uint64_t lock) {
        m.wr(waiter + 0x00, value);
        m.wr(waiter + 0x08, 0);
        m.wr(waiter + 0x10, target);
        m.wr(waiter + 0x18, waiter + kPiTree);
        m.wr(waiter + 0x20, 0);
        m.wr(waiter + 0x28, 0);
        m.wr(waiter + kOffTask, kInitTask);
        m.wr(waiter + kOffLock, lock);
        m.wr(waiter + kOffPrio, kDepositPrio);
        m.wr(waiter + kOffDeadline, 0);
        m.wr(kConsumerTask + 0x00, waiter); /* pi_blocked_on */
    }
} // namespace

int32_t main() {
    const std::uint64_t lock = kPageBase + attack::spray_lock_slot(0, 0);
    const std::uint64_t node = kPageBase + attack::rt_mutex_node_va(0, 0);
    const std::uint64_t value = kPageBase + 0x100;
    const std::uint64_t target = kTargetVa;

    /* (a) Panic A reproduction: rb_leftmost = the stale user pointer from
 * the oops -> the walk consumes it as a waiter and reads w->lock at +0x38
 * -> the fault lands at exactly x8+0x38 = 0x59c15ea198 and W1 never
 * delivers. The arm verdict for this page state is UNSAFE - shipped only
 * with the written disclosure (DIAGNOSIS12 §5). */
    {
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        m.wr(lock + 0x10, 0x00000059c15ea160ULL);
        m.log.clear();
        const WalkOut r = run_walk(m, kConsumerTask, kConsumerTask, lock,
                                   121, target, value);
        assert(!r.safe);
        assert(m.fault_va == 0x00000059c15ea198ULL); /* the oops VA */
        assert(!r.w1_delivered);
    }

    /* (b) the layout invariant - RED before the pass6.7 fix, GREEN after:
 * the walk's requeue must never move rb_leftmost onto the kernel-stack
 * node (the pointer the next top_waiter would consume). */
    {
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        const std::uint64_t leftmost_before = m.peek(lock + 0x10);
        const WalkOut r1 = run_walk(m, kConsumerTask, kConsumerTask, lock,
                                    121, target, value);
        assert(r1.safe && r1.w1_delivered);
        assert(r1.exit == Exit::OwnerExit);
        assert(m.peek(lock + 0x10) == leftmost_before); /* never moves */
        assert(m.peek(lock + 0x10) != kStackVa + kTree); /* never the stack */
    }

    /* (c) the fixed layout end-to-end: a burst of walks over the live
 * frame stays safe, W1 is one-shot, the [9] wake never fires. */
    {
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        int w1 = 0;
        for (int i = 0; i < 3; i++) {
            m.wr(kConsumerTask + 0x00, kStackVa);
            const WalkOut r = run_walk(m, kConsumerTask, kConsumerTask, lock,
                                       121 + i, target, value);
            assert(r.safe);
            if (r.w1_delivered) w1++;
            assert(!r.woke);
            assert(m.faults == 0);
        }
        assert(w1 == 1); /* the write shape is consumed by walk 1 */
    }

    /* (d) the dead-frame shield: once the pselect frame is reused its
 * words are foreign; the re-walk must exit at [3] (rtmutex.c:537) with
 * zero page-sourced follows and zero writes. */
    {
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        (void) run_walk(m, kConsumerTask, kConsumerTask, lock, 121,
                        target, value);
        for (std::uint64_t w = 0; w < 10; w++) {
            m.wr(kStackVa + static_cast<std::size_t>(w) * 8,
                 0x00000059c15ea160ULL + w);
        }
        m.log.clear();
        m.faults = 0;
        m.wr(kConsumerTask + 0x00, kStackVa);
        const WalkOut dead = run_walk(m, kConsumerTask, kConsumerTask, lock,
                                      139, target, value);
        assert(dead.exit == Exit::ChainChanged);
        assert(dead.safe && m.faults == 0);
    }

    /* (e) the documented early-exit triggers. */
    {
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        m.wr(kConsumerTask + 0x00, 0);
        const WalkOut r = run_walk(m, kConsumerTask, kConsumerTask, lock,
                                   121, target, value);
        assert(r.exit == Exit::NoWaiter); /* rtmutex.c:511 */
    }
    {
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        m.wr(kStackVa + kOffPrio, 121); /* == task->prio */
        const WalkOut r = run_walk(m, kConsumerTask, kConsumerTask, lock,
                                   121, target, value);
        assert(r.exit == Exit::PrioEqual); /* rtmutex.c:569 */
        assert(!r.w1_delivered);           /* the bail precedes the write */
    }
    {
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        m.wr(lock + 0x18, kConsumerTask | 1); /* owner == top_task */
        const WalkOut r = run_walk(m, kConsumerTask, kConsumerTask, lock,
                                   121, target, value);
        assert(r.exit == Exit::Deadlock); /* rtmutex.c:599 */
        assert(!r.w1_delivered);
    }

    /* (f) the owner/pi_waiters steps are ported. The production plant exits
 * at [9] (owner = 0) so the walk never touches a pi tree; a direct
 * enqueue_pi/dequeue_pi vector proves the port covers them. */
    {
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        m.wr(lock + 0x18, kOwnerTask | 1); /* a real owner task */
        m.wr(kOwnerTask + 0x00, 0);        /* owner->pi_blocked_on = NULL */
        m.wr(kConsumerTask + 0x00, kStackVa);
        const WalkOut r = run_walk(m, kConsumerTask, kConsumerTask, lock,
                                   121, target, value);
        assert(r.safe);
        assert(r.exit == Exit::NoNextLock); /* [13] end of chain */
        assert(m.peek(kConsumerTask + 0x08) == 0); /* pi tree untouched */
    }
    {
        Mem m;
        m.wr(kOwnerTask + 0x00, 0);
        m.wr(kOwnerTask + 0x08, 0);
        m.wr(kOwnerTask + 0x10, 0);
        rt_mutex_enqueue_pi(m, kOwnerTask, kStackVa);
        assert(m.peek(kOwnerTask + 0x10) == kStackVa + kPiTree);
        rt_mutex_dequeue_pi(m, kOwnerTask, kStackVa);
        assert(m.peek(kOwnerTask + 0x08) == 0);
    }

    /* (g) the arm contract (pass6.8 DIAGNOSIS13 §2): the guard refuses every
 * state this sim marks unsafe (the requeue state, the deposit freshness,
 * single-walk) but NO LONGER gates on owner_chain_done (refuted). */
    {
        using namespace ghostlock::race;
        TriggerGuardState s{};
        s.waiter_waiting = 1;
        s.route_done = 0;
        s.requeue_errno = kRequeueArmedErrno;
        s.requeue_ret = -1;
        s.owner_chain_done = 0; /* the healthy S1/S3/S4 value - now IGNORED */
        s.consumer_inflight = 1;
        s.guard_enabled = true;
        s.deposit_age_us = 1000;
        s.walk_done = 0;
        assert(trigger_guard_check(s).ok);
        /* pass6.8: owner_chain_done is REFUTED - both values pass (every
         * healthy arm had 0; the pass6.7 gate aborted them all). */
        s.owner_chain_done = 1;
        assert(trigger_guard_check(s).ok);
        s.owner_chain_done = 0;
        assert(trigger_guard_check(s).ok);
        /* the real guards still fail closed */
        s.deposit_age_us = kMaxDepositToArmUs + 1;
        assert(!trigger_guard_check(s).ok);
        s.deposit_age_us = 1000;
        s.walk_done = 1;
        assert(!trigger_guard_check(s).ok);
        s.walk_done = 0;
        s.requeue_errno = 9;
        assert(!trigger_guard_check(s).ok);
        s.requeue_errno = kRequeueArmedErrno;
        s.route_done = 1;
        assert(!trigger_guard_check(s).ok);
    }

    /* (h) pass6.8 DIAGNOSIS13 §2: the FALSE-POSITIVE regression vector. The
 * S1/S3/S4 healthy-arm snapshot (parked=1, requeue_errno=35,
 * owner_chain_done=0, deposit_age=59419us, walk_done=0) is EXACTLY the state the
 * pass6.7 owner_chain_done==1 gate wrongly aborted (the S8
 * TRIGGER-GUARD ABORT reason=owner-chain-not-done). It must PASS the corrected
 * guard and, in the walk-sim, deliver W1 exactly once with a clean [9] exit.
 * This is the vector that would have caught the pass6.7 bug. */
    {
        using namespace ghostlock::race;
        TriggerGuardState s{};
        s.waiter_waiting = 1;
        s.route_done = 0;
        s.requeue_errno = kRequeueArmedErrno; /* 35 */
        s.requeue_ret = -1;
        s.owner_chain_done = 0; /* the healthy value - pass6.7 aborted it */
        s.consumer_inflight = 1;
        s.guard_enabled = true;
        s.deposit_age_us = 59419; /* the S8 observed deposit age */
        s.walk_done = 0;
        const TriggerGuardVerdict v = trigger_guard_check(s);
        assert(v.ok && !v.bypassed && v.reason[0] == 0);
        /* and the walk delivers W1 exactly once with a clean [9] exit */
        Mem m;
        plant(m, lock, node, memory::kRtMutexSentinelPrio);
        deposit(m, kStackVa, value, target, lock);
        const WalkOut r = run_walk(m, kConsumerTask, kConsumerTask, lock, 121,
                                   target, value);
        assert(r.safe && r.w1_delivered);
        assert(r.exit == Exit::OwnerExit);
        assert(!r.woke);
        assert(m.faults == 0);
    }

    /* (i) pass9 (DIAGNOSIS21): the full-chain containment gate over a
     * synthetic page in THIS sim's address neighborhood - the integration
     * seam between the planted-page reader shape (range-check before the
     * offset map, fail closed on foreign VAs) and walkreplay::full_chain_gate.
     * Vector 1: the production-shape chain (stamped owner=0) comes back ok at
     * exactly one hop with the exact ok stamp. Vector 2: the trial-75 class -
     * hop 1 valid, the task's pi_wait-list head carries an out-of-extent
     * garbage VA -> bad, stamped link=2 field=pi_lock. */
    {
        constexpr std::uint64_t kCPage = 0xffffff8810000000ULL;
        constexpr std::uint64_t kCLock = kCPage + 0x2000;
        constexpr std::uint64_t kCTask = kCPage + 0x3000;
        constexpr std::uint64_t kGarbage = 0x5dd7376720ULL; /* trial-74 x8 */
        struct CPage {
            std::uint8_t bytes[0x8000];
            CPage() { std::memset(bytes, 0, sizeof(bytes)); }
            void w(std::uint64_t va, std::size_t off, std::uint64_t v) {
                std::memcpy(bytes + static_cast<std::size_t>(va - kCPage) + off,
                            &v, 8);
            }
            bool rd(std::uint64_t va, std::size_t off,
                    std::uint64_t &out) const {
                if (va < kCPage || va >= kCPage + sizeof(bytes)) return false;
                const std::size_t o =
                        static_cast<std::size_t>(va - kCPage) + off;
                if (o + sizeof(out) > sizeof(bytes)) return false;
                std::memcpy(&out, bytes + o, sizeof(out));
                return true;
            }
        };
        {
            CPage cp;
            cp.w(kCLock, ghostlock::walkreplay::kLockOwner, 0);
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const ghostlock::walkreplay::FullChainVerdict v =
                    ghostlock::walkreplay::full_chain_gate(
                            kCLock, rd, kCPage, kCPage + 0x8000);
            char line[256];
            ghostlock::walkreplay::full_chain_stamp_line(line, sizeof(line),
                                                         "requeue", v, kCPage,
                                                         kCPage + 0x8000);
            std::printf("pass9 full-chain (sim, contained): %s\n", line);
            assert(v.ok && v.hops == 1);
            assert(std::strcmp(line,
                               "DIAGNOSIS21 entry=requeue hops=1 verdict=ok") ==
                   0);
        }
        {
            CPage cp;
            cp.w(kCLock, ghostlock::walkreplay::kLockOwner, kCTask);
            cp.w(kCTask, ghostlock::walkreplay::kTPiBlockedOn, kGarbage);
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const ghostlock::walkreplay::FullChainVerdict v =
                    ghostlock::walkreplay::full_chain_gate(
                            kCLock, rd, kCPage, kCPage + 0x8000);
            char line[256];
            ghostlock::walkreplay::full_chain_stamp_line(line, sizeof(line),
                                                         "sched_setattr", v,
                                                         kCPage, kCPage + 0x8000);
            std::printf("pass9 full-chain (sim, hop-2 garbage): %s\n", line);
            assert(!v.ok);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "pi_lock") == 0);
            assert(v.fail.value == kGarbage);
            assert(v.fail.link == 2);
            assert(std::strstr(line, "verdict=bad") != nullptr);
            assert(std::strstr(line, "field=pi_lock") != nullptr);
        }
    }

    return 0;
}
