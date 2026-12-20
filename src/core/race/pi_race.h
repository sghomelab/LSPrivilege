#ifndef PI_RACE_H
#define PI_RACE_H

#include "memory/payload_builder.h"
#include "route/route_status.h"
#include "support/native_resource.hpp"

#include <pthread.h>
#include <atomic>
#include <cstdint>

namespace ghostlock::race {
    /* Owns one PI race attempt: the two PI futexes the waiter walks, the three
     * worker threads and the route outcome. The atomics stay public because the
     * route operations read and write them from their hot loops; this class owns
     * the lifecycle that used to be spread across main.cpp helpers: creation
     * order (consumer -> owner -> waiter), the stop signal and the join order
     * (waiter -> owner -> consumer). */
    class PiRace final {
    public:
        PiRace() noexcept = default;

        PiRace(const PiRace &) = delete;

        PiRace &operator=(const PiRace &) = delete;

        ~PiRace() noexcept = default;

        /* All state returns to its reset value. The fast_repair latch is owned by
         * the caller (reset_main_route_state preserves it across resets). */
        [[nodiscard]] bool reset(uint32_t initial_delay_usec, int32_t main_cpu,
                                 int32_t consumer_cpu) noexcept;

        /* consumer -> owner -> waiter, matching the original creation order. On a
         * partial failure every already-started worker is asked to stop and joined
         * before the pthread_create error is returned. */
        [[nodiscard]] int32_t start_threads(void *(*waiter_entry)(void *),
                                        void *(*owner_entry)(void *),
                                        void *(*consumer_entry)(void *),
                                        const ghostlock::memory::WriteRequest *route_request) noexcept;

        /* Waits for the route to finish and returns its outcome. A route that
         * reports Ok without a consumer call and success has not won the race, so
         * the returned outcome degrades to Retryable, matching the bool the
         * previous free function returned. The wait is bounded by the
         * profile's race_route_done_timeout_ms (default 12 s); a timeout
         * returns ROUTE_DIRTY_FAILURE so the caller exits without reaching
         * the W stages. */
        [[nodiscard]] ghostlock::route::RouteStatus run() noexcept;

        /* Business stop signal for the three workers; idempotent. */
        void request_stop() noexcept;

        /* waiter -> owner -> consumer join order; idempotent. */
        [[nodiscard]] int32_t join() noexcept;

        /* Testable counter merge used by run(): Ok with zero calls or zero
         * successes is not a routed attempt. */
        [[nodiscard]] static ghostlock::route::RouteStatus outcome_with_counters(
            const ghostlock::route::RouteStatus &outcome, int32_t calls, int32_t success) noexcept;

        /* C atomics cannot carry initializers in C++; static instances are
         * zero-initialized and every dynamic path calls reset() first.
         * Memory order: the hot-path stores/loads keep the original default
         * (sequentially consistent) semantics and reset() keeps the previous
         * relaxed stores. Do not relax either without a dedicated race gate. */
        uint32_t wait_futex = 0;
        uint32_t target_futex = 0;
        uint32_t chain_futex = 0;
        std::atomic<int32_t> waiter_ready;
        std::atomic<int32_t> waiter_waiting;
        std::atomic<int32_t> owner_started;
        std::atomic<int32_t> requeue_done;
        std::atomic<int32_t> owner_chain_done;
        std::atomic<int32_t> owner_stop;
        std::atomic<int32_t> route_done;
        std::atomic<int32_t> owner_tid;
        std::atomic<int32_t> waiter_tid;
        std::atomic<int32_t> consumer_go;
        std::atomic<int32_t> consumer_stop;
        std::atomic<int32_t> consumer_calls;
        std::atomic<int32_t> consumer_success;
        std::atomic<int32_t> consumer_inflight;
        std::atomic<uint32_t> route_delay_usec;
        std::atomic<int32_t> fast_repair;
        int32_t main_cpu = 0;
        int32_t consumer_cpu = 0;
        ghostlock::support::PthreadOwner waiter_owner;
        ghostlock::support::PthreadOwner owner_owner;
        ghostlock::support::PthreadOwner consumer_owner;
        const ghostlock::memory::WriteRequest *request = nullptr;
        ghostlock::route::RouteStatus route_status{};

        /* Diagnostic fields, appended last on purpose: the goal-B key=value
         * race-state dumps read them, and keeping them after every
         * kernel-visible field leaves the offsets used by the
         * cmp_disasm-gated worker threads unchanged. */
        std::atomic<int32_t> requeue_errno;
        std::atomic<int64_t> run_start_ms;
        /* pass6.3 R3/R4: arming snapshots for the trigger guard and the last
         * CMP_REQUEUE_PI return for the CHAINSTATE line. Appended after every
         * kernel-visible field so the cmp_disasm-gated worker threads keep
         * their field offsets. */
        std::atomic<int64_t> requeue_ret;
        std::atomic<uint32_t> armed_target_word;
        std::atomic<uint32_t> armed_chain_word;
        /* pass6.6 (DIAGNOSIS11 §4): the armed plant identity + deposit
         * timestamp for the consumer's atomic-arm re-read and ARM_TIMING.
         * Static plant data - never part of the guard comparison set. */
        std::atomic<std::uintptr_t> armed_lock_slot;
        std::atomic<std::uintptr_t> armed_lock_node;
        std::atomic<int64_t> armed_deposit_us;
        /* pass6.8 (DIAGNOSIS13 §3): arm_id is a monotonic per-run arm counter
         * (NOT reset per route) so every arm-decision / fire / outcome line in a
         * multi-route trace is unambiguous; requeue_issued_us (reset per route)
         * lets the owner timeline report the requeue->owner_chain_done delta
         * (the pass6.7-gate refutation). */
        std::atomic<int32_t> arm_id;
        std::atomic<int64_t> requeue_issued_us;

    private:
        [[nodiscard]] int32_t abort_startup() noexcept;
    };
} // namespace ghostlock::race

#endif
