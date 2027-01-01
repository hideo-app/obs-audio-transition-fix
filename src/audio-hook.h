// SPDX-License-Identifier: GPL-2.0-or-later
// Audio Transition Fix - OBS Studio plugin
// Copyright (C) 2026 Gabriele C.

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* false (and a line in the log) if this OBS is not one of the verified
 * versions or does not look as expected: nothing is touched then */
bool atf_hook_init(void);
/* restores OBS and returns when no call can be in progress any more */
void atf_hook_free(void);

/* any thread but the audio one */
void atf_hook_enable(bool enable);

/* actions held back since the start */
void atf_hook_counters(long *hidden, long *shown);

#ifdef __cplusplus
}
#endif
