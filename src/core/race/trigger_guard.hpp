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

    /* pass6.7 (DIAGNOSIS12 §5): the freshness ceiling for the deposit->arm
 * window. The healthy path is the route's own handshake (deposit -> settle
 * -> CMP_REQUEUE_PI -> consumer guard), tens of milliseconds; anything past
 * this ceiling is a stale deposit and the live page has had that long to be
 * recycled (the H1 class the pass6.6 oops proved fatal). Fail closed. */
    inline constexpr int64_t kMaxDepositToArmUs = 250000;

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
        /* pass6.7 additions (appended: no reordering) */
        int64_t deposit_age_us; /* now - armed_deposit_us at arm time */
        int32_t walk_done;      /* the armed slot already delivered a walk */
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
        /* pass6.8 (DIAGNOSIS13 §2): the pass6.7 R1 owner_chain_done==1 gate
         * is REMOVED - it is a false-positive machine. Every healthy arm in
         * history (S1 W1-verified, S3, S4) fired with owner_chain_done==0;
         * owner_chain_done==1 has NEVER occurred at arm time. Mechanism: the
         * owner thread stores owner_chain_done (threads.cpp owner_thread)
         * only after its FUTEX_LOCK_PI on chain_futex returns, which cannot
         * happen until the waiter releases chain_futex (threads.cpp
         * waiter_thread: route_done.store(1) THEN FUTEX_UNLOCK_PI). So
         * owner_chain_done==1 is mutually exclusive with route_done==0, the
         * parked state this very function requires above - the gate aborted
         * EVERY healthy arm. Same failure mode as the pass6.3 word-identity
         * check (DIAGNOSIS9 §guard): a field that legitimately mutates DURING
         * PI chain processing is not a settled-signal. No substitute gate: the
         * chain is mid-processing at arm time BY DESIGN (that IS the write
         * mechanism), so there is no chain-settled signal that is 1 on healthy
         * arms. Drop the gate; rely on the proven contract below. */
        /* pass6.7 R2 (the tightest arm window): one armed walk per slot -
         * the walk's own requeue mutates the tree, so a second walk is pure
         * exposure with no write left to deliver. */
        if (s.walk_done != 0) {
            return {false, "slot-already-walked", false};
        }
        /* pass6.7 R3 (freshness): a stale deposit is the H1 exposure
         * window; refuse to arm outside the ceiling. */
        if (s.deposit_age_us < 0 || s.deposit_age_us > kMaxDepositToArmUs) {
            return {false, "stale-deposit", false};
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
                "owner_chain_done=%d consumer_inflight=%d "
                "deposit_age_us=%lld walk_done=%d guard=%s\n",
                attempt, s.wait, s.target, s.chain, s.target, s.chain,
                s.armed_target, s.armed_chain,
                (s.waiter_waiting != 0 && s.route_done == 0) ? 1 : 0,
                s.requeue_errno, static_cast<long>(s.requeue_ret),
                s.owner_chain_done, s.consumer_inflight,
                static_cast<long long>(s.deposit_age_us), s.walk_done,
                guard_token != nullptr ? guard_token : "?");
        if (n <= 0) return 0;
        return static_cast<std::size_t>(n) < cap
                       ? static_cast<std::size_t>(n)
                       : cap - 1;
    }

    /* pass6.8 (DIAGNOSIS13 §3): the arm-decision table. ONE line = the whole
     * decision, healthy or not: every live precondition as name=value:PASS/FAIL,
     * the removed owner_chain_done gate reported as REFUTED(ignored) (so the
     * trace shows it was present but intentionally NOT gating), and the guard's
     * authoritative verdict. Logged on PASS (all :PASS) and on FAIL (the
     * failing field shows :FAIL). Replaces the old bare `reason=` abort. Pure
     * predicate + formatter so it is host-testable. */
    [[nodiscard]] inline std::size_t trigger_guard_decision_line(
            char *out, std::size_t cap, int32_t arm_id, int32_t attempt,
            const TriggerGuardState &s) noexcept {
        if (out == nullptr || cap == 0) return 0;
        const auto pf = [](bool pass) { return pass ? "PASS" : "FAIL"; };
        const bool parked_pass = (s.waiter_waiting != 0);
        const bool route_pass = (s.route_done == 0);
        const bool requeue_pass = (s.requeue_errno == kRequeueArmedErrno);
        const bool fresh_pass =
                (s.deposit_age_us >= 0 && s.deposit_age_us <= kMaxDepositToArmUs);
        const bool walk_pass = (s.walk_done == 0);
        const TriggerGuardVerdict v = trigger_guard_check(s);
        char verdict[64];
        if (v.ok) {
            snprintf(verdict, sizeof(verdict), "%s",
                     v.bypassed ? "bypass" : "pass");
        } else {
            snprintf(verdict, sizeof(verdict), "abort:%s", v.reason);
        }
        const int n = snprintf(
                out, cap,
                "GUARD arm_id=%d attempt=%d parked=%d:%s route_done=%d:%s "
                "requeue_errno=%d:%s deposit_age_us=%lld:%s walk_done=%d:%s "
                "owner_chain_done=%d:REFUTED(ignored) verdict=%s\n",
                arm_id, attempt,
                parked_pass ? 1 : 0, pf(parked_pass),
                s.route_done, pf(route_pass),
                s.requeue_errno, pf(requeue_pass),
                static_cast<long long>(s.deposit_age_us), pf(fresh_pass),
                s.walk_done, pf(walk_pass),
                s.owner_chain_done, verdict);
        if (n <= 0) return 0;
        return static_cast<std::size_t>(n) < cap
                       ? static_cast<std::size_t>(n)
                       : cap - 1;
    }
} // namespace ghostlock::race

#endif // GHOSTLOCK_RACE_TRIGGER_GUARD_HPP
