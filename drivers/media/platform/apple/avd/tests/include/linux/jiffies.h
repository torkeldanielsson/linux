/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef AVD_HOST_JIFFIES_H_
#define AVD_HOST_JIFFIES_H_
#include <limits.h>
#define time_after_eq(a, b) ((long)((a) - (b)) >= 0)
#ifndef time_before
#define time_before(a, b) ((long)((a) - (b)) < 0)
#endif
#ifndef time_after
#define time_after(a, b) time_before(b, a)
#endif
#endif
