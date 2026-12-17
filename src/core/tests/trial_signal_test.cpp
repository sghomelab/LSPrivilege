/* pass6.3 R6 smoke test: the fatal-signal recorder registers for the five
 * fatal signals, its async-safe line core formats the documented line, and
 * teardown restores default dispositions. The handler itself is never
 * invoked here (it re-raises to kill the process by design). */
#include "support/trial_signal.hpp"

#include <cassert>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <vector>
#include <unistd.h>

using namespace ghostlock::support;

namespace {
    std::string make_path() {
        const char *tmp = getenv("TMPDIR");
        std::string path = std::string(tmp != nullptr ? tmp : "/tmp") +
                           "/gl_trial_signal_test.XXXXXX";
        std::vector<char> writable(path.begin(), path.end());
        writable.push_back(0);
        const int fd = mkstemp(writable.data());
        assert(fd >= 0);
        close(fd);
        return std::string(writable.data());
    }

    std::string read_all(const char *path) {
        std::string out;
        FILE *f = fopen(path, "rb");
        assert(f != nullptr);
        char buf[1024];
        std::size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
        fclose(f);
        return out;
    }
} // namespace

int32_t main() {
    const std::string path = make_path();
    const int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    assert(fd >= 0);

    /* registration smoke: all five handlers installed, fd slot set */
    trial_signal_install(fd);
    assert(trial_signal_fd() == fd);
    struct sigaction cur {};
    const int sigs[] = {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGPIPE};
    for (int s : sigs) {
        assert(sigaction(s, nullptr, &cur) == 0);
        assert(cur.sa_sigaction == trial_signal_handler);
        assert((cur.sa_flags & SA_SIGINFO) != 0);
    }

    /* the async-safe line core: documented format, exact bytes */
    trial_signal_log_raw(fd, SIGSEGV, 123, reinterpret_cast<void *>(0x42), 1,
                         999);
    trial_signal_log_raw(fd, SIGABRT, -7, nullptr, 0, 0);
    close(fd);
    const std::string seen = read_all(path.c_str());
    assert(seen.find("SIGNAL recv sig=11 tid=123 "
                     "addr=0x0000000000000042 si_code=1 t=999us\n") == 0);
    assert(seen.find("SIGNAL recv sig=6 tid=-7 "
                     "addr=0x0000000000000000 si_code=0 t=0us\n") !=
           std::string::npos);

    /* teardown restores default dispositions */
    trial_signal_restore();
    for (int s : sigs) {
        assert(sigaction(s, nullptr, &cur) == 0);
        assert(cur.sa_handler == SIG_DFL);
    }
    assert(trial_signal_fd() == -1);
    remove(path.c_str());
    return 0;
}
