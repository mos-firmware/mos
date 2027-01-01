/* Frame header for the NT26 UART-ethernet protocol (vendor wire format).
 *
 * Extracted verbatim from the vendor uart_eth_modem.h so the encoding can be
 * unit-tested on the host: a silent change here corrupts every frame, so the
 * layout and checksum are covered by host_test/test_frames.cc.
 *
 *   Byte 0: payload_length[7:0]
 *   Byte 1: seq_no[7:4], payload_length[11:8]
 *   Byte 2: reserved[7:4], type[3:2], continue[1], flow_control[0]
 *   Byte 3: checksum
 *
 * Type 0 = ethernet frame, 1 = AT command/response. Flow control: 0 = XON
 * (may send), 1 = XOFF (must not send). Checksum: ((sum >> 8) ^ sum ^ 0x03)
 * over the first three bytes, truncated to 8 bits.
 *
 * Templated on the caller's frame-type enum so the driver keeps its typed
 * `FrameType` without casts; the host test supplies its own enum.
 */
#pragma once

#include <stdint.h>

template <typename TypeEnum>
class MosCellFrameHeaderT {
public:
    uint8_t raw[4];

    uint16_t GetPayloadLength() const {
        return raw[0] | ((raw[1] & 0x0F) << 8);
    }
    void SetPayloadLength(uint16_t len) {
        raw[0] = len & 0xFF;
        raw[1] = (raw[1] & 0xF0) | ((len >> 8) & 0x0F);
    }

    void SetSequence(uint8_t seq) {
        raw[1] = (raw[1] & 0x0F) | ((seq & 0x0F) << 4);
    }

    // Flow control: 0 = XON (permit to send), 1 = XOFF (shall not send)
    void SetFlowControl(bool xoff) {
        raw[2] = (raw[2] & 0xFE) | (xoff ? 1 : 0);
    }

    TypeEnum GetType() const {
        return static_cast<TypeEnum>((raw[2] >> 2) & 0x03);
    }
    void SetType(TypeEnum type) {
        raw[2] = (raw[2] & 0xF3) | ((static_cast<uint8_t>(type) & 0x03) << 2);
    }

    uint8_t GetChecksum() const {
        return raw[3];
    }
    void SetChecksum(uint8_t sum) {
        raw[3] = sum;
    }

    uint8_t CalculateChecksum() const {
        uint32_t sum = raw[0] + raw[1] + raw[2];
        return static_cast<uint8_t>((sum >> 8) ^ sum ^ 0x03);
    }

    bool ValidateChecksum() const {
        return GetChecksum() == CalculateChecksum();
    }
    void UpdateChecksum() {
        SetChecksum(CalculateChecksum());
    }
} __attribute__((packed));

static_assert(sizeof(MosCellFrameHeaderT<uint8_t>) == 4, "frame header must be 4 bytes");
