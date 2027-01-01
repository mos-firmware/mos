/* HTTPS transport on top of esp_http_client.
 *
 * - certificates: the ESP-IDF CA bundle, host name checked, no opt-out;
 * - plain HTTP only to private hosts (SECURITY.md rule 2);
 * - redirects are not followed, so a Cloudflare Access login redirect is
 *   visible to the caller instead of silently losing the service token;
 * - bodies stream through the callback: the request body is written from the
 *   caller's buffer, the response is never accumulated here;
 * - nothing sensitive is logged: only method, redacted URL, status, elapsed
 *   time, byte count and a classified error. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>

#ifndef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#error "mos net: CONFIG_MBEDTLS_CERTIFICATE_BUNDLE is required for TLS validation"
#endif

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "mos_net.h"
#include "mos_net_internal.h"

static const char* TAG = "mos.net";

#define HTTP_RX_BUFFER 1024
#define HTTP_TX_BUFFER 1280 /* one request header value must fit (CF tokens) */
#define HTTP_READ_CHUNK 512
#define HTTP_WRITE_CHUNK 2048
#define HTTP_TOKEN_MAX (MOS_NET_HEADER_VALUE_MAX + 1)

typedef struct {
    mos_net_http_cb_t cb;
    void* ctx;
    bool aborted;
    bool cloudflare_login;
} request_t;

static bool status_is_success(int status) { return status >= 200 && status <= 299; }

static bool header_is(const char* name, const char* want) {
    if (name == NULL) {
        return false;
    }
    for (size_t i = 0;; ++i) {
        char a = name[i];
        char b = want[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
        if (b == '\0') {
            return true;
        }
    }
}

static esp_err_t on_event(esp_http_client_event_t* event) {
    request_t* request = (request_t*)event->user_data;
    if (request == NULL) {
        return ESP_OK;
    }
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key != NULL &&
        event->header_value != NULL) {
        /* A service token that Cloudflare did not accept gets a redirect to the
         * Access login page; that is an authentication failure, not a network
         * error. The header value is inspected, never logged. */
        if (header_is(event->header_key, "location") &&
            strstr(event->header_value, "cloudflareaccess") != NULL) {
            request->cloudflare_login = true;
        }
        if (request->cb != NULL) {
            mos_net_http_chunk_t chunk;
            memset(&chunk, 0, sizeof(chunk));
            chunk.event = MOS_NET_HTTP_HEADER;
            chunk.header_name = event->header_key;
            chunk.header_value = event->header_value;
            if (!request->cb(&chunk, request->ctx)) {
                request->aborted = true;
            }
        }
    }
    return ESP_OK;
}

static bool method_from_text(const char* method, esp_http_client_method_t* out) {
    static const struct {
        const char* name;
        esp_http_client_method_t method;
    } methods[] = {
        {"GET", HTTP_METHOD_GET},       {"POST", HTTP_METHOD_POST},
        {"PUT", HTTP_METHOD_PUT},       {"PATCH", HTTP_METHOD_PATCH},
        {"DELETE", HTTP_METHOD_DELETE}, {"HEAD", HTTP_METHOD_HEAD},
        {"OPTIONS", HTTP_METHOD_OPTIONS},
    };
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); ++i) {
        if (strcasecmp(method, methods[i].name) == 0) {
            *out = methods[i].method;
            return true;
        }
    }
    return false;
}

/* Non-blocking TCP connect used only to tell "port refused / no route" from
 * "TLS failed" after esp_http_client already failed. */
static int tcp_probe(const struct addrinfo* address, uint32_t timeout_ms) {
    int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd < 0) {
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, address->ai_addr, address->ai_addrlen);
    if (rc != 0) {
        fd_set write_set;
        FD_ZERO(&write_set);
        FD_SET(fd, &write_set);
        struct timeval tv;
        uint32_t wait_ms = timeout_ms > 3000 ? 3000 : timeout_ms;
        tv.tv_sec = (long)(wait_ms / 1000);
        tv.tv_usec = (long)((wait_ms % 1000) * 1000);
        rc = select(fd + 1, NULL, &write_set, NULL, &tv);
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        if (rc <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) != 0 ||
            so_error != 0) {
            close(fd);
            return -1;
        }
    }
    close(fd);
    return 0;
}

/* Splits a failed connect into dns / unreachable / tls. Costs one lookup and at
 * most one short TCP connect, and only on the failure path. */
static mos_net_err_t diagnose_connect(const mos_net_url_t* url, uint32_t timeout_ms,
                                      bool reached_transport) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char service[8];
    snprintf(service, sizeof(service), "%u", (unsigned)url->port);
    struct addrinfo* results = NULL;
    if (getaddrinfo(url->host, service, &hints, &results) != 0 || results == NULL) {
        return MOS_NET_ERR_DNS;
    }
    mos_net_err_t result = MOS_NET_ERR_CONNECT;
    for (const struct addrinfo* it = results; it != NULL; it = it->ai_next) {
        if (tcp_probe(it, timeout_ms) == 0) {
            /* The host and port answer, so the failure was the TLS handshake
             * (a rejected certificate is the common case). */
            result = url->https ? MOS_NET_ERR_TLS : MOS_NET_ERR_IO;
            break;
        }
    }
    freeaddrinfo(results);
    if (result == MOS_NET_ERR_CONNECT && reached_transport) {
        return MOS_NET_ERR_IO;
    }
    return result;
}

static bool wifi_is_up(void) {
    mos_net_wifi_status_t wifi;
    if (mos_net_wifi_status(&wifi) != MOS_NET_OK) {
        return false;
    }
    return wifi.state == MOS_NET_WIFI_CONNECTED;
}

/* esp_http_client reports failures as -ESP_FAIL or -ESP_ERR_*, while esp_err_t
 * is positive (ESP_FAIL excepted). */
static esp_err_t esp_error_from(int64_t negative) {
    if (negative == -1) {
        return ESP_FAIL;
    }
    return (esp_err_t)(-negative);
}

static mos_net_err_t classify_esp_error(esp_err_t err, const mos_net_url_t* url,
                                        uint32_t timeout_ms, bool reached_transport) {
    if (!wifi_is_up()) {
        return MOS_NET_ERR_NO_WIFI;
    }
    switch (err) {
        case ESP_OK:
            return MOS_NET_OK;
        case ESP_ERR_HTTP_CONNECT:
            return diagnose_connect(url, timeout_ms, reached_transport);
        case ESP_ERR_HTTP_READ_TIMEOUT:
        case ESP_ERR_HTTP_EAGAIN:
        case ESP_ERR_TIMEOUT:
            return MOS_NET_ERR_TIMEOUT;
        case ESP_ERR_HTTP_HEADER_TOO_LONG:
        case ESP_ERR_HTTP_INVALID_TRANSPORT:
        case ESP_ERR_INVALID_ARG:
            return MOS_NET_ERR_ARG;
        case ESP_ERR_NO_MEM:
            return MOS_NET_ERR_NO_MEM;
        default:
            return MOS_NET_ERR_IO;
    }
}

static mos_net_err_t status_error(int status, bool cloudflare_login) {
    if (status_is_success(status)) {
        return MOS_NET_OK;
    }
    if (status == 401 || status == 403) {
        return MOS_NET_ERR_AUTH;
    }
    if ((status == 302 || status == 303 || status == 307) && cloudflare_login) {
        return MOS_NET_ERR_AUTH;
    }
    return MOS_NET_ERR_HTTP;
}

/* Copies a header value out of the blob into a NUL terminated buffer. */
static bool header_value_copy(const mos_net_hdr_t* header, char* out, size_t cap) {
    if (header->value_len >= cap) {
        return false;
    }
    memcpy(out, header->value, header->value_len);
    out[header->value_len] = '\0';
    return true;
}

mos_net_err_t mos_net_http_request_ex(const char* method, const char* url,
                                      const char* headers_blob,
                                      const void* body, size_t body_len,
                                      uint32_t timeout_ms,
                                      mos_net_http_cb_t cb, void* ctx,
                                      mos_net_http_result_t* out) {
    mos_net_http_result_t result;
    memset(&result, 0, sizeof(result));
    int64_t start_us = esp_timer_get_time();
    mos_net_err_t err = MOS_NET_OK;

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (method == NULL || url == NULL) {
        err = MOS_NET_ERR_ARG;
        goto finish;
    }
    esp_http_client_method_t http_method;
    if (!method_from_text(method, &http_method)) {
        err = MOS_NET_ERR_ARG;
        goto finish;
    }
    if (body_len > MOS_NET_HTTP_MAX_BODY) {
        err = MOS_NET_ERR_TOO_LARGE;
        goto finish;
    }
    if (body_len > 0 && body == NULL) {
        err = MOS_NET_ERR_ARG;
        goto finish;
    }
    mos_net_url_t parsed;
    if (!mos_net_url_parse(url, &parsed)) {
        err = MOS_NET_ERR_ARG;
        goto finish;
    }
    if (!mos_net_url_allowed(url)) {
        char safe[192];
        mos_net_redact_url(url, safe, sizeof(safe));
        ESP_LOGW(TAG, "http: refused plain HTTP to a public host: %s", safe);
        err = MOS_NET_ERR_DENIED;
        goto finish;
    }
    if (!mos_net_ready()) {
        err = MOS_NET_ERR_STATE;
        goto finish;
    }
    if (!wifi_is_up()) {
        err = MOS_NET_ERR_NO_WIFI;
        goto finish;
    }
    if (timeout_ms == 0) {
        timeout_ms = 30000;
    }
    if (timeout_ms < 1000) {
        timeout_ms = 1000;
    }
    if (timeout_ms > 120000) {
        timeout_ms = 120000;
    }

    request_t request;
    memset(&request, 0, sizeof(request));
    request.cb = cb;
    request.ctx = ctx;

    esp_http_client_config_t config;
    memset(&config, 0, sizeof(config));
    config.url = url;
    config.method = http_method;
    config.timeout_ms = (int)timeout_ms;
    config.buffer_size = HTTP_RX_BUFFER;
    config.buffer_size_tx = HTTP_TX_BUFFER;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.disable_auto_redirect = true; /* never follow a redirect with a token */
    config.max_authorization_retries = -1;
    config.keep_alive_enable = false;
    config.user_agent = "Mos/0.1";
    config.event_handler = on_event;
    config.user_data = &request;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        err = MOS_NET_ERR_NO_MEM;
        goto finish;
    }

    err = MOS_NET_OK;
    int header_count = 0;
    mos_net_hdr_t headers[MOS_NET_HTTP_MAX_HEADERS];
    if (headers_blob != NULL && headers_blob[0] != '\0') {
        header_count = mos_net_headers_parse(headers_blob, headers, MOS_NET_HTTP_MAX_HEADERS);
        if (header_count < 0) {
            err = MOS_NET_ERR_ARG;
            goto cleanup;
        }
        for (int i = 0; i < header_count; ++i) {
            char name[96];
            char value[HTTP_TOKEN_MAX];
            const mos_net_hdr_t* header = &headers[i];
            if (header->name_len >= sizeof(name)) {
                err = MOS_NET_ERR_ARG;
                goto cleanup;
            }
            memcpy(name, header->name, header->name_len);
            name[header->name_len] = '\0';
            /* These are set by the client; overriding them breaks framing. */
            if (header_is(name, "host") || header_is(name, "content-length") ||
                header_is(name, "connection") || header_is(name, "transfer-encoding")) {
                err = MOS_NET_ERR_ARG;
                goto cleanup;
            }
            if (!header_value_copy(header, value, sizeof(value))) {
                err = MOS_NET_ERR_TOO_LARGE;
                goto cleanup;
            }
            if (esp_http_client_set_header(client, name, value) != ESP_OK) {
                err = MOS_NET_ERR_ARG;
                goto cleanup;
            }
        }
    }

    esp_err_t esp_rc = esp_http_client_open(client, (int)body_len);
    if (esp_rc != ESP_OK) {
        err = classify_esp_error(esp_rc, &parsed, timeout_ms, false);
        goto cleanup;
    }
    if (body_len > 0) {
        size_t sent = 0;
        while (sent < body_len) {
            size_t chunk = body_len - sent;
            if (chunk > HTTP_WRITE_CHUNK) {
                chunk = HTTP_WRITE_CHUNK;
            }
            int written = esp_http_client_write(client, (const char*)body + sent, (int)chunk);
            if (written <= 0) {
                err = MOS_NET_ERR_IO;
                goto cleanup;
            }
            sent += (size_t)written;
        }
    }
    int64_t fetch = esp_http_client_fetch_headers(client);
    if (fetch < 0) {
        err = classify_esp_error(esp_error_from(fetch), &parsed, timeout_ms, true);
        goto cleanup;
    }
    int status = esp_http_client_get_status_code(client);
    result.status = status;
    if (cb != NULL) {
        mos_net_http_chunk_t chunk;
        memset(&chunk, 0, sizeof(chunk));
        chunk.event = MOS_NET_HTTP_STATUS;
        chunk.status = status;
        if (!cb(&chunk, ctx)) {
            request.aborted = true;
        }
    }
    if (!request.aborted) {
        uint8_t buffer[HTTP_READ_CHUNK];
        int64_t deadline_us = start_us + (int64_t)timeout_ms * 1000;
        for (;;) {
            if (esp_timer_get_time() > deadline_us) {
                err = MOS_NET_ERR_TIMEOUT;
                break;
            }
            int got = esp_http_client_read(client, (char*)buffer, sizeof(buffer));
            if (got < 0) {
                err = esp_timer_get_time() > deadline_us
                          ? MOS_NET_ERR_TIMEOUT
                          : classify_esp_error(esp_error_from(got), &parsed, timeout_ms, true);
                break;
            }
            if (got == 0) {
                break;
            }
            result.rx_bytes += (size_t)got;
            if (result.rx_bytes > MOS_NET_HTTP_MAX_RESPONSE) {
                result.truncated = true;
                err = MOS_NET_ERR_TOO_LARGE;
                break;
            }
            if (cb != NULL) {
                mos_net_http_chunk_t chunk;
                memset(&chunk, 0, sizeof(chunk));
                chunk.event = MOS_NET_HTTP_DATA;
                chunk.data = buffer;
                chunk.len = (size_t)got;
                chunk.total = result.rx_bytes;
                if (!cb(&chunk, ctx)) {
                    request.aborted = true;
                    err = MOS_NET_ERR_ABORTED;
                    break;
                }
            }
        }
        if (err == MOS_NET_OK && cb != NULL) {
            mos_net_http_chunk_t chunk;
            memset(&chunk, 0, sizeof(chunk));
            chunk.event = MOS_NET_HTTP_END;
            chunk.status = status;
            chunk.total = result.rx_bytes;
            cb(&chunk, ctx);
        }
    } else {
        err = MOS_NET_ERR_ABORTED;
    }
    if (err == MOS_NET_OK) {
        err = status_error(status, request.cloudflare_login);
    }

cleanup:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

finish:
    result.error = err;
    result.elapsed_ms = (int32_t)((esp_timer_get_time() - start_us) / 1000);
    if (out != NULL) {
        *out = result;
    }
    {
        char safe[192];
        mos_net_redact_url(url, safe, sizeof(safe));
        const char* verb = method != NULL ? method : "-";
        if (err == MOS_NET_OK) {
            ESP_LOGD(TAG, "http: %s %s -> %d, %u bytes, %ld ms", verb, safe, result.status,
                     (unsigned)result.rx_bytes, (long)result.elapsed_ms);
        } else {
            ESP_LOGW(TAG, "http: %s %s -> %s (status %d, %ld ms)", verb, safe,
                     mos_net_err_str(err), result.status, (long)result.elapsed_ms);
        }
    }
    return err;
}

mos_net_err_t mos_net_http_request(const char* method, const char* url,
                                   const char* headers_blob,
                                   const void* body, size_t body_len,
                                   uint32_t timeout_ms,
                                   mos_net_http_cb_t cb, void* ctx) {
    return mos_net_http_request_ex(method, url, headers_blob, body, body_len, timeout_ms, cb,
                                   ctx, NULL);
}
