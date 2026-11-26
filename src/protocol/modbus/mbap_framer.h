/**
 * cutting complete Modbus TCP ADUs out of a TCP byte stream
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

struct MbapFrame
{
    std::uint16_t transactionId;
    std::uint8_t unitId;
    std::span<const std::uint8_t> pdu;  ///< view into the framer's buffer
};

enum class FrameStatus { Complete, NeedMore, Malformed };

inline std::uint16_t
be16(const std::uint8_t* data) noexcept
{
    return static_cast<std::uint16_t>((data[0] << 8) | data[1]);
}

class MbapFramer
{
public:
    static constexpr std::size_t HeaderSize = 7;
    static constexpr std::size_t MaxAduSize = 260;  ///< 7 + 253 (PDU) = ADU

    FrameStatus next(MbapFrame& out) noexcept;
    std::span<std::uint8_t> compact() noexcept;

    void commit(const std::size_t n) { end_ += n; }
    void reset() noexcept { begin_ = end_ = 0; }

private:
    std::array<std::uint8_t, 4 * MaxAduSize> buffer_{};
    std::size_t begin_ = 0;  ///< index of the first byte not yet consumed
    std::size_t end_ = 0;    ///< index one past the last byte received, i.e. the first free byte
};
