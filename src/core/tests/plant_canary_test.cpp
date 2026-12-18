/* pass6.6 gate tests (DIAGNOSIS11 §6):
 *
 *  (a) inventory coverage - every walk-visible offset of the plant page is
 *      either written-by-us or canary-filled (no unwritten walk-visible
 *      field exists);
 *  (b) canary fault-prediction - each canary's fault VA is unique per field,
 *      non-canonical, outside every user VA range, and decodes to the field
 *      offset;
 *  (c) the trigger critical-section static check - the [CRITICAL-BEGIN]/
 *      [CRITICAL-END] region of threads.cpp contains no I/O call;
 *  (d) check_rt_mutex_plant detects a mutated canary field-precisely
 *      (the PLANT_RECYCLED evidence), plus a host-side re-read cost
 *      measurement for the ARM_TIMING expectations. */
#include "attack/write_guard.hpp"
#include "memory/payload_builder.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace ghostlock;

namespace {
    constexpr std::uintptr_t kBase = 0x12340000ULL;
    constexpr std::size_t kChunk = 0x8000;

    std::size_t buf_off(std::uintptr_t page_off) {
        return static_cast<std::size_t>(
                (static_cast<long long>(page_off) - (-0xe80LL)) &
                static_cast<long long>(memory::kRtMutexChunkMask));
    }

    std::string find_source(const char *rel) {
        for (const char *prefix : {"", "src/", "../"}) {
            std::string p = std::string(prefix) + rel;
            std::ifstream f(p);
            if (f.good()) return p;
        }
        return {};
    }
} // namespace

/* (a) inventory coverage + (b) canary fault prediction */
static void test_inventory_coverage() {
    std::vector<unsigned char> chunk(kChunk, 0xAA); /* garbage, not zero */
    std::span<std::byte> span{reinterpret_cast<std::byte *>(chunk.data()),
                              chunk.size()};
    memory::fill_plant_canaries(span, -0xe80LL);
    const std::uint32_t slot_idx = 3;
    const std::uintptr_t slot =
            kBase + attack::spray_lock_slot(0, slot_idx);
    const std::uintptr_t node =
            kBase + attack::rt_mutex_node_va(0, slot_idx);
    const memory::RtMutexPlantSpec spec{
            kBase, slot, node, node, kBase + 0x400000, 140, -0xe80LL};
    assert(memory::plant_rt_mutex(span, spec));

    /* the inventory (DIAGNOSIS11 §2): offset class -> written-by-us? */
    struct Row {
        std::uintptr_t off;
        bool written;
    };
    /* header + node words are written; the slot tail is canary-covered */
    const Row rows[] = {
        {attack::spray_lock_slot(0, slot_idx) - kBase + 0x00, true},
        {attack::spray_lock_slot(0, slot_idx) - kBase + 0x08, true},
        {attack::spray_lock_slot(0, slot_idx) - kBase + 0x10, true},
        {attack::spray_lock_slot(0, slot_idx) - kBase + 0x18, true},
        {attack::rt_mutex_node_va(0, slot_idx) - kBase + 0x00, true},
        {attack::rt_mutex_node_va(0, slot_idx) - kBase + 0x18, true},
        {attack::rt_mutex_node_va(0, slot_idx) - kBase + 0x38, true},
        {attack::rt_mutex_node_va(0, slot_idx) - kBase + 0x48, true},
        /* unowned walk-visible surface (UNKNOWN-ACCESS, conservative) */
        {attack::spray_lock_slot(0, slot_idx) - kBase + 0x20, false},
        {attack::spray_lock_slot(0, slot_idx) - kBase + 0x38, false},
        /* true gaps of the stamp map (canaried) */
        {0x020, false}, {0x0f8, false}, {0x370, false}, {0x3b8, false},
        {0xD40, false}, {0x1FF8, false}, {0x3000, false}, {0x39F8, false},
        {0x52C0, false}, {0x57F8, false},
    };
    for (const Row &r : rows) {
        const std::size_t b = buf_off(r.off);
        std::uint64_t word = 0;
        std::memcpy(&word, chunk.data() + b, 8);
        if (r.written) {
            /* written fields must NOT read as a canary */
            assert(word != memory::rt_mutex_canary(r.off));
        } else {
            /* every unowned walk-visible word must be canary-filled */
            assert(word == memory::rt_mutex_canary(r.off));
        }
    }

    /* (b) canary fault-prediction: unique per field, decodable, and a fault
     * address that can never be confused with a kernel or user pointer. */
    std::uint64_t prev = 0;
    for (std::uintptr_t off = 0; off < 0x8000; off += 8) {
        const std::size_t b = buf_off(off);
        std::uint64_t word = 0;
        std::memcpy(&word, chunk.data() + b, 8);
        if (word == memory::rt_mutex_canary(off)) {
            const std::uint64_t c = word;
            assert(c != prev);                      /* unique per field */
            assert((c >> 48) != 0xffffULL);         /* not kernel-canonical */
            assert((c >> 48) != 0x0000ULL);         /* not user-canonical */
            assert((c & 0xFFFFULL) == (off & 0xFFFFULL)); /* field decode */
            prev = c;
        }
    }
}

/* (c) the critical-section static check + (d) mutation detection */
static void test_critical_section_and_mutation() {
    /* (d) one flipped canary is reported field-precisely */
    std::vector<unsigned char> chunk(kChunk, 0);
    std::span<std::byte> span{reinterpret_cast<std::byte *>(chunk.data()),
                              chunk.size()};
    memory::fill_plant_canaries(span, -0xe80LL);
    const std::uintptr_t slot = kBase + attack::spray_lock_slot(0, 1);
    const std::uintptr_t node = kBase + attack::rt_mutex_node_va(0, 1);
    const memory::RtMutexPlantSpec spec{
            kBase, slot, node, node, kBase + 0x400000, 140, -0xe80LL};
    assert(memory::plant_rt_mutex(span, spec));
    {
        const std::span<const std::byte> view{
                reinterpret_cast<const std::byte *>(chunk.data()),
                chunk.size()};
        assert(memory::check_rt_mutex_plant(view, spec).ok);
        /* mutate one canary word (offset 0x0F38 is outside every owned
         * window and every exclusion) */
        const std::size_t victim = buf_off(0x0F38);
        chunk[victim] ^= 0x5A;
        const auto chk = memory::check_rt_mutex_plant(view, spec);
        assert(!chk.ok);
        assert(std::strcmp(chk.field, "canary") == 0);
        assert(chk.off == victim);
        chunk[victim] ^= 0x5A;
        assert(memory::check_rt_mutex_plant(view, spec).ok);
    }

    /* (c) static check: the [CRITICAL-BEGIN]/[CRITICAL-END] region of the
     * consumer must contain no I/O call - only pure memory, the vDSO clock
     * and the bare sched_setattr_raw syscall. */
    const std::string path = find_source("core/race/threads.cpp");
    assert(!path.empty());
    std::ifstream in(path);
    std::string text((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    const std::size_t b = text.find("[CRITICAL-BEGIN]");
    const std::size_t e = text.find("[CRITICAL-END]");
    assert(b != std::string::npos && e != std::string::npos && e > b);
    const std::string region = text.substr(b, e - b);
    for (const char *forbidden :
         {"gl_log(", "pr_info(", "pr_warning(", "pr_error(", "pr_success(",
          "trial_stage(", "trial_log_fd(", "trial_thread_event(",
          "trial_futex_snap(", "trial_hexmap(", "trial_sys", "write(",
          "fsync", "futex_op(", "usleep(", "sleep(", "nanosleep(",
          "sched_yield(", "syscall(", "open(", "close(", "sendmsg",
          "mmap(", "sched_setattr_tid("}) {
        assert(region.find(forbidden) == std::string::npos);
    }
    /* the one permitted syscall surface + the vDSO clock */
    assert(region.find("sched_setattr_raw(") != std::string::npos);
    assert(region.find("trial_now_us(") != std::string::npos);
    /* and the buffered stamp is flushed after the trigger */
    assert(text.find("flush the buffered stamp", e) != std::string::npos);
}

int32_t main() {
    test_inventory_coverage();
    test_critical_section_and_mutation();
    return 0;
}
