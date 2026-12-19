// pass7.3 (DIAGNOSIS18): pre-stamp hot-page gate host vectors.
//
// Pins pregate::page_verdict over byte vectors (spec §7):
//   zeroed page            -> COLD
//   live waiter (real pointers + prio 140/200) -> HOT
//   freed-slab noise (random user-range words) -> HOT or COLD per the rule,
//                                                deterministic
//   read failure           -> fail closed (READFAIL)
// plus the clause-order/boundary pins, the stale-residue consequence and the
// glue Decision contract (dormant => proceed, verified non-Cold => veto).
#include "race/pregate.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace ghostlock::race::pregate;

namespace {
    /* Test-injected ranges mirroring the production constants
     * (kernel::DIRECT_MAP_BASE / kernel::g_direct_map_end) - the module itself
     * hardcodes nothing. */
    constexpr std::uintptr_t kDmBase = 0xffffff8000000000ULL;
    constexpr std::uintptr_t kDmEnd = 0xffffff9000000000ULL;
    const Ranges kRanges{kDmBase, kDmEnd};

    /* Trial-72 geometry (gl72-trace route/deposit lines). */
    constexpr std::uint64_t kT72Page = 0xffffff8784bd8000ULL;   /* fake_lock */
    constexpr std::uint64_t kT72FakeW0 = 0xffffff8784bd8300ULL; /* page+0x300 */
    constexpr std::uint64_t kT72FakeTask = 0xffffff8784bd8400ULL;
    constexpr std::uint64_t kInitTask = 0xffffff802a79be80ULL; /* image task */

    void put64(unsigned char *b, std::size_t off, std::uint64_t v) {
        std::memcpy(b + off, &v, 8);
    }
    void put32(unsigned char *b, std::size_t off, std::uint32_t v) {
        std::memcpy(b + off, &v, 4);
    }

    /* Deterministic Knuth LCG stream of USER-RANGE words (< 2^32, far below
     * any direct-map VA): freed-slab noise that no pointer clause can fire
     * on. Fixed seed => fixed sequence => deterministic expectations. */
    std::uint64_t lcg_next(std::uint64_t &s) {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        return (s >> 33) & 0xffffffffULL;
    }

    void fill_noise(unsigned char *buf, std::uint64_t &seed,
                    std::uint32_t prio_word) {
        std::memset(buf, 0, 4096);
        std::uint64_t s = seed;
        /* pc/right/left/task slots: user-range words only. */
        put64(buf, kOffPc, lcg_next(s));
        put64(buf, kOffRight, lcg_next(s));
        put64(buf, kOffLeft, lcg_next(s));
        put64(buf, kOffTask, lcg_next(s));
        put32(buf, kOffPrio, prio_word);
        put64(buf, kOffLock, lcg_next(s));
        seed = s;
    }
} // namespace

int main() {
    std::printf("pregate vectors (ranges=%016llx..%016llx)\n",
                (unsigned long long) kDmBase, (unsigned long long) kDmEnd);

    /* (j) static pins first. */
    static_assert(kNodeRegionBytes == 0x48, "node region is +0x00..+0x48");
    static_assert(kOffPc == 0x00 && kOffRight == 0x08 && kOffLeft == 0x10 &&
                          kOffTask == 0x30 && kOffLock == 0x38 &&
                          kOffPrio == 0x40,
                  "field offsets mirror the stamped W0 waiter layout");
    static_assert(kMaxLivePrio == 1000, "live-prio ceiling");
    assert(kOffPrio + sizeof(std::uint32_t) <= kNodeRegionBytes);

    unsigned char page[4096];

    /* (a) zeroed page -> COLD (freed/never-used slab reads zero everywhere). */
    {
        std::memset(page, 0, sizeof(page));
        const Verdict v = page_verdict(page, kNodeRegionBytes, kRanges);
        std::printf("(a) zeroed page: %s field=%s\n",
                    v.kind == Kind::Cold ? "COLD (ok)" : "NOT-COLD (BAD)",
                    v.field);
        assert(v.kind == Kind::Cold);
        assert(v.field != nullptr && std::strcmp(v.field, "-") == 0);
        assert(v.task == 0 && v.prio == 0 && v.lock == 0);
    }

    /* (b) live waiter, full triple (init-task-class task pointer + trial-72
     * page lock + template prio 140) -> HOT, first clause names the field. */
    {
        std::memset(page, 0, sizeof(page));
        put64(page, kOffTask, kInitTask);
        put32(page, kOffPrio, 140);
        put64(page, kOffLock, kT72Page);
        const Verdict v = page_verdict(page, kNodeRegionBytes, kRanges);
        std::printf("(b) live waiter triple: %s field=%s task=%016llx\n",
                    v.kind == Kind::Hot ? "HOT (ok)" : "NOT-HOT (BAD)",
                    v.field, (unsigned long long) v.task);
        assert(v.kind == Kind::Hot);
        assert(v.field != nullptr && std::strcmp(v.field, "task") == 0);
        assert(v.task == kInitTask && v.prio == 140 && v.lock == kT72Page);
    }

    /* (c) S9-observed hot word alone: prio=200 (gl68/gl69), pointers zero
     * -> HOT via the prio clause. */
    {
        std::memset(page, 0, sizeof(page));
        put32(page, kOffPrio, 200);
        const Verdict v = page_verdict(page, kNodeRegionBytes, kRanges);
        std::printf("(c) prio-only 200: %s field=%s\n",
                    v.kind == Kind::Hot ? "HOT (ok)" : "NOT-HOT (BAD)",
                    v.field);
        assert(v.kind == Kind::Hot);
        assert(std::strcmp(v.field, "prio") == 0);
    }

    /* (d) lock-pointer-only: direct-map lock, zero task/prio -> HOT(lock). */
    {
        std::memset(page, 0, sizeof(page));
        put64(page, kOffLock, kT72Page);
        const Verdict v = page_verdict(page, kNodeRegionBytes, kRanges);
        std::printf("(d) lock-only: %s field=%s\n",
                    v.kind == Kind::Hot ? "HOT (ok)" : "NOT-HOT (BAD)",
                    v.field);
        assert(v.kind == Kind::Hot);
        assert(std::strcmp(v.field, "lock") == 0);
    }

    /* (e) clause ORDER pin: prio clause fires before lock clause when both
     * hold (task stays user-range/cold-side). */
    {
        std::memset(page, 0, sizeof(page));
        put64(page, kOffTask, 0x0000aaaa12345000ULL); /* user range */
        put32(page, kOffPrio, 1000);
        put64(page, kOffLock, kT72Page);
        const Verdict v = page_verdict(page, kNodeRegionBytes, kRanges);
        std::printf("(e) prio+lock: field=%s (expect prio)\n", v.field);
        assert(v.kind == Kind::Hot);
        assert(std::strcmp(v.field, "prio") == 0);
    }

    /* (f) boundaries: strict direct-map inequalities on both ends; prio
     * ceiling inclusive at 1000; zero and the 0xFFFFFFFF sentinel stay
     * cold-side. */
    {
        struct Bound {
            std::uint64_t task;
            std::uint32_t prio;
            std::uint64_t lock;
            bool hot;
            const char *what;
        };
        const Bound bounds[] = {
            {kDmBase, 0, 0, false, "task==dm_base (strict >)"},
            {kDmEnd, 0, 0, false, "task==dm_end (strict <)"},
            {kDmBase + 8, 0, 0, true, "task==dm_base+8"},
            {0, 0, kDmBase, false, "lock==dm_base"},
            {0, 0, kDmEnd - 8, true, "lock==dm_end-8"},
            {0, 0, 0, false, "all zero"},
            {0, 1, 0, true, "prio==1"},
            {0, 1000, 0, true, "prio==1000 (inclusive)"},
            {0, 1001, 0, false, "prio==1001"},
            {0, 0xffffffffu, 0, false, "prio==sentinel"},
        };
        for (const Bound &b : bounds) {
            std::memset(page, 0, sizeof(page));
            put64(page, kOffTask, b.task);
            put32(page, kOffPrio, b.prio);
            put64(page, kOffLock, b.lock);
            const Verdict v = page_verdict(page, kNodeRegionBytes, kRanges);
            const bool hot = v.kind == Kind::Hot;
            std::printf("(f) %-28s -> %s\n", b.what,
                        hot == b.hot ? "ok" : "BAD");
            assert(hot == b.hot);
        }
    }

    /* (g) freed-slab noise, deterministic both ways:
     *   g1: LCG user-range words everywhere, prio slot forced 0 -> every
     *       clause structurally cannot fire -> COLD.
     *   g2: same noise family, prio slot holds a plausible live word (500)
     *       amid the garbage -> HOT(prio). The rule, not the randomness,
     *       decides; fixed seeds make both outcomes reproducible.
     *   g3: the buffer's own 0x41 fill pattern (user-range words, prio word
     *       0x41414141 > ceiling) -> COLD. */
    {
        unsigned char noise[4096];
        std::uint64_t seed1 = 0x676c3732ULL; /* "gl72" */
        fill_noise(noise, seed1, 0);
        const Verdict v1 = page_verdict(noise, kNodeRegionBytes, kRanges);
        std::printf("(g1) lcg noise, prio=0: %s task=%016llx lock=%016llx\n",
                    v1.kind == Kind::Cold ? "COLD (ok)" : "NOT-COLD (BAD)",
                    (unsigned long long) v1.task,
                    (unsigned long long) v1.lock);
        assert(v1.kind == Kind::Cold);
        assert(v1.task <= 0xffffffffULL && v1.lock <= 0xffffffffULL);

        std::uint64_t seed2 = 0x676c3732ULL;
        fill_noise(noise, seed2, 500);
        const Verdict v2 = page_verdict(noise, kNodeRegionBytes, kRanges);
        std::printf("(g2) lcg noise, prio=500: %s field=%s\n",
                    v2.kind == Kind::Hot ? "HOT (ok)" : "NOT-HOT (BAD)",
                    v2.field);
        assert(v2.kind == Kind::Hot);
        assert(std::strcmp(v2.field, "prio") == 0);

        std::memset(noise, 0x41, sizeof(noise));
        const Verdict v3 = page_verdict(noise, kNodeRegionBytes, kRanges);
        std::printf("(g3) 0x41 fill: %s\n",
                    v3.kind == Kind::Cold ? "COLD (ok)" : "NOT-COLD (BAD)");
        assert(v3.kind == Kind::Cold);
    }

    /* (h) stale-residue consequence: our OWN stamped template sitting on the
     * page (trial-72 fake_task/fake_lock/prio 140) reads HOT(task) - a page
     * we previously landed on is occupied and gets skipped, burning retry
     * budget by design (DIAGNOSIS18 §5). */
    {
        std::memset(page, 0, sizeof(page));
        put64(page, kOffTask, kT72FakeTask);
        put32(page, kOffPrio, 140);
        put64(page, kOffLock, kT72Page);
        const Verdict v = page_verdict(page, kNodeRegionBytes, kRanges);
        std::printf("(h) own residue (w0=%016llx): %s field=%s\n",
                    (unsigned long long) kT72FakeW0,
                    v.kind == Kind::Hot ? "HOT (ok)" : "NOT-HOT (BAD)",
                    v.field);
        assert(v.kind == Kind::Hot);
        assert(std::strcmp(v.field, "task") == 0);
    }

    /* (i) read failure -> fail closed at the verdict layer. */
    {
        const Verdict vn = page_verdict(nullptr, kNodeRegionBytes, kRanges);
        const Verdict vs = page_verdict(page, kNodeRegionBytes - 1, kRanges);
        std::printf("(i) null read: %s ; short read: %s\n",
                    vn.kind == Kind::ReadFail ? "READFAIL (ok)" : "BAD",
                    vs.kind == Kind::ReadFail ? "READFAIL (ok)" : "BAD");
        assert(vn.kind == Kind::ReadFail);
        assert(vs.kind == Kind::ReadFail);
        assert(std::strcmp(vn.field, "read") == 0);
        /* exact-length buffer reads fine (boundary). */
        const Verdict vok = page_verdict(page, kNodeRegionBytes, kRanges);
        assert(vok.kind != Kind::ReadFail);
    }

    /* (k) glue Decision contract: dormant never vetoes (trial-72 behavior
     * preserved while no reader exists); a VERIFIED non-Cold verdict skips. */
    {
        Decision dormant{};
        dormant.verdict = Verdict{Kind::Hot, "task", kInitTask, 140, kT72Page};
        assert(!dormant.verified);
        assert(!dormant.veto()); /* UNVERIFIED => proceed */

        Decision verified_hot = dormant;
        verified_hot.verified = true;
        assert(verified_hot.veto());

        Decision verified_readfail = dormant;
        verified_readfail.verified = true;
        verified_readfail.verdict = Verdict{Kind::ReadFail, "read", 0, 0, 0};
        assert(verified_readfail.veto()); /* fail closed */

        Decision verified_cold = dormant;
        verified_cold.verified = true;
        verified_cold.verdict = Verdict{};
        assert(!verified_cold.veto());

        /* the live seam stays dormant until a reader lands */
        static_assert(!kPageReaderAvailable,
                      "flip together with read_node_region (DIAGNOSIS18 §3)");
        const Decision eval = evaluate_node_region(kT72FakeW0, kRanges);
        assert(!eval.verified && !eval.veto());
        std::printf("(k) decision contract: dormant->proceed, "
                    "verified hot/readfail->skip, verified cold->proceed (ok)\n");
    }

    std::printf("\nALL PREGATE CHECKS PASSED\n");
    return 0;
}