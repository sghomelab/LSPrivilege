/* pass6.2 host test for the crash-surviving trial log contract:
 *
 *  1. line format: monotonic-ms + tid prefix, newline normalization, cap;
 *  2. the sink persists every line COMPLETELY and IN ORDER at write_line()
 *     return (no buffering window wider than one line - read back after every
 *     write with the sink still open);
 *  3. size guard: 8 MB stop + final LOG_TRUNCATED marker, further writes
 *     suppressed;
 *  4. STAGE ordering contract for a simulated run driven by a fake clock
 *     (the banner placement lives at the call sites and is device-gated; this
 *     asserts the persist-order contract those banners rely on). */
#include "support/trial_log.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace ghostlock::support;

namespace {
    std::string read_all(const char *path) {
        std::string out;
        FILE *f = fopen(path, "rb");
        assert(f != nullptr);
        char buf[4096];
        std::size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
        fclose(f);
        return out;
    }

    std::string make_path() {
        const char *tmp = getenv("TMPDIR");
        std::string path = std::string(tmp != nullptr ? tmp : "/tmp") +
                           "/gl_trial_log_test.XXXXXX";
        std::vector<char> writable(path.begin(), path.end());
        writable.push_back(0);
        const int fd = mkstemp(writable.data());
        assert(fd >= 0);
        close(fd);
        return std::string(writable.data());
    }
} // namespace

static void test_format() {
    char line[kTrialLogLineMax];
    std::size_t n = trial_log_format(line, sizeof(line), 42, 1234, "hello\n", 6);
    assert(n == std::strlen(line));
    assert(std::strcmp(line, "[+00000042ms] [tid  1234] hello\n") == 0);

    /* newline normalization: exactly one trailing newline */
    n = trial_log_format(line, sizeof(line), 0, 7, "x\r\n\n", 4);
    assert(std::strcmp(line, "[+00000000ms] [tid     7] x\n") == 0);

    /* missing newline is added */
    n = trial_log_format(line, sizeof(line), 1, 2, "y", 1);
    assert(line[n - 1] == '\n');

    /* cap: oversized message truncates inside the cap, still valid line */
    const char *big = "0123456789012345678901234567890123456789";
    char small[48];
    n = trial_log_format(small, sizeof(small), 1, 2, big, std::strlen(big));
    assert(n < sizeof(small));
    assert(small[n - 1] == '\n');
    assert(small[n] == 0);
}

static void test_sink_order_and_visibility() {
    const std::string path = make_path();
    TrialLogSink sink;
    assert(sink.open(path.c_str()));
    assert(sink.open(path.c_str())); /* idempotent */

    char line[kTrialLogLineMax];
    for (int i = 0; i < 50; i++) {
        char msg[64];
        const int m = snprintf(msg, sizeof(msg), "line %d\n", i);
        const std::size_t len = trial_log_format(line, sizeof(line), i, 100 + i,
                                                 msg, static_cast<std::size_t>(m));
        sink.write_line(line, len);
        /* Contract: after write_line returns, the line is on disk - the read
         * back sees every line so far, in order (one durable write each). */
        const std::string seen = read_all(path.c_str());
        std::string expect;
        for (int j = 0; j <= i; j++) {
            char m2[64];
            const int mlen = snprintf(m2, sizeof(m2), "line %d\n", j);
            char l2[kTrialLogLineMax];
            const std::size_t l2n =
                    trial_log_format(l2, sizeof(l2), j, 100 + j, m2,
                                     static_cast<std::size_t>(mlen));
            expect.append(l2, l2n);
        }
        assert(seen == expect);
    }
    remove(path.c_str());
}

static void test_size_guard() {
    const std::string path = make_path();
    TrialLogSink sink;
    assert(sink.open(path.c_str()));

    char payload[kTrialLogLineMax];
    std::memset(payload, 'A', sizeof(payload));
    const std::size_t chunk = 2048;
    int written = 0;
    for (int i = 0; i < 5000 && !sink.truncated(); i++) {
        char line[kTrialLogLineMax];
        std::memcpy(line, payload, chunk);
        sink.write_line(line, chunk);
        written++;
    }
    assert(sink.truncated());
    const std::string seen = read_all(path.c_str());
    assert(seen.size() <= kTrialLogMaxBytes);
    /* final marker, then silence */
    assert(seen.size() >= sizeof(kTrialLogTruncated) - 1);
    assert(seen.compare(seen.size() - (sizeof(kTrialLogTruncated) - 1),
                        sizeof(kTrialLogTruncated) - 1, kTrialLogTruncated) == 0);
    /* writes after truncation are suppressed */
    sink.write_line(payload, chunk);
    assert(read_all(path.c_str()) == seen);
    (void) written;
    remove(path.c_str());
}

/* STAGE ordering contract (fake clock): a simulated run's banners reach the
 * file in emit order with the expected prefixes. */
static void test_stage_ordering_contract() {
    const std::string path = make_path();
    TrialLogSink sink;
    assert(sink.open(path.c_str()));

    const char *const sequence[] = {
        "STAGE:exploit_start t=1000000",
        "STAGE:spray_begin t=1100000",
        "STAGE:spray_ready t=1200000",
        "STAGE:prepare_page_ok t=1300000",
        "STAGE:route_threads_created t=1400000",
        "STAGE:deposit_begin t=1500000",
        "STAGE:preselect_enter#1 t=1600000",
        "STAGE:preselect_return#1 t=1700000",
        "STAGE:route_done t=1800000",
        "STAGE:exit t=1900000",
    };
    long long fake_ms = 0;
    for (const char *s : sequence) {
        char line[kTrialLogLineMax];
        const std::size_t len = trial_log_format(line, sizeof(line), fake_ms,
                                                 77, s, std::strlen(s));
        sink.write_line(line, len);
        fake_ms += 10;
    }

    /* Parse back: every line carries the ms+tid prefix and the STAGE names
     * appear in emit order - the invariant the crash-triage protocol
     * ("last STAGE line = death point") depends on. */
    const std::string seen = read_all(path.c_str());
    std::size_t pos = 0;
    for (std::size_t i = 0; i < sizeof(sequence) / sizeof(sequence[0]); i++) {
        const std::string expect_head =
                "[+" + std::string(8 - std::to_string(i * 10).size(), '0') +
                std::to_string(i * 10) + "ms] [tid    77] ";
        assert(seen.compare(pos, expect_head.size(), expect_head) == 0);
        pos += expect_head.size();
        const std::size_t line_end = seen.find('\n', pos);
        assert(line_end != std::string::npos);
        assert(seen.compare(pos, line_end - pos, sequence[i]) == 0);
        pos = line_end + 1;
    }
    assert(pos == seen.size());
    remove(path.c_str());
}

/* pass6.3 R1: the sink fd must survive the route's dup2 sweep (fds < 320), and
 * a swept/closed fd must recover instead of silently dropping lines. */
static void test_sink_shield_and_recovery() {
    const std::string path = make_path();
    TrialLogSink sink;
    assert(sink.open(path.c_str()));
    /* shield: re-dup'd above the sweep threshold (same trick as trace_fd). */
    assert(sink.fd() >= TrialLogSink::kTrialLogHighFd);
    assert(sink.fd() >= 320);

    /* simulate the sweep killing the descriptor anyway */
    close(sink.fd());
    char line[kTrialLogLineMax];
    std::size_t len =
            trial_log_format(line, sizeof(line), 1, 1, "after sweep\n", 12);
    sink.write_line(line, len); /* recovery: reopen+append+rewrite */
    assert(sink.fd() >= TrialLogSink::kTrialLogHighFd);
    len = trial_log_format(line, sizeof(line), 2, 1, "next line\n", 10);
    sink.write_line(line, len);

    const std::string seen = read_all(path.c_str());
    const std::size_t recovered = seen.find("after sweep\n");
    const std::size_t marker =
            seen.find("TRIALLOG_SINK_ERRORRecovered=1 off=0\n");
    const std::size_t next = seen.find("next line\n");
    assert(recovered != std::string::npos);
    assert(marker != std::string::npos);
    assert(next != std::string::npos);
    /* the recovered line survives, the marker surfaces next to it */
    assert(recovered < marker);
    assert(marker < next);
    remove(path.c_str());
}

int32_t main() {
    test_format();
    test_sink_order_and_visibility();
    test_size_guard();
    test_stage_ordering_contract();
    test_sink_shield_and_recovery();
    return 0;
}
