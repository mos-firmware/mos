#include <assert.h>
#include "shell_cable_line.h"

static cable_line_t line;
static unsigned id;

static cable_cmd_t send(const char* text) {
    cable_cmd_t last = CABLE_NONE;
    for (; *text; ++text) {
        const cable_cmd_t c = cable_feed(&line, *text, &id);
        if (c != CABLE_NONE) last = c;
    }
    return last;
}

int main(void) {
    assert(send("@mos 7 transfer on\n") == CABLE_TRANSFER_ON && id == 7);
    assert(send("@mos 123456 transfer off\r\n") == CABLE_TRANSFER_OFF && id == 123456);
    assert(send("@mos 1 transfer status\n") == CABLE_TRANSFER_STATUS && id == 1);
    /* In pieces, as USB packets arrive. */
    assert(send("@mos 9 tran") == CABLE_NONE);
    assert(send("sfer on\n") == CABLE_TRANSFER_ON && id == 9);
    /* Not for mOS. */
    assert(send("\n\r\n") == CABLE_NONE);
    assert(send("transfer on\n") == CABLE_NONE);
    assert(send("@mos transfer on\n") == CABLE_NONE);
    assert(send("x@mos 1 transfer on\n") == CABLE_NONE);
    /* For mOS, but not known. */
    assert(send("@mos 2 transfer\n") == CABLE_UNKNOWN && id == 2);
    assert(send("@mos 3 transfer on now\n") == CABLE_UNKNOWN && id == 3);
    assert(send("@mos 4 erase\n") == CABLE_UNKNOWN && id == 4);
    /* A line that is too long is dropped whole, and the next one still works. */
    for (int i = 0; i < 500; ++i) assert(cable_feed(&line, 'a', &id) == CABLE_NONE);
    assert(send("@mos 5 transfer on\n") == CABLE_NONE);
    assert(send("@mos 6 transfer on\n") == CABLE_TRANSFER_ON && id == 6);
    puts("cable line: ok");
    return 0;
}
