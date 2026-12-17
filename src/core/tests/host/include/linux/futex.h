#ifndef GHOSTLOCK_HOST_LINUX_FUTEX_H
#define GHOSTLOCK_HOST_LINUX_FUTEX_H

/*
 * Host shim: macOS has no <linux/futex.h>. The host attack data-flow test
 * never issues a futex syscall (the race/route unit is stubbed), so only
 * the constant named directly by backend.cpp's pass5 unwind is defined;
 * this otherwise just satisfies common.h's include.
 */

#ifndef FUTEX_UNLOCK_PI
#define FUTEX_UNLOCK_PI 12
#endif

#endif
