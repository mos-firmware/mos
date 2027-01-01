#pragma once
/* Runtime HTTP adapter: delegates transport to services/net and maps
 * mos_net_err_t to the MOS_ERR_* codes the app ABI uses.
 */
#include <stdint.h>

#include "mos_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 0 when the exchange completed (inspect *status_out), negative on a
 * policy/transport error. status_out may be NULL. */
int32_t mos_http_execute(const char* method, const char* url, const char* headers,
                         const uint8_t* body, uint32_t body_len, uint32_t timeout_ms,
                         int32_t* status_out,
                         void (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                         void* ctx);

/* Browser fetch adapter over mos_net_fetch_get() (services/net). Pure code
 * mapping: no permission checks here (mos_abi.c owns those). cancel_flag is
 * polled by the net layer through its cancel token. */
int32_t mos_http_web_fetch(const char* url, uint32_t timeout_ms,
                              bool (*on_chunk)(void* ctx, const uint8_t* data, uint32_t len),
                              void* ctx, mos_web_fetch_result_t* out);
void mos_http_web_cancel(void);
int32_t mos_http_web_resolve_link(const char* base_url, const char* link, char* out, uint32_t cap);
void mos_http_web_clear_session(void);

#ifdef __cplusplus
}
#endif
