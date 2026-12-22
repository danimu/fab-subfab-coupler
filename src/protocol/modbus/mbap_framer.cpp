
#include "mbap_framer.h"

#include <cstring>

namespace coupler::modbus {
FrameStatus
MbapFramer::next(MbapFrame& frame) noexcept
{
    const std::size_t available = end_ - begin_;
    if (available < HeaderSize) {
        return FrameStatus::NeedMore;
    }

    const std::uint8_t* frameStart = buffer_.data() + begin_;
    const std::uint16_t protocolId = be16(frameStart + 2);
    const std::uint16_t length = be16(frameStart + 4);
    if (protocolId != 0 || length < 2 || length > 254) {
        return FrameStatus::Malformed;
    }

    const std::size_t totalSize = 6u + length;
    if (available < totalSize) {
        return FrameStatus::NeedMore;
    }

    frame = MbapFrame{be16(frameStart), frameStart[6], {frameStart + HeaderSize, length - 1u}};
    begin_ += totalSize;
    return FrameStatus::Complete;
}

std::span<std::uint8_t>
MbapFramer::compact() noexcept
{
    if (begin_ != 0) {
        std::memmove(buffer_.data(), buffer_.data() + begin_, end_ - begin_);
        end_ -= begin_;
        begin_ = 0;
    }

    return {buffer_.data() + end_, buffer_.size() - end_};
}

}  // namespace coupler::modbus
