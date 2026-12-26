// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * http.c: the Screen Cast bridge's read-only HTTP listener on the network link's address
 * (HANDOFF-20261209.md, "Screen Cast for many viewers", section 2). It answers the viewer page, the
 * two status endpoints and the stream itself (wire records, or raw Annex B), and it registers the
 * listener in run/screencast/portal while it is bound.
 *
 * One request writes: POST /cast/audience/pick (bridge/audience.c).
 *
 * Every answer is fixed text, a number or the viewer asset: the only client string that is ever
 * echoed is a CORS Origin that matched the rule.
 */
#ifndef TG_SCREENCAST_HTTP_H
#define TG_SCREENCAST_HTTP_H

/* the bridge config key of the port (mod.json `config.http_port`) */
#define TG_HTTP_CONF_KEY "http_port"
/* mod.json `version`: the contract has no key for it */
#define TG_HTTP_APP_VERSION "0.9.1"

/* Register the listener with the bridge (bridge_listen) and follow where it is bound
 * (bridge_listen_watch): run/screencast/portal names the bound port while there is one. Call it
 * once, before the bridge serves. */
void http_listen(void);

#endif
