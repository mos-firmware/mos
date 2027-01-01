/* Host test for the NT26 frame header (W24).
 *
 * The 4-byte header is the only part of the wire protocol that is pure logic;
 * a wrong length field, sequence nibble or checksum silently corrupts every
 * frame, so it gets a host test. Build/run with ./run.sh (g++, no ESP-IDF).
 */
#include <cstdio>
#include <cstring>

#include "../mos_cell_frame.h"

enum class Type : uint8_t { Ethernet = 0, AtCommand = 1 };

using Header = MosCellFrameHeaderT<Type>;

static int failures;

static void check(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        ++failures;
    }
}

static void dump(const Header& h) {
    printf("  raw: %02x %02x %02x %02x\n", h.raw[0], h.raw[1], h.raw[2], h.raw[3]);
}

int main(void) {
    {
        Header h;
        memset(&h, 0, sizeof(h));
        h.SetPayloadLength(12);
        h.SetSequence(0);
        h.SetFlowControl(false);
        h.SetType(Type::Ethernet);
        h.UpdateChecksum();
        const uint8_t expected[4] = {0x0C, 0x00, 0x00, 0x0F};
        if (memcmp(h.raw, expected, 4) != 0) {
            dump(h);
            check(false, "handshake-sized ethernet header encodes as 0C 00 00 0F");
        }
        check(h.ValidateChecksum(), "generated checksum validates");
        check(h.GetPayloadLength() == 12, "payload length round-trips");
        check(h.GetType() == Type::Ethernet, "type round-trips");
    }

    {
        Header h;
        memset(&h, 0, sizeof(h));
        h.SetPayloadLength(0x123);
        h.SetSequence(0xA);
        h.SetFlowControl(true);
        h.SetType(Type::AtCommand);
        h.UpdateChecksum();
        const uint8_t expected[4] = {0x23, 0xA1, 0x05, 0xCA};
        if (memcmp(h.raw, expected, 4) != 0) {
            dump(h);
            check(false, "AT header encodes as 23 A1 05 CA");
        }
        check(h.GetPayloadLength() == 0x123, "12-bit payload length round-trips");
        check(h.GetType() == Type::AtCommand, "AT type round-trips");
    }

    {
        Header h;
        memset(&h, 0, sizeof(h));
        h.SetPayloadLength(0xFFF);  // 12-bit maximum
        h.SetSequence(0xF);
        h.SetType(Type::Ethernet);
        h.UpdateChecksum();
        check(h.GetPayloadLength() == 0xFFF, "12-bit maximum length round-trips");
        check(h.raw[1] == 0xFF, "sequence nibble sits in the high half of byte 1");
        check(h.ValidateChecksum(), "maximum header checksum validates");
    }

    {
        // Any single-bit corruption of the first three bytes must be caught.
        Header h;
        memset(&h, 0, sizeof(h));
        h.SetPayloadLength(1600);
        h.SetSequence(3);
        h.SetType(Type::Ethernet);
        h.UpdateChecksum();
        int caught = 0;
        for (int byte = 0; byte < 3; ++byte) {
            for (int bit = 0; bit < 8; ++bit) {
                Header bad = h;
                bad.raw[byte] ^= static_cast<uint8_t>(1u << bit);
                if (!bad.ValidateChecksum()) {
                    ++caught;
                }
            }
        }
        check(caught == 24, "all 24 single-bit header corruptions are detected");
    }

    if (failures == 0) {
        printf("cell frame tests: OK\n");
        return 0;
    }
    printf("cell frame tests: %d failure(s)\n", failures);
    return 1;
}
