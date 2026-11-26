
#include "mbap_framer.h"

#include <cstring>

FrameStatus
MbapFramer::next(MbapFrame& out) noexcept
{
    const std::size_t available = end_ - begin_;
    if (available < HeaderSize) {
        return FrameStatus::NeedMore;
    }

    const std::uint8_t* bufferPtr = buffer_.data() + begin_;
    const std::uint16_t protocolId = be16(bufferPtr + 2);
    const std::uint16_t length = be16(bufferPtr + 4);  ///< length field
    if (protocolId != 0 || length < 2 || length > 254) {
        return FrameStatus::Malformed;
    }

    const std::size_t total = 6u + length;
    if (available < total) {
        return FrameStatus::NeedMore;
    }

    out = MbapFrame{be16(bufferPtr), bufferPtr[6], {bufferPtr + HeaderSize, length - 1u}};
    begin_ += total;
    return FrameStatus::Complete;
}

/**
 * @return view of the free part of the framer's buffer
 */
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
