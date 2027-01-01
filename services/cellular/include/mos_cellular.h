#pragma once
/* Mos cellular service: NT26 4G modem on the domestic 470.
 *
 * Phase 1 is data only. The module speaks a *framed UART-ethernet protocol*
 * over UART2 at 2 Mbaud with MRDY/SRDY flow control, not AT on the wire: this
 * service owns the port, the handshake, the modem state machine and the
 * esp_netif (ethernet) it brings up, and exposes a small C contract to the net
 * service. AT traffic (CSQ, COPS, and later telephony) is tunnelled inside the
 * same framed link.
 *
 * Threading: mos_cellular_init() returns immediately and does the slow work
 * (hardware probe, SIM/registration, data attach) on its own worker task. All
 * getters only read a cached snapshot and are safe from any task, including
 * the UI thread. mos_cellular_set_enabled()/start()/stop() only enqueue work.
 * mos_cellular_at() blocks and must be called from a worker task.
 *
 * Hardware notes for the 470:
 *  - UART2, TX=GPIO58, RX=GPIO59, MRDY=GPIO60 (host busy), SRDY=GPIO3 (module
 *    busy). The module is a slave; the host drives MRDY.
 *  - Power: there is no dedicated modem enable. The modem sits on the shared
 *    P14 rail (also the BT/PA rail) and is on whenever the board is on. The
 *    only software "off" is AT+CFUN=0, which stops registration and data; the
 *    rail stays up.
 *  - Reset: P12 (expander pin 10, MOS_IO_TP_RST) is shared with the touch
 *    controller and is held high by the HAL; it must never be pulsed at
 *    runtime. A weak hook lets a future HAL expose a safe reset.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Errors                                                                     */
/* ------------------------------------------------------------------------- */

typedef enum {
    MOS_CELL_OK = 0,
    MOS_CELL_ERR_ARG = -1,
    MOS_CELL_ERR_STATE = -2,      /* not initialised, or modem not attached */
    MOS_CELL_ERR_NO_MEM = -3,
    MOS_CELL_ERR_IO = -4,
    MOS_CELL_ERR_UNSUPPORTED = -5, /* Wi-Fi-only hardware, or no modem running */
} mos_cell_err_t;

/* Hardware capability, as persisted in NVS "network"/"hardware" (vendor
 * compatible): -1 unknown, 0 Wi-Fi only, 1 cellular + Wi-Fi. */
typedef enum {
    MOS_CELL_PRESENCE_UNKNOWN = -1,
    MOS_CELL_PRESENCE_ABSENT = 0,
    MOS_CELL_PRESENCE_PRESENT = 1,
} mos_cell_presence_t;

typedef enum {
    MOS_CELL_STATE_UNAVAILABLE = 0, /* probe says this unit has no modem */
    MOS_CELL_STATE_OFF,             /* user switch off (CFUN=0) */
    MOS_CELL_STATE_DETECTING,       /* probing UART / AT for the module */
    MOS_CELL_STATE_STARTING,        /* modem init: CFUN, SIM, network device */
    MOS_CELL_STATE_SIM_MISSING,     /* no SIM, or SIM not ready */
    MOS_CELL_STATE_REGISTERING,     /* waiting for +CEREG (1 or 5) */
    MOS_CELL_STATE_ONLINE,          /* registered, data link up, has an IPv4 */
    MOS_CELL_STATE_ERROR,           /* init/registration failed; retrying */
} mos_cell_state_t;

/* Last failure, for logs and the settings page. */
typedef enum {
    MOS_CELL_ERR_NONE = 0,
    MOS_CELL_ERR_NOT_DETECTED,
    MOS_CELL_ERR_INIT,
    MOS_CELL_ERR_SIM,
    MOS_CELL_ERR_REG_DENIED,
    MOS_CELL_ERR_REG_TIMEOUT,
    MOS_CELL_ERR_HANDSHAKE,
    MOS_CELL_ERR_DATA,
} mos_cell_reason_t;

typedef struct {
    mos_cell_presence_t presence; /* hardware detection result */
    bool enabled;                 /* user switch (network/cell_enabled) */
    mos_cell_state_t state;
    mos_cell_reason_t reason;     /* last failure */
    bool sim_ready;               /* AT+CPIN? READY */
    int reg_state;                /* +CEREG stat: 1/5 registered, -1 unknown */
    char operator_name[32];       /* AT+COPS, "" when unknown */
    int csq;                      /* 0..31, 99 unknown (vendor scale) */
    int rssi_dbm;                 /* mapped from csq; 0 when unknown */
    char ip[16];                  /* dotted quad, "" when none */
    bool data_up;                 /* netif has an IPv4 address */
} mos_cellular_status_t;

/* Called when the data link comes up or goes down. Runs on a modem/event
 * task, never in an ISR; `ip` is "" when down. Keep it short. */
typedef void (*mos_cell_link_cb_t)(bool up, const char* ip, void* ctx);

/* ------------------------------------------------------------------------- */
/* Service                                                                    */
/* ------------------------------------------------------------------------- */

/* Loads settings, starts the worker and (once) probes for the module.
 * Must be called after esp_netif/event loop exist (i.e. after mos_net_init).
 * Idempotent. Never blocks the caller for more than a few milliseconds. */
int mos_cellular_init(void);

/* True when the persisted/live probe says the modem is present. */
bool mos_cellular_available(void);

/* Persisted capability: MOS_CELL_PRESENCE_* . */
mos_cell_presence_t mos_cellular_presence(void);

/* Start the data path (detect first if needed). Non-blocking, idempotent. */
int mos_cellular_start(void);

/* Stop the data path and put the modem in CFUN=0 (registration and data off,
 * rail still powered). Non-blocking: the worker does the teardown. */
int mos_cellular_stop(void);

/* User switch. Off: stop the stack, then AT+CFUN=0 through a control-only
 * session (registration and data stop; the rail stays powered). On: allowed
 * to start again. Persisted in network/cell_enabled. Non-blocking. */
int mos_cellular_set_enabled(bool on);
bool mos_cellular_enabled(void);

/* Cached snapshot. */
int mos_cellular_status(mos_cellular_status_t* out);

/* Registers the link callback (one consumer: the net service). */
void mos_cellular_set_link_cb(mos_cell_link_cb_t cb, void* ctx);

/* Opaque esp_netif_t* of the data interface (NULL until attached). The net
 * service casts it; nothing else should use it. */
void* mos_cellular_netif(void);

const char* mos_cell_state_str(mos_cell_state_t state);
const char* mos_cell_reason_str(mos_cell_reason_t reason);

/* Diagnostic AT passthrough over the framed link (CSQ, COPS, CLCC, ...).
 * Requires a running modem; blocks up to timeout_ms. Writes up to cap-1 bytes
 * plus a NUL. Used by diagnostics today and by telephony in phase 2. */
int mos_cellular_at(const char* cmd, char* out, size_t cap, uint32_t timeout_ms);

/* Optional weak hook implemented by the HAL when a safe modem reset exists.
 * The cellular service calls it only at start, before touching the UART. */
int mos_hal_cellular_reset(void);

#ifdef __cplusplus
}
#endif
