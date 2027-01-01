#pragma once
/* Log redaction for app-initiated network activity (SECURITY.md). */
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Copies a URL with credential-bearing query values replaced by REDACTED.
 * Userinfo is dropped. Result is always a valid, truncated C string. */
void mos_redact_url(const char* url, char* out, size_t cap);

/* Copies a CRLF header blob with sensitive header values replaced. */
void mos_redact_headers(const char* headers, char* out, size_t cap);

#ifdef __cplusplus
}
#endif
