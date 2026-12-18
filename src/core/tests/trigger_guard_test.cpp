/* pass6.3 R3 host vectors for the fail-closed trigger guard. The device
 * evidence (DIAGNOSIS8): firing sched_setattr_tid into a degraded chain
 * (EBADF + not-parked) panicked the kernel after 4+ healthy completions in
 * the same run; the healthy arm signature is requeue_errno == 35. */
#include "race/trigger_guard.hpp"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>

using namespace ghostlock::race;

static TriggerGuardState healthy() {
    TriggerGuardState s{};
    s.waiter_waiting = 1;
    s.route_done = 0;
    s.requeue_errno = kRequeueArmedErrno; /* 35: the armed signature */
    s.requeue_ret = -1;
    s.armed_target = 0x11111111u;
    s.armed_chain = 0x22222222u;
    s.target = 0x11111111u;
    s.chain = 0x22222222u;
    s.guard_enabled = true;
    /* pass6.8 (DIAGNOSIS13 §2): healthy() mirrors the S1/S3/S4 healthy-arm
     * signature - owner_chain_done==0 (the pass6.7 gate wrongly required 1). */
    s.owner_chain_done = 0;
    s.deposit_age_us = 1000;
    s.walk_done = 0;
    return s;
}

int32_t main() {
    /* healthy state -> pass */
    {
        const auto v = trigger_guard_check(healthy());
        assert(v.ok && !v.bypassed && v.reason[0] == 0);
    }
    /* GL_TRIGGER_GUARD=0 -> bypass, logged state */
    {
        auto s = healthy();
        s.guard_enabled = false;
        const auto v = trigger_guard_check(s);
        assert(v.ok && v.bypassed);
        assert(std::strcmp(v.reason, "disabled") == 0);
    }
    /* the bypass wins even over a degraded chain (owner experiments) */
    {
        auto s = healthy();
        s.guard_enabled = false;
        s.waiter_waiting = 0;
        s.requeue_errno = 9;
        const auto v = trigger_guard_check(s);
        assert(v.ok && v.bypassed);
    }
    /* not parked: waiter never armed */
    {
        auto s = healthy();
        s.waiter_waiting = 0;
        const auto v = trigger_guard_check(s);
        assert(!v.ok && !v.bypassed);
        assert(std::strcmp(v.reason, "not-parked") == 0);
    }
    /* not parked: route already done */
    {
        auto s = healthy();
        s.route_done = 1;
        const auto v = trigger_guard_check(s);
        assert(!v.ok && std::strcmp(v.reason, "not-parked") == 0);
    }
    /* degraded chain: EBADF requeue (tonight's fatal signature) */
    {
        auto s = healthy();
        s.requeue_errno = 9;
        const auto v = trigger_guard_check(s);
        assert(!v.ok);
        assert(std::strcmp(v.reason, "requeue-not-armed") == 0);
    }
    /* any non-35 requeue result aborts (including success=0) */
    {
        auto s = healthy();
        s.requeue_errno = 0;
        assert(!trigger_guard_check(s).ok);
    }
    /* pass6.4 R1: word drift is FORENSIC ONLY - a mutated word state must
     * PASS (the pass6.3 identity check aborted every healthy trigger because
     * the word legitimately mutates during PI chain processing). */
    {
        auto s = healthy();
        s.target = s.armed_target ^ 0x80000000u;
        s.chain = s.armed_chain + 7u;
        s.wait = 0x80005f7fu;
        const auto v = trigger_guard_check(s);
        assert(v.ok && !v.bypassed && v.reason[0] == 0);
    }
    {
        /* even zeroed words against nonzero arming snapshots pass: the
         * drift alone is not evidence of degradation */
        auto s = healthy();
        s.target = 0;
        s.chain = 0;
        assert(trigger_guard_check(s).ok);
    }
    /* the armed signature constant is the observed healthy value */
    assert(kRequeueArmedErrno == 35);

    /* CHAINSTATE carries both expect= and cur= views of the words */
    {
        auto s = healthy();
        s.armed_target = 0x11111111u;
        s.armed_chain = 0x22222222u;
        s.target = 0xaaaaaaaau;
        s.chain = 0xbbbbbbbbu;
        s.wait = 0x80005f7fu;
        s.owner_chain_done = 1;
        s.consumer_inflight = 1;
        char line[384];
        const std::size_t n =
                trigger_chainstate_line(line, sizeof(line), 3, s, "pass");
        assert(n > 0 && n < sizeof(line));
        const std::string text(line);
        assert(text.rfind("CHAINSTATE attempt=3 ", 0) == 0);
        assert(text.find("wait=2147508095") != std::string::npos);
        assert(text.find("target=2863311530") != std::string::npos);
        assert(text.find("chain=3149642683") != std::string::npos);
        assert(text.find("cur_target=2863311530") != std::string::npos);
        assert(text.find("cur_chain=3149642683") != std::string::npos);
        assert(text.find("expect_target=286331153") != std::string::npos);
        assert(text.find("expect_chain=572662306") != std::string::npos);
        assert(text.find("parked=1") != std::string::npos);
        assert(text.find("requeue_errno=35") != std::string::npos);
        assert(text.find("requeue_ret=-1") != std::string::npos);
        assert(text.find("owner_chain_done=1") != std::string::npos);
        assert(text.find("consumer_inflight=1") != std::string::npos);
        assert(text.find("guard=pass") != std::string::npos);
        assert(line[n - 1] == '\n');
    }
    /* pass6.7 (DIAGNOSIS12 §5): the arm-side preconditions added for the
 * H1 class - the requeue-state settlement, the deposit freshness ceiling
 * and the single-walk-per-slot policy. */
    /* pass6.8 (DIAGNOSIS13 §2): the pass6.7 owner_chain_done gate is REFUTED
     * and removed. The S1/S3/S4 healthy snapshot (owner_chain_done=0) must PASS
     * - this is the regression that would have caught the pass6.7 false-positive
     * gate (which aborted EVERY healthy arm). Both values pass: the field no
     * longer gates. */
    {
        auto s = healthy();
        s.owner_chain_done = 0;
        const auto v = trigger_guard_check(s);
        assert(v.ok && !v.bypassed && v.reason[0] == 0);
    }
    {
        auto s = healthy();
        s.owner_chain_done = 1;
        assert(trigger_guard_check(s).ok);
    }
    /* pass6.7 (DIAGNOSIS12 §5): the deposit freshness ceiling + single-walk
     * still fail closed (these were NOT the blocker and are kept). */
    {
        auto s = healthy();
        s.deposit_age_us = kMaxDepositToArmUs + 1;
        const auto v = trigger_guard_check(s);
        assert(!v.ok && std::strcmp(v.reason, "stale-deposit") == 0);
    }
    {
        auto s = healthy();
        s.deposit_age_us = -1;
        assert(!trigger_guard_check(s).ok);
    }
    {
        auto s = healthy();
        s.walk_done = 1;
        const auto v = trigger_guard_check(s);
        assert(!v.ok && std::strcmp(v.reason, "slot-already-walked") == 0);
    }
    /* pass6.8 (DIAGNOSIS13 §3): the arm-decision table - ONE line carries every
     * precondition as name=value:PASS/FAIL, the REFUTED owner_chain_done gate,
     * and the verdict (all PASS on a healthy arm). */
    {
        auto s = healthy();
        s.owner_chain_done = 0;
        s.deposit_age_us = 59419; /* the S8 observed value */
        char line[512];
        const std::size_t n =
                trigger_guard_decision_line(line, sizeof(line), 7, 3, s);
        assert(n > 0 && n < sizeof(line));
        const std::string text(line);
        assert(text.rfind("GUARD arm_id=7 attempt=3 ", 0) == 0);
        assert(text.find("parked=1:PASS") != std::string::npos);
        assert(text.find("route_done=0:PASS") != std::string::npos);
        assert(text.find("requeue_errno=35:PASS") != std::string::npos);
        assert(text.find("deposit_age_us=59419:PASS") != std::string::npos);
        assert(text.find("walk_done=0:PASS") != std::string::npos);
        assert(text.find("owner_chain_done=0:REFUTED(ignored)") !=
               std::string::npos);
        assert(text.find("verdict=pass") != std::string::npos);
        assert(line[n - 1] == '\n');
    }
    /* the decision line shows the FAIL + abort verdict on a stale deposit */
    {
        auto s = healthy();
        s.deposit_age_us = kMaxDepositToArmUs + 1;
        char line[512];
        const std::size_t n =
                trigger_guard_decision_line(line, sizeof(line), 8, 1, s);
        assert(n > 0 && n < sizeof(line));
        const std::string text(line);
        assert(text.find("deposit_age_us=250001:FAIL") != std::string::npos);
        assert(text.find("verdict=abort:stale-deposit") != std::string::npos);
    }
    return 0;
}
