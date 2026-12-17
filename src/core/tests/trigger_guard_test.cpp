/* pass6.3 R3 host vectors for the fail-closed trigger guard. The device
 * evidence (DIAGNOSIS8): firing sched_setattr_tid into a degraded chain
 * (EBADF + not-parked) panicked the kernel after 4+ healthy completions in
 * the same run; the healthy arm signature is requeue_errno == 35. */
#include "race/trigger_guard.hpp"

#include <cassert>
#include <cstdint>
#include <cstring>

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
    /* word drift since arming */
    {
        auto s = healthy();
        s.target = s.armed_target ^ 1u;
        const auto v = trigger_guard_check(s);
        assert(!v.ok);
        assert(std::strcmp(v.reason, "target-word-changed") == 0);
    }
    {
        auto s = healthy();
        s.chain = s.armed_chain ^ 0x80000000u;
        const auto v = trigger_guard_check(s);
        assert(!v.ok);
        assert(std::strcmp(v.reason, "chain-word-changed") == 0);
    }
    /* both words changed reports the first failure (target) */
    {
        auto s = healthy();
        s.target = 0;
        s.chain = 0;
        assert(std::strcmp(trigger_guard_check(s).reason,
                           "target-word-changed") == 0);
    }
    /* the armed signature constant is the observed healthy value */
    assert(kRequeueArmedErrno == 35);
    return 0;
}
