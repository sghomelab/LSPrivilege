#ifndef GHOSTLOCK_RACE_TRIGGER_GUARD_HPP
#define GHOSTLOCK_RACE_TRIGGER_GUARD_HPP

/* pass6.3 R3: fail-closed consumer trigger guard (the only intentional
 * behavior change of this pass). Device evidence (DIAGNOSIS8): the PI walk
 * driven by sched_setattr_tid is only safe on an ARMED chain. Healthy arm
 * signature = the CMP_REQUEUE_PI trigger reported errno 35 (EDEADLK, the
 * owner-takes-chain-futex-first poison; the owner brief labels it "EAGAIN
 * (errno 35)" - the NUMBER is the contract), the waiter is still parked, and
 * the target/chain futex words still match their arming snapshots. Firing
 * into a DEGRADED chain (EBADF + not-parked, pi_blocked_on=0) panicked the
 * kernel after 4+ healthy completions in the same run. The guard turns every
 * such case into an informative, survivable abort. Pure predicate so the
 * contract is host-testable. */

#include <cstdint>

namespace ghostlock::race {
    /* Healthy-arm signature of the CMP_REQUEUE_PI trigger (errno 35 =
     * EDEADLK on Linux/Android). */
    inline constexpr int32_t kRequeueArmedErrno = 35;

    struct TriggerGuardState {
        int32_t waiter_waiting; /* park armed (waiter event=park fired) */
        int32_t route_done;     /* nonzero: waiter no longer parked */
        int32_t requeue_errno;  /* last CMP_REQUEUE_PI errno */
        int64_t requeue_ret;    /* last CMP_REQUEUE_PI return */
        uint32_t armed_target;  /* target word at arming */
        uint32_t armed_chain;   /* chain word at arming */
        uint32_t target;        /* target word now */
        uint32_t chain;         /* chain word now */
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
        if (s.target != s.armed_target) {
            return {false, "target-word-changed", false};
        }
        if (s.chain != s.armed_chain) {
            return {false, "chain-word-changed", false};
        }
        return {true, "", false};
    }
} // namespace ghostlock::race

#endif // GHOSTLOCK_RACE_TRIGGER_GUARD_HPP
