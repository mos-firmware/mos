#pragma once
/* Commands from a computer over the USB cable, one per line:
 *
 *   @mos <number> transfer on|off|status
 *
 * The number comes back in the answer, so a script can tell it from the log.
 * Plain C without mOS headers, so the host test can include it. */
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef enum {
    CABLE_NONE = 0, /* nothing complete, or a line that is not for mOS */
    CABLE_TRANSFER_ON,
    CABLE_TRANSFER_OFF,
    CABLE_TRANSFER_STATUS,
    CABLE_UNKNOWN, /* "@mos <number>" with a command this version lacks */
} cable_cmd_t;

typedef struct {
    char text[64];
    size_t len;
    bool skip; /* the line was too long: ignore the rest of it */
} cable_line_t;

static inline cable_cmd_t cable_parse(const char* text, unsigned* id) {
    unsigned n = 0;
    int used = 0;
    if (sscanf(text, "@mos %9u %n", &n, &used) != 1 || used == 0) return CABLE_NONE;
    *id = n;
    const char* cmd = text + used;
    if (strcmp(cmd, "transfer on") == 0) return CABLE_TRANSFER_ON;
    if (strcmp(cmd, "transfer off") == 0) return CABLE_TRANSFER_OFF;
    if (strcmp(cmd, "transfer status") == 0) return CABLE_TRANSFER_STATUS;
    return CABLE_UNKNOWN;
}

/* Feed one received byte. Returns a command when it completes a line. */
static inline cable_cmd_t cable_feed(cable_line_t* line, char c, unsigned* id) {
    if (c != '\n' && c != '\r') {
        if (line->len + 1 >= sizeof(line->text)) line->skip = true;
        else line->text[line->len++] = c;
        return CABLE_NONE;
    }
    line->text[line->len] = '\0';
    const bool skip = line->skip;
    line->len = 0;
    line->skip = false;
    return skip ? CABLE_NONE : cable_parse(line->text, id);
}
