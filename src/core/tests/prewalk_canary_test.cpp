/* pass13 (PREWALK-CANARY): host fixed-vector test for the pre-walk
 * neighborhood gate (race/walk_replay.hpp).
 *
 * Vectors come from the device traces pinned in the plan doc
 * (docs/development/pass13-prewalk-canary-plan.md): the winner-run landing
 * family (~32 GiB above img_end), night-2's image-adjacent panics
 * (ffffff803e258000 / ffffff8066748000) and night-1's recycled-slot words
 * (0x2040/0x2080/0x20c0/0x2100). The plant fixture is built with the REAL
 * builders (fill_plant_canaries + plant_rt_mutex, linked from
 * memory/payload_builder.cpp) so the canary expectations are pinned against
 * the production formula - any drift between the two fails this test.
 */

#include "attack/write_guard.hpp"
#include "memory/payload_builder.h"
#include "race/walk_replay.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

using namespace ghostlock;

namespace {

    /* ---- fixed landmarks (all runs; see plan doc "Current state") ---- */
    constexpr std::uintptr_t kImgBase = 0xffffff8028000000ULL;
    constexpr std::uintptr_t kImgEnd = 0xffffff8038000000ULL;
    constexpr std::uintptr_t kDmMeasured = 0xffffff8900000000ULL; /* night-1 iomem */
    constexpr std::uintptr_t kDmDefault = 0xffffff9000000000ULL;  /* built-in DIRECT_MAP_END */
    constexpr std::uint64_t kMinGap = walkreplay::kCanaryMinImageGap;

    /* observed-good landings (spray-cluster family, >= img_end + ~32.3 GiB) */
    constexpr std::uintptr_t kGoodLandings[] = {
        0xffffff884ac70000ULL, 0xffffff885e2e8000ULL, 0xffffff887eb90000ULL,
        0xffffff88d8268000ULL, 0xffffff88e0ce0000ULL, 0xffffff88e1b18000ULL,
    };
    constexpr std::uintptr_t kWinnerLanding = 0xffffff887eb90000ULL;

    /* observed-bad landings */
    constexpr std::uintptr_t kNight2Bad = 0xffffff803e258000ULL;   /* +99 MB, mid-walk panic */
    constexpr std::uintptr_t kNight2Att1 = 0xffffff8066748000ULL;  /* +0.74 GiB, route failed */

    /* night-1 recycled signature words (slot-window residue class) */
    constexpr std::uint64_t kRecycledWords[] = {
        0x2000ULL, 0x2040ULL, 0x2080ULL, 0x20c0ULL, 0x2100ULL, 0x2200ULL,
    };
    constexpr std::uint64_t kNonRecycledWords[] = {
        0x1fffULL, 0x2201ULL, 0x2041ULL, /* odd - excluded */
        0x0ULL, 0x1ULL, 0xffffffffffffffffULL,
        0xca66000000002040ULL,           /* canary magic with a small low half */
        0xffffff802a79be80ULL,           /* init_task-class pointer */
    };

    constexpr long long kDelta = attack::kPayloadDeltaSelect; /* -0xe80 */
    constexpr std::uintptr_t kInitTask = 0xffffff802a79be80ULL;
    constexpr std::uint32_t kSlotIdx = 5;

    /* The real plant fixture: both chunk copies filled + planted exactly the
     * way support/util.cpp prepare_skb_payload does for the armed-slot path
     * (SKB_FRAG_BIAS=0 => identical copies). */
    struct PlantFixture final {
        std::vector<unsigned char> buf;
        std::uintptr_t sbase = kWinnerLanding;
        std::uintptr_t slot = 0;
        std::uintptr_t node = 0;
        std::size_t slot_local = 0; /* chunk-local buffer offset of the slot window */

        void build() {
            buf.assign(attack::kPayloadChunks * attack::kPayloadChunkSize, 0);
            slot = attack::spray_lock_slot(sbase, kSlotIdx);
            node = attack::rt_mutex_node_va(sbase, kSlotIdx);
            slot_local = memory::rt_mutex_plant_buf_off(slot, sbase, kDelta);
            for (std::size_t c = 0; c < attack::kPayloadChunks; c++) {
                auto chunk = std::span<std::byte>(
                        reinterpret_cast<std::byte *>(buf.data()) +
                                c * attack::kPayloadChunkSize,
                        attack::kPayloadChunkSize);
                memory::fill_plant_canaries(chunk, kDelta);
                const memory::RtMutexPlantSpec spec{
                        sbase, slot, node, node, kInitTask,
                        memory::kRtMutexSentinelPrio, kDelta};
                assert(memory::plant_rt_mutex(chunk, spec));
            }
            /* the fixture must satisfy the PRODUCTION verifier too - the
             * canary and check_rt_mutex_plant agree on a healthy image */
            for (std::size_t c = 0; c < attack::kPayloadChunks; c++) {
                const auto chk = memory::check_rt_mutex_plant(
                        {reinterpret_cast<const std::byte *>(buf.data()) +
                                 c * attack::kPayloadChunkSize,
                         attack::kPayloadChunkSize},
                        memory::RtMutexPlantSpec{
                                sbase, slot, node, node, kInitTask,
                                memory::kRtMutexSentinelPrio, kDelta});
                assert(chk.ok);
            }
        }

        walkreplay::CanaryIn canary_in(bool armed = true) const {
            walkreplay::CanaryIn in{};
            in.landed = sbase;
            in.img_base = kImgBase;
            in.img_end = kImgEnd;
            in.direct_map_end = kDmMeasured;
            in.plant_buf = buf.data();
            in.plant_len = buf.size();
            in.payload_delta = kDelta;
            in.slot_armed = armed;
            in.page_base = sbase;
            in.slot_va = slot;
            in.slot_node_va = node;
            return in;
        }
    };

    void mutate(std::vector<unsigned char> &buf, std::size_t off,
                std::uint64_t value) {
        std::memcpy(buf.data() + off, &value, sizeof(value));
    }

    bool contains(const char *haystack, const char *needle) {
        return haystack != nullptr && std::strstr(haystack, needle) != nullptr;
    }

} // namespace

int main(void) {
    PlantFixture fx;
    fx.build();

    /* ---- (A) canary_word_recycled: the night-1 signature predicate ---- */
    for (std::uint64_t w : kRecycledWords) {
        assert(walkreplay::canary_word_recycled(w));
    }
    for (std::uint64_t w : kNonRecycledWords) {
        assert(!walkreplay::canary_word_recycled(w));
    }

    /* ---- (B) reason tokens: the mandated vocabulary, verbatim ---- */
    assert(std::strcmp(walkreplay::canary_reason_token(
                   walkreplay::CanaryReason::WrongRegion),
               "wrong_region") == 0);
    assert(std::strcmp(walkreplay::canary_reason_token(
                   walkreplay::CanaryReason::SlotRecycled),
               "slot_recycled") == 0);
    assert(std::strcmp(walkreplay::canary_reason_token(
                   walkreplay::CanaryReason::ForeignNeighbor),
               "foreign_neighbor") == 0);

    /* ---- (C) happy path: the real fixture + winner landing => ok ---- */
    {
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(v.ok);
        assert(v.why[0] == '\0');
        char line[walkreplay::kCanaryStampCap];
        const std::size_t n = walkreplay::canary_stamp_line(
                line, sizeof(line), v, fx.sbase, kImgEnd);
        assert(n < sizeof(line));
        assert(std::strcmp(line,
                           "CANARY verdict=ok landed=ffffff887eb90000 "
                           "img_end=ffffff8038000000") == 0);
    }

    /* every observed-good landing passes the region check (slot disarmed so
     * the verdict isolates the arithmetic; the fixture stays healthy) */
    for (std::uintptr_t landed : kGoodLandings) {
        auto in = fx.canary_in(false);
        in.landed = landed;
        in.page_base = landed;
        const auto v = walkreplay::prewalk_canary(in);
        assert(v.ok);
    }

    /* ---- (D) wrong_region: trace vectors + boundary contract ---- */
    {
        auto in = fx.canary_in(true);
        in.landed = kNight2Bad; /* img_end + ~99 MB: the mid-walk panic page */
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok);
        assert(v.reason == walkreplay::CanaryReason::WrongRegion);
        assert(std::strcmp(v.why, "image-adjacent-gap") == 0);
        assert(v.got == kNight2Bad);
        char line[walkreplay::kCanaryStampCap];
        (void) walkreplay::canary_stamp_line(line, sizeof(line), v, kNight2Bad,
                         kImgEnd);
        assert(std::strcmp(line,
                           "CANARY verdict=bad reason=wrong_region "
                           "landed=ffffff803e258000 img_end=ffffff8038000000") ==
               0);
    }
    {
        auto in = fx.canary_in(true);
        in.landed = kNight2Att1; /* img_end + ~0.74 GiB: still inside the gap */
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::WrongRegion);
        assert(std::strcmp(v.why, "image-adjacent-gap") == 0);
    }
    { /* null landing */
        auto in = fx.canary_in(true);
        in.landed = 0;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::WrongRegion);
        assert(std::strcmp(v.why, "null-landing") == 0);
    }
    { /* below the image */
        auto in = fx.canary_in(true);
        in.landed = kImgBase - 0x1000;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::WrongRegion);
        assert(std::strcmp(v.why, "below-image") == 0);
    }
    { /* inside the image text */
        auto in = fx.canary_in(true);
        in.landed = kImgBase + 0x1000;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::WrongRegion);
        assert(std::strcmp(v.why, "image-adjacent-gap") == 0);
    }
    { /* gap boundary: img_end + kMinGap - 8 is bad, img_end + kMinGap is ok */
        auto in = fx.canary_in(false);
        in.landed = kImgEnd + kMinGap - 8;
        assert(!walkreplay::prewalk_canary(in).ok);
        in.landed = kImgEnd + kMinGap;
        assert(walkreplay::prewalk_canary(in).ok);
    }
    { /* direct-map upper bound: measured end rejects at/above it */
        auto in = fx.canary_in(false);
        in.landed = kDmMeasured - 8;
        assert(walkreplay::prewalk_canary(in).ok);
        in.landed = kDmMeasured;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::WrongRegion);
        assert(std::strcmp(v.why, "above-direct-map") == 0);
    }
    { /* the built-in default end accepts the night-1 measured-end pages */
        auto in = fx.canary_in(false);
        in.direct_map_end = kDmDefault;
        in.landed = kDmMeasured;
        assert(walkreplay::prewalk_canary(in).ok);
    }
    { /* degenerate span fails closed */
        auto in = fx.canary_in(true);
        in.img_end = kImgBase;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::WrongRegion);
        assert(std::strcmp(v.why, "span-invalid") == 0);
    }
    { /* unrefined direct-map bound (<= img_end) disables the upper clause */
        auto in = fx.canary_in(false);
        in.direct_map_end = kImgEnd;
        in.landed = 0xfffffff000000000ULL; /* far above any real map */
        assert(walkreplay::prewalk_canary(in).ok);
    }

    /* ---- (E) slot_recycled: armed-window expectation + signatures ---- */
    { /* healthy armed slot already covered by (C); now corrupt one word */
        auto save = fx.buf;
        mutate(fx.buf, fx.slot_local /* wait_lock slot */, 0x2040ULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(!v.ok);
        assert(v.reason == walkreplay::CanaryReason::SlotRecycled);
        assert(std::strcmp(v.why, "recycled-signature") == 0);
        assert(v.off == fx.slot_local);
        assert(v.want == 0 && v.got == 0x2040ULL);
        fx.buf = save;
    }
    { /* canary tail word carries the signature */
        auto save = fx.buf;
        mutate(fx.buf, fx.slot_local + 0x20, 0x2080ULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(!v.ok && v.reason == walkreplay::CanaryReason::SlotRecycled);
        assert(std::strcmp(v.why, "recycled-signature") == 0);
        assert(v.off == fx.slot_local + 0x20);
        fx.buf = save;
    }
    { /* non-signature garbage names plant-mismatch */
        auto save = fx.buf;
        mutate(fx.buf, fx.slot_local + 0x08, 0xdeadbeefdeadbeefULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(!v.ok && v.reason == walkreplay::CanaryReason::SlotRecycled);
        assert(std::strcmp(v.why, "plant-mismatch") == 0);
        assert(v.want == fx.node); /* rb_root.rb_node expectation */
        fx.buf = save;
    }
    { /* the SECOND chunk copy is checked too */
        auto save = fx.buf;
        mutate(fx.buf,
               fx.slot_local + attack::kPayloadChunkSize + 0x10, 0x20c0ULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(!v.ok && v.reason == walkreplay::CanaryReason::SlotRecycled);
        assert(std::strcmp(v.why, "recycled-signature") == 0);
        assert(v.off ==
               fx.slot_local + attack::kPayloadChunkSize + 0x10);
        fx.buf = save;
    }
    { /* window outside the chunk (defensive; delta 0 + slot near chunk end) */
        auto in = fx.canary_in();
        in.payload_delta = 0; /* tcp convention */
        in.slot_va = fx.sbase + 0x7fe0;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::SlotRecycled);
        assert(std::strcmp(v.why, "window-unrepresentable") == 0);
        assert(v.off == static_cast<std::size_t>(-1));
    }
    { /* armed slot + absent buffer fails closed at the SLOT check (order) */
        auto in = fx.canary_in();
        in.plant_buf = nullptr;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::SlotRecycled);
        assert(std::strcmp(v.why, "buffer-absent") == 0);
    }

    /* ---- (F) foreign_neighbor: band sampling + selectivity ---- */
    { /* first word of chunk copy 0 */
        auto save = fx.buf;
        mutate(fx.buf, 0x0000, 0ULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(!v.ok);
        assert(v.reason == walkreplay::CanaryReason::ForeignNeighbor);
        assert(std::strcmp(v.why, "stamp-mismatch") == 0);
        assert(v.off == 0x0000);
        assert(v.want == walkreplay::canary_expect_word(0x0000, kDelta));
        assert(v.got == 0);
        fx.buf = save;
    }
    { /* last word of chunk copy 1 (the mirror band) */
        auto save = fx.buf;
        const std::size_t off =
                attack::kPayloadChunkSize + attack::kPayloadChunkSize - 8;
        mutate(fx.buf, off, 0x2100ULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(!v.ok &&
               v.reason == walkreplay::CanaryReason::ForeignNeighbor);
        assert(v.off == off);
        fx.buf = save;
    }
    { /* tail band of chunk copy 0 */
        auto save = fx.buf;
        mutate(fx.buf, attack::kPayloadChunkSize - 8, 0xdead0000beefULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(!v.ok &&
               v.reason == walkreplay::CanaryReason::ForeignNeighbor);
        assert(v.off == attack::kPayloadChunkSize - 8);
        fx.buf = save;
    }
    { /* SELECTIVITY: words outside the bands stay unchecked - the middle of
       the chunk and the slot-area canaries may diverge without tripping the
       neighbor class (the full-image verifier owns those; the canary names
       only the neighborhood). */
        auto save = fx.buf;
        mutate(fx.buf, 0x4000, 0x4141414141414141ULL);
        mutate(fx.buf, 0x2e80, 0x4242424242424242ULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(v.ok);
        /* ... and the PRODUCTION verifier does see them (scope contrast) */
        const auto chk = memory::check_rt_mutex_plant(
                {reinterpret_cast<const std::byte *>(fx.buf.data()),
                 attack::kPayloadChunkSize},
                memory::RtMutexPlantSpec{fx.sbase, fx.slot, fx.node, fx.node,
                                         kInitTask, memory::kRtMutexSentinelPrio,
                                         kDelta});
        assert(!chk.ok);
        fx.buf = save;
    }
    { /* absent buffer fails closed */
        auto in = fx.canary_in(false);
        in.plant_buf = nullptr;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok &&
               v.reason == walkreplay::CanaryReason::ForeignNeighbor);
        assert(std::strcmp(v.why, "buffer-absent") == 0);
    }
    { /* short buffer fails closed */
        auto in = fx.canary_in(false);
        in.plant_len = attack::kPayloadChunkSize; /* one copy only */
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok &&
               v.reason == walkreplay::CanaryReason::ForeignNeighbor);
        assert(std::strcmp(v.why, "buffer-absent") == 0);
    }

    /* ---- (G) check order: first failure wins ---- */
    { /* wrong region beats everything */
        auto save = fx.buf;
        mutate(fx.buf, fx.slot_local, 0x2040ULL);
        mutate(fx.buf, 0x0000, 0ULL);
        auto in = fx.canary_in();
        in.landed = kNight2Bad;
        in.page_base = kNight2Bad;
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok &&
               v.reason == walkreplay::CanaryReason::WrongRegion);
        fx.buf = save;
    }
    { /* slot_recycled beats foreign_neighbor */
        auto save = fx.buf;
        mutate(fx.buf, fx.slot_local + 0x28, 0x2080ULL);
        mutate(fx.buf, attack::kPayloadChunkSize - 8, 0xdead0000beefULL);
        const auto v = walkreplay::prewalk_canary(fx.canary_in());
        assert(!v.ok &&
               v.reason == walkreplay::CanaryReason::SlotRecycled);
        fx.buf = save;
    }

    /* ---- (H) stamp grammar + truncation safety ---- */
    {
        walkreplay::CanaryVerdict v{};
        v.ok = false;
        v.reason = walkreplay::CanaryReason::SlotRecycled;
        char line[walkreplay::kCanaryStampCap];
        (void) walkreplay::canary_stamp_line(line, sizeof(line), v,
                         kWinnerLanding, kImgEnd);
        assert(std::strcmp(line,
                           "CANARY verdict=bad reason=slot_recycled "
                           "landed=ffffff887eb90000 img_end=ffffff8038000000") ==
               0);
        v.reason = walkreplay::CanaryReason::ForeignNeighbor;
        (void) walkreplay::canary_stamp_line(line, sizeof(line), v,
                         kWinnerLanding, kImgEnd);
        assert(std::strcmp(line,
                           "CANARY verdict=bad reason=foreign_neighbor "
                           "landed=ffffff887eb90000 img_end=ffffff8038000000") ==
               0);
    }
    { /* truncated cap: in-buffer NUL, no overflow, intended length reported */
        char small[16];
        std::memset(small, 0xAA, sizeof(small));
        walkreplay::CanaryVerdict v{};
        v.ok = true;
        const std::size_t n = walkreplay::canary_stamp_line(
                small, sizeof(small), v, kWinnerLanding, kImgEnd);
        assert(n > sizeof(small));           /* intended length exceeds cap */
        assert(small[sizeof(small) - 1] == '\0'); /* NUL-terminated in-buffer */
        assert(std::memcmp(small, "CANARY verdict", 13) == 0);
    }
    { /* detail line carries the forensic context */
        auto save = fx.buf;
        mutate(fx.buf, fx.slot_local + 0x30, 0x20c0ULL);
        const auto in = fx.canary_in();
        const auto v = walkreplay::prewalk_canary(in);
        assert(!v.ok && v.reason == walkreplay::CanaryReason::SlotRecycled);
        char det[walkreplay::kCanaryDetailCap];
        const std::size_t n = walkreplay::canary_detail_line(
                det, sizeof(det), v, in);
        assert(n < sizeof(det));
        assert(contains(det, "reason=slot_recycled"));
        assert(contains(det, "why=recycled-signature"));
        assert(contains(det, "landed=ffffff887eb90000"));
        assert(contains(det, "img_end=ffffff8038000000"));
        assert(contains(det, "off="));
        assert(contains(det, "want="));
        assert(contains(det, "got=00000000000020c0"));
        fx.buf = save;
    }
    { /* ok verdict detail renders why=- */
        const auto in = fx.canary_in();
        const auto v = walkreplay::prewalk_canary(in);
        assert(v.ok);
        char det[walkreplay::kCanaryDetailCap];
        (void) walkreplay::canary_detail_line(det, sizeof(det), v, in);
        assert(contains(det, "why=-"));
    }

    std::printf("ALL PREWALK CANARY CHECKS PASSED\n");
    return 0;
}