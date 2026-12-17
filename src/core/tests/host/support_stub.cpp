#include "host_attack_script.hpp"
#include "support/decls.hpp"

#include <linux/futex.h> /* host shim: FUTEX_UNLOCK_PI for the pass5 unwind stub */

/* Host stubs for the side-effecting support primitives the attack data flow
 * calls. No allocation, no socket, no kernel page: a fake base is handed back
 * and the route stub ignores it. */
namespace ghostlock::support {
    void log_sync(void) {}

    void log_startup_context(void) {}

    void init_p0_profile(void) {}

    void disable_rseq_for_thread(void) {}

    uintptr_t prepare_good_kernel_page(const ghostlock::memory::WriteRequest &request) {
        (void) request;
        return host::script().page_base;
    }

    void discard_prebuilt_page(void) {}

    int32_t quarantine_reclaim_sockets(void) { return 1; }

    void release_quarantined_reclaim_sockets(void) {}

    /* pass5 unwind dependency: the harness never races, so the words are
     * always 0 and this is not called at runtime; it exists only so
     * backend.cpp's FUTEX_UNLOCK_PI unwind resolves. The dead-owner fixup
     * the kernel performs is emulated (clear the word, return 0) so the
     * unwind contract still holds if a future script sets a word. */
    long futex_op(uint32_t *uaddr, int32_t op, uint32_t val,
                  const void *timeout_or_value, uint32_t *uaddr2,
                  uint32_t val3) {
        (void) val;
        (void) timeout_or_value;
        (void) uaddr2;
        (void) val3;
        if (op == FUTEX_UNLOCK_PI && uaddr) *uaddr = 0;
        return 0;
    }

    /* pass6.2 trial-log emitters: no-op in the harness (the real ones ride
     * gl_log; the harness's script stubs do not persist a trial file). */
    void trial_stage(const char *name) { (void) name; }
    void trial_thread_event(const char *name, const char *event) {
        (void) name;
        (void) event;
    }
    void trial_futex_snap(const char *tag, const void *wait_word,
                          const void *target_word, const void *chain_word) {
        (void) tag;
        (void) wait_word;
        (void) target_word;
        (void) chain_word;
    }
    void trial_hexmap(const char *tag, std::size_t base_off, const void *buf,
                      std::size_t len) {
        (void) tag;
        (void) base_off;
        (void) buf;
        (void) len;
    }
} // namespace ghostlock::support
