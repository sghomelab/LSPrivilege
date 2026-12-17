#ifndef GHOSTLOCK_SUPPORT_TRIAL_SIGNAL_HPP
#define GHOSTLOCK_SUPPORT_TRIAL_SIGNAL_HPP

/* pass6.3 R6: fatal-signal recorder for the native process. A userspace kill
 * (SIGSEGV/SIGBUS/SIGABRT/SIGFPE/SIGPIPE) must never again be confused with a
 * kernel panic: the handler writes one line
 *
 *   SIGNAL recv sig=<n> tid=<n> addr=<hex> si_code=<n> t=<us>
 *
 * to the trial-log fd and then re-raises the signal with the default
 * disposition. Everything in the handler path is async-signal-safe: raw
 * write(2), clock_gettime(2), syscall(2), sigaction(2), raise(3); the line is
 * formatted by hand (no snprintf). The fd is read from a plain int slot at
 * delivery time, so a sink reopen (write recovery) is picked up automatically. */

#include <cstddef>
#include <cstdint>
#include <csignal>
#include <ctime>
#include <sys/syscall.h>
#include <unistd.h>

namespace ghostlock::support {
    namespace trial_signal_detail {
        /* The one piece of state signal safety requires: a lock-free int the
         * handler can read. Kept in an inline function so the program has a
         * single slot. */
        inline int &fd_slot() noexcept {
            static int fd = -1;
            return fd;
        }
    } // namespace trial_signal_detail

    inline void trial_signal_set_fd(int fd) noexcept {
        trial_signal_detail::fd_slot() = fd;
    }

    [[nodiscard]] inline int trial_signal_fd() noexcept {
        return trial_signal_detail::fd_slot();
    }

    /* Async-safe line core (also callable from tests): "SIGNAL recv sig=..
     * tid=.. addr=0x<16 hex digits> si_code=.. t=..us\n". */
    inline void trial_signal_log_raw(int fd, int sig, long tid, const void *addr,
                                     int si_code, long long us) noexcept {
        if (fd < 0) return;
        char buf[160];
        std::size_t n = 0;
        auto push = [&buf, &n](const char *s) {
            for (; *s != 0 && n + 1 < sizeof(buf); s++) buf[n++] = *s;
        };
        auto push_dec = [&buf, &n](long long v) {
            char tmp[24];
            int i = 0;
            const bool neg = v < 0;
            unsigned long long u =
                    neg ? static_cast<unsigned long long>(-(v + 1)) + 1ULL
                        : static_cast<unsigned long long>(v);
            do {
                tmp[i++] = static_cast<char>('0' + (u % 10ULL));
                u /= 10ULL;
            } while (u != 0 && i < 23);
            if (neg && i < 23) tmp[i++] = '-';
            while (i > 0 && n + 1 < sizeof(buf)) buf[n++] = tmp[--i];
        };
        auto push_hex16 = [&buf, &n](unsigned long long u) {
            static const char digits[] = "0123456789abcdef";
            for (int s = 60; s >= 0; s -= 4) {
                if (n + 1 < sizeof(buf)) {
                    buf[n++] = digits[(u >> s) & 0xfULL];
                }
            }
        };
        push("SIGNAL recv sig=");
        push_dec(sig);
        push(" tid=");
        push_dec(tid);
        push(" addr=0x");
        push_hex16(static_cast<unsigned long long>(
                reinterpret_cast<std::uintptr_t>(addr)));
        push(" si_code=");
        push_dec(si_code);
        push(" t=");
        push_dec(us);
        push("us\n");
        (void) ::write(fd, buf, n);
    }

    inline void trial_signal_handler(int sig, siginfo_t *info, void *) noexcept {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long us =
                static_cast<long long>(ts.tv_sec) * 1000000LL +
                static_cast<long long>(ts.tv_nsec / 1000L);
        trial_signal_log_raw(trial_signal_fd(), sig,
                             static_cast<long>(syscall(SYS_gettid)),
                             info != nullptr ? info->si_addr : nullptr,
                             info != nullptr ? info->si_code : 0, us);
        /* re-raise with the default disposition */
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(sig, &dfl, nullptr);
        raise(sig);
    }

    /* Registers the recorder for the five fatal signals. fd is the trial-log
     * sink descriptor (kept in sync by the sink on open/reopen). */
    inline void trial_signal_install(int fd) noexcept {
        trial_signal_set_fd(fd);
        struct sigaction sa {};
        sa.sa_sigaction = trial_signal_handler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        const int sigs[] = {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGPIPE};
        for (int s : sigs) sigaction(s, &sa, nullptr);
    }

    /* Test hygiene / teardown: back to default dispositions. */
    inline void trial_signal_restore() noexcept {
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        const int sigs[] = {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGPIPE};
        for (int s : sigs) sigaction(s, &dfl, nullptr);
        trial_signal_set_fd(-1);
    }
} // namespace ghostlock::support

#endif // GHOSTLOCK_SUPPORT_TRIAL_SIGNAL_HPP
