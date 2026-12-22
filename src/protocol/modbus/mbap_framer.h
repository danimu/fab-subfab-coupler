#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace coupler::modbus {
struct MbapFrame
{
    std::uint16_t transactionId;
    std::uint8_t unitId;
    std::span<const std::uint8_t> pdu;  // view into the framer's buffer: valid until the next read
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
    static constexpr std::size_t MaxAduSize = 260;

    FrameStatus next(MbapFrame& frame) noexcept;
    std::span<std::uint8_t> compact() noexcept;

    void commit(const std::size_t byteCount) { end_ += byteCount; }
    void reset() noexcept { begin_ = end_ = 0; }

private:
    std::array<std::uint8_t, 4 * MaxAduSize> buffer_{};
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
};

}  // namespace coupler::modbus
