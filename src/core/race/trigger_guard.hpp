#ifndef GHOSTLOCK_RACE_TRIGGER_GUARD_HPP
#define GHOSTLOCK_RACE_TRIGGER_GUARD_HPP

/* pass6.3 R3 / pass6.4 R1: fail-closed consumer trigger guard. Device
 * evidence (DIAGNOSIS8/9): the PI walk driven by sched_setattr_tid is only
 * safe on an ARMED chain. Healthy arm signature = the CMP_REQUEUE_PI trigger
 * reported errno 35 (EDEADLK, the owner-takes-chain-futex-first poison; the
 * owner brief labels it "EAGAIN (errno 35)" - the NUMBER is the contract).
 * Firing into a DEGRADED chain (EBADF + not-parked) panicked the kernel.
 *
 * pass6.4 R1 CORRECTION: the pass6.3 bit-identity check ("word unchanged
 * since arming") was a false-positive machine - the futex word legitimately
 * mutates during PI chain processing (that IS the mechanism), so it aborted
 * EVERY trigger including healthy ones. Word drift is now FORENSIC ONLY:
 * CHAINSTATE prints expect=<arm-time> next to cur=<current> and the guard
 * only checks what cannot be healthy: the park state and the requeue
 * signature. Pure predicate so the contract is host-testable. */

#include <cstdint>
#include <cstdio>

namespace ghostlock::race {
    /* Healthy-arm signature of the CMP_REQUEUE_PI trigger (errno 35 =
     * EDEADLK on Linux/Android; "EAGAIN (errno 35)" in the owner brief). */
    inline constexpr int32_t kRequeueArmedErrno = 35;

    struct TriggerGuardState {
        int32_t waiter_waiting; /* park armed (waiter event=park fired) */
        int32_t route_done;     /* nonzero: waiter no longer parked */
        int32_t requeue_errno;  /* last CMP_REQUEUE_PI errno */
        int64_t requeue_ret;    /* last CMP_REQUEUE_PI return */
        uint32_t armed_target;  /* target word at arming (forensic) */
        uint32_t armed_chain;   /* chain word at arming (forensic) */
        uint32_t target;        /* target word now */
        uint32_t chain;         /* chain word now */
        uint32_t wait;          /* wait word now (forensic) */
        int32_t owner_chain_done;
        int32_t consumer_inflight;
        bool guard_enabled;     /* GL_TRIGGER_GUARD=0 -> false */
    };

    struct TriggerGuardVerdict {
        bool ok;
        const char *reason; /* "" on pass, "disabled" on bypass, else the
                             * failing precondition */
        bool bypassed;
    };

    [[nodiscard]] inline TriggerGuardVerdict trigger_guard_check(
            const TriggerGuardState &s) noexcept {
        if (!s.guard_enabled) return {true, "disabled", true};
        if (s.waiter_waiting == 0 || s.route_done != 0) {
            return {false, "not-parked", false};
        }
        if (s.requeue_errno != kRequeueArmedErrno) {
            return {false, "requeue-not-armed", false};
        }
        /* pass6.4 R1: NO word-identity abort - drift is expected while the PI
         * chain processes and is reported by the CHAINSTATE expect=/cur=
         * fields instead. No structural word check either: a PI futex word
         * is tid+flags, not an address, so the deposit-phase class
         * validators cannot apply without re-creating the false-positive
         * machine (DIAGNOSIS9 §guard). */
        return {true, "", false};
    }

    /* pass6.4 R1: one consolidated CHAINSTATE line per armed attempt.
     * target=/chain= keep their pass6.3 meaning (current words);
     * cur_*=/expect_* make the drift explicit and machine-comparable. */
    [[nodiscard]] inline std::size_t trigger_chainstate_line(
            char *out, std::size_t cap, int32_t attempt,
            const TriggerGuardState &s, const char *guard_token) noexcept {
        if (out == nullptr || cap == 0) return 0;
        const int n = snprintf(
                out, cap,
                "CHAINSTATE attempt=%d wait=%u target=%u chain=%u "
                "cur_target=%u cur_chain=%u expect_target=%u "
                "expect_chain=%u parked=%d requeue_errno=%d requeue_ret=%ld "
                "owner_chain_done=%d consumer_inflight=%d guard=%s\n",
                attempt, s.wait, s.target, s.chain, s.target, s.chain,
                s.armed_target, s.armed_chain,
                (s.waiter_waiting != 0 && s.route_done == 0) ? 1 : 0,
                s.requeue_errno, static_cast<long>(s.requeue_ret),
                s.owner_chain_done, s.consumer_inflight,
                guard_token != nullptr ? guard_token : "?");
        if (n <= 0) return 0;
        return static_cast<std::size_t>(n) < cap
                       ? static_cast<std::size_t>(n)
                       : cap - 1;
    }
} // namespace ghostlock::race

#endif // GHOSTLOCK_RACE_TRIGGER_GUARD_HPP
