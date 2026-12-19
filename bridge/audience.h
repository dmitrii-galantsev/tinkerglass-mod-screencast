// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * audience.c: the Analog mod's Audience view (contract "audience_api") for the HTTP listener: the
 * tile list from run/analog/audience.status as JSON, and a browser's pick forwarded to
 * run/analog/audience.sock. No thread, no state: every call reads the files again.
 */
#ifndef TG_SCREENCAST_AUDIENCE_H
#define TG_SCREENCAST_AUDIENCE_H

#include <stddef.h>

/* the JSON answer of GET /cast/audience in out (NUL ended): its length. -1: no audience (the status file is absent,
 * older than stale_ms, or not what the contract describes). *tiles is set to the tile count when not NULL. */
int audience_json(char *out, size_t cap, int *tiles);

enum { AUDIENCE_PICKED = 0, AUDIENCE_NONE = 1, AUDIENCE_BAD_SLOT = 2, AUDIENCE_FAILED = 3 };
/* Sends `pick <slot>` to the audience child. NONE: no audience; BAD_SLOT: not one of the tiles now shown;
 * FAILED: the child did not take it. */
int audience_pick(unsigned slot);

#endif
