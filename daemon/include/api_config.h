#ifndef API_CONFIG_H
#define API_CONFIG_H

#include <stddef.h>

/*
 * Writing the running configuration back (ADR-0292).
 *
 * Both take the document itself as the request body -- the same shape
 * `GET /v1/config` returns, so fetch, edit, send back is the whole
 * workflow and nothing has to be unwrapped or re-nested on the way.
 * A partial document is normal and expected: only the sections present
 * in the body are considered at all.
 *
 * handle_config_diff() computes the plan and touches nothing.
 * handle_config_apply() computes the same plan and runs it, refusing
 * the whole request if any part of it cannot be applied.
 */
void handle_config_diff(int fd, const char *containers_dir, const char *body, size_t body_len);
/* force: the apply's ?force=true, passed to a route removal that would
 * cut off the caller (ADR-0419, the owner's choice of 2026-12-21). */
void handle_config_apply(int fd, const char *containers_dir, const char *body, size_t body_len,
                         int force);

/*
 * #783, ADR-0419: one change of an apply, run as the caller's own
 * request to the operation that owns it -- its permission asked of the
 * caller's credential, then the same guards, handler and announcement
 * an MCP tool call gets (api_run()). Defined in main.c, valid only
 * while handle_config_apply() runs. Returns 0 on a 2xx, or -1 with the
 * operation's own refusal in err.
 */
int config_apply_run_op(const char *method, const char *path, const char *body, char *err,
                        size_t errsz);

#endif /* API_CONFIG_H */
