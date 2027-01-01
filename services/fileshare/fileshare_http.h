#pragma once
/* esp_http_server front end for the file manager. Lifecycle only; the shell
 * talks to mos_fileshare_start()/stop() in os/interfaces/mos_fileshare.h. */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the server on MOS_FILESHARE_PORT serving `root` and accepting `code`.
 * Returns 0 on success. */
int fileshare_http_start(const char* root, const char* code);

/* Stops the server (waits for the httpd task). Safe when not running. */
int fileshare_http_stop(void);

/* Requests served since the last start. */
uint32_t fileshare_http_requests(void);

#ifdef __cplusplus
}
#endif
