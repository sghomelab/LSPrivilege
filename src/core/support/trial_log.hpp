#ifndef GHOSTLOCK_SUPPORT_TRIAL_LOG_HPP
#define GHOSTLOCK_SUPPORT_TRIAL_LOG_HPP

/* pass6.2: crash-surviving persistent trial log. Device trials die inside the
 * route (kernel panic, unannounced reboot) and every host-side capture has
 * been lost; the exploit therefore persists its own trace so one `adb pull`
 * reconstructs the run. Design rules:
 *
 *  - ONE durable write per line: the sink opens O_SYNC and issues a single
 *    write() per line, so at write() return the line is on stable storage.
 *    There is never a buffering window wider than one line - the last
 *    persisted line always localizes the death point.
 *  - Pure formatting + cap accounting here so the contract is host-testable
 *    (fake clock injects ms/tid; no hidden time reads).
 *  - Everything rides the existing gl_log funnel (util.cpp): stdout, logcat
 *    and the legacy trace file are unchanged, the trial file is additive. */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

#include "support/trial_signal.hpp"

namespace ghostlock::support {
    /* Cap the file so a runaway loop cannot fill /data. 8 MB (owner addendum
     * allows 4 -> 8 for the diagnostic density). On overflow the sink writes a
     * final LOG_TRUNCATED line and stops. */
    inline constexpr unsigned long long kTrialLogMaxBytes = 8ull << 20;
    inline constexpr std::size_t kTrialLogLineMax = 2048;
    inline constexpr char kTrialLogTruncated[] = "LOG_TRUNCATED\n";

    /* Build one trial line: "[+%08lldms] [tid %5ld] " + message + '\n'. The
     * message is newline-normalized (exactly one trailing '\n') and the line
     * is hard-capped at cap (a truncated line stays newline-terminated).
     * Returns the bytes to write (0 on failure). The single snprintf keeps
     * the bound analyzer-visible (clang-tidy clean). */
    [[nodiscard]] inline std::size_t trial_log_format(
            char *out, std::size_t cap, long long ms, long tid,
            const char *msg, std::size_t msg_len) noexcept {
        if (out == nullptr || cap < 4 || msg == nullptr) return 0;
        std::size_t n = msg_len;
        while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) n--;
        if (n > 4096) n = 4096;
        const int total = snprintf(out, cap, "[+%08lldms] [tid %5ld] %.*s\n",
                                   static_cast<long long>(ms),
                                   static_cast<long>(tid),
                                   static_cast<int>(n), msg);
        if (total < 0) return 0;
        if (static_cast<std::size_t>(total) >= cap) {
            out[cap - 2] = '\n';
            out[cap - 1] = 0;
            return cap - 1;
        }
        return static_cast<std::size_t>(total);
    }

    /* Persistent line sink: O_SYNC handle, one write per line, 8 MB stop
     * guard. Owns its fd; moveless. */
    class TrialLogSink final {
    public:
        /* pass6.3 R1: the fd is re-dup'd to at least kTrialLogHighFd
         * (F_DUPFD_CLOEXEC) at open. The route's open_selected_fds() dup2
         * sweep covers fds < PSELECT_ROUTE_NFDS (320); 700 is the same shield
         * trace_fd already uses and is outside the sweep range. Without this
         * the sweep replaced the sink fd right after STAGE:route_setup_done
         * and every later write silently failed (pass6.2 bug, device-proven). */
        static constexpr int kTrialLogHighFd = 700;

        TrialLogSink() noexcept = default;
        TrialLogSink(const TrialLogSink &) = delete;
        TrialLogSink &operator=(const TrialLogSink &) = delete;

        /* Truncate/create fresh (O_TRUNC) so each exploit start yields one
         * clean file; O_APPEND keeps concurrent forked helpers from clobbering
         * each other's offsets. Fails permanently closed (no retry storms). */
        bool open(const char *path) noexcept {
            if (fd_ >= 0) return true;
            if (disabled_) return false;
            const int raw = ::open(path,
                                   O_WRONLY | O_CREAT | O_TRUNC | O_APPEND |
                                           O_CLOEXEC | O_SYNC,
                                   0666);
            if (raw < 0) {
                disabled_ = true;
                return false;
            }
            fd_ = ::fcntl(raw, F_DUPFD_CLOEXEC, kTrialLogHighFd);
            ::close(raw);
            if (fd_ < 0) {
                disabled_ = true;
                return false;
            }
            remember_path_(path);
            /* pass6.3 R6: keep the fatal-signal recorder on the live fd. */
            trial_signal_set_fd(fd_);
            return true;
        }

        /* One durable write per line (the O_SYNC handle makes write()
         * synchronous); partial writes are retried within the same call.
         * pass6.3 R1: a failing write is never silently dropped - ONE
         * best-effort reopen+append and rewrite, plus a sticky error that
         * surfaces as `TRIALLOG_SINK_ERRORRecovered=<0|1> off=<n>` on the next
         * successful write (off = bytes already durable when the error hit). */
        void write_line(const char *line, std::size_t len) noexcept {
            if (fd_ < 0 || line == nullptr || len == 0 || truncated_) return;
            const std::size_t marker = sizeof(kTrialLogTruncated) - 1;
            const unsigned long long usable = kTrialLogMaxBytes - marker;
            if (written_ + len > usable) {
                (void) ::write(fd_, kTrialLogTruncated, marker);
                truncated_ = true;
                return;
            }
            bool ok = write_all_(line, len);
            if (!ok) {
                error_off_ = written_;
                recovered_ = false;
                reopen_append_();
                ok = fd_ >= 0 && write_all_(line, len);
                recovered_ = ok;
                sink_error_ = true;
            }
            if (!ok) return;
            written_ += len;
            if (sink_error_) {
                sink_error_ = false;
                char note[128];
                const int n = snprintf(note, sizeof(note),
                                       "TRIALLOG_SINK_ERRORRecovered=%d "
                                       "off=%llu\n",
                                       recovered_ ? 1 : 0, error_off_);
                if (n > 0 && static_cast<std::size_t>(n) < sizeof(note)) {
                    (void) write_all_(note, static_cast<std::size_t>(n));
                }
            }
        }

        [[nodiscard]] bool truncated() const noexcept { return truncated_; }
        [[nodiscard]] unsigned long long written() const noexcept {
            return written_;
        }
        /* Test hook: lets a test simulate a swept/closed fd. */
        [[nodiscard]] int fd() const noexcept { return fd_; }

    private:
        void remember_path_(const char *path) noexcept {
            if (path == nullptr) return;
            std::size_t i = 0;
            for (; i + 1 < sizeof(path_) && path[i] != 0; i++) path_[i] = path[i];
            path_[i] = 0;
        }

        /* Best-effort reopen for the recovery path (append, never truncate). */
        void reopen_append_() noexcept {
            if (path_[0] == 0) return;
            const int raw = ::open(path_,
                                   O_WRONLY | O_APPEND | O_CLOEXEC | O_SYNC);
            if (raw < 0) return;
            const int dup = ::fcntl(raw, F_DUPFD_CLOEXEC, kTrialLogHighFd);
            ::close(raw);
            if (dup >= 0) {
                fd_ = dup;
                trial_signal_set_fd(fd_);
            }
        }

        bool write_all_(const char *line, std::size_t len) noexcept {
            std::size_t off = 0;
            while (off < len) {
                const ssize_t n = ::write(fd_, line + off, len - off);
                if (n <= 0) return false;
                off += static_cast<std::size_t>(n);
            }
            return true;
        }

        int fd_ = -1;
        unsigned long long written_ = 0;
        bool truncated_ = false;
        bool disabled_ = false;
        bool sink_error_ = false;
        bool recovered_ = false;
        unsigned long long error_off_ = 0;
        char path_[128] = {};
    };

    /* Structured emitters (defined in util.cpp; all ride gl_log, so every
     * sink sees them). */
    /* Absolute CLOCK_MONOTONIC microseconds - the reconstruction clock. */    [[nodiscard]] inline long long trial_now_us() noexcept {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<long long>(ts.tv_sec) * 1000000LL +
               static_cast<long long>(ts.tv_nsec / 1000L);
    }

    /* STAGE:<name> t=<absolute monotonic us> - phase-boundary banner. */
    void trial_stage(const char *name);
    /* THREAD name=<worker> event=<start|park|wake|exit> tid=.. cpu=.. */
    void trial_thread_event(const char *name, const char *event);
    /* FUTEXSNAP tag=<where> wait=.. target=.. chain=.. (NULL words print -) */
    void trial_futex_snap(const char *tag, const void *wait_word,
                          const void *target_word, const void *chain_word);
    /* HEXMAP tag=.. off=.. <32 bytes hex> per line - payload source windows. */
    void trial_hexmap(const char *tag, std::size_t base_off, const void *buf,
                      std::size_t len);
    /* The live trial-log sink fd (-1 before the first line): what the
     * fatal-signal recorder installs on (pass6.3 R6). */
    [[nodiscard]] int trial_log_fd() noexcept;
} // namespace ghostlock::support

#endif // GHOSTLOCK_SUPPORT_TRIAL_LOG_HPP
