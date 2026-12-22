#include "mbap_framer.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <vector>

using namespace coupler::modbus;

namespace {

// FC03 read of 1 register at address 0, transaction 0x0102, unit 1.
const std::vector<std::uint8_t> Request = {0x01, 0x02, 0x00, 0x00, 0x00, 0x06, 0x01, 0x03, 0x00, 0x00, 0x00, 0x01};

void
feed(MbapFramer& framer, const std::uint8_t* data, std::size_t byteCount)
{
    auto space = framer.compact();
    ASSERT_GE(space.size(), byteCount);
    std::copy(data, data + byteCount, space.begin());
    framer.commit(byteCount);
}

}  // namespace

TEST(MbapFramer, CompleteFrameInOneChunk)
{
    MbapFramer framer;
    feed(framer, Request.data(), Request.size());

    MbapFrame frame{};
    ASSERT_EQ(framer.next(frame), FrameStatus::Complete);
    EXPECT_EQ(frame.transactionId, 0x0102);
    EXPECT_EQ(frame.unitId, 1);
    ASSERT_EQ(frame.pdu.size(), 5u);
    EXPECT_EQ(frame.pdu[0], 0x03);
    EXPECT_EQ(framer.next(frame), FrameStatus::NeedMore);
}

TEST(MbapFramer, FrameSplitByteByByte)
{
    MbapFramer framer;
    MbapFrame frame{};
    for (std::size_t byteIndex = 0; byteIndex + 1 < Request.size(); ++byteIndex) {
        feed(framer, &Request[byteIndex], 1);
        ASSERT_EQ(framer.next(frame), FrameStatus::NeedMore) << "after byte " << byteIndex;
    }
    feed(framer, &Request.back(), 1);
    EXPECT_EQ(framer.next(frame), FrameStatus::Complete);
}

TEST(MbapFramer, TwoFramesCoalesced)
{
    MbapFramer framer;
    std::vector<std::uint8_t> twoRequests = Request;
    twoRequests.insert(twoRequests.end(), Request.begin(), Request.end());
    feed(framer, twoRequests.data(), twoRequests.size());

    MbapFrame frame{};
    EXPECT_EQ(framer.next(frame), FrameStatus::Complete);
    EXPECT_EQ(framer.next(frame), FrameStatus::Complete);
    EXPECT_EQ(framer.next(frame), FrameStatus::NeedMore);
}

TEST(MbapFramer, WrongProtocolIdIsMalformed)
{
    MbapFramer framer;
    auto badRequest = Request;
    badRequest[3] = 0x01;
    feed(framer, badRequest.data(), badRequest.size());
    MbapFrame frame{};
    EXPECT_EQ(framer.next(frame), FrameStatus::Malformed);
}

TEST(MbapFramer, CompactKeepsUnreadBytes)
{
    // One full frame plus the first 3 bytes of the next: compacting must not lose the partial frame.
    MbapFramer framer;
    std::vector<std::uint8_t> chunk = Request;
    chunk.insert(chunk.end(), Request.begin(), Request.begin() + 3);
    feed(framer, chunk.data(), chunk.size());

    MbapFrame frame{};
    ASSERT_EQ(framer.next(frame), FrameStatus::Complete);
    ASSERT_EQ(framer.next(frame), FrameStatus::NeedMore);

    feed(framer, Request.data() + 3, Request.size() - 3);
    ASSERT_EQ(framer.next(frame), FrameStatus::Complete);
    EXPECT_EQ(frame.transactionId, 0x0102);
}

TEST(MbapFramer, CompactDoesNotOverwriteBufferedBytes)
{
    // Regression: compact() with nothing consumed yet returned the whole buffer as free space.
    MbapFramer framer;
    feed(framer, Request.data(), 3);
    auto space = framer.compact();
    EXPECT_EQ(space.size(), 4 * MbapFramer::MaxAduSize - 3);
}
