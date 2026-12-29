#pragma once
#include <cstdint>

namespace mcp {
constexpr uint8_t interrupts = 0x27; // ERRIF, TX0IF, RX1IF, RX0IF
constexpr uint8_t txFlag = 0x04;
enum class Result { pending, sent, failed };

// Called with the hardware lock held. TXREQ can fall at any point during
// RX processing. Only sample TX0IF after the buffer is no longer pending.
template <typename Read> Result completion(Read read) {
    uint8_t control, flags;
    if (!read(0x30, control) || (control & 0x08))
        return Result::pending;
    if (!read(0x2c, flags))
        return Result::pending;
    // One-shot mode: arbitration loss, abort and TX error are real failures.
    return (flags & txFlag) && !(control & 0x70) ? Result::sent : Result::failed;
}
} // namespace mcp
