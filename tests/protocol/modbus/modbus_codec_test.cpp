#include "modbus_codec.h"

#include <gtest/gtest.h>
#include <vector>

using namespace coupler::modbus;

TEST(ModbusCodec, ReadRequestGoldenBytes)
{
    const auto pdu = readRequestPdu(FunctionCode::ReadInput, 0, 28);
    EXPECT_EQ(pdu, (std::vector<std::uint8_t>{0x04, 0x00, 0x00, 0x00, 0x1C}));
    const auto adu = frameAdu(0x0102, 1, pdu);
    EXPECT_EQ(adu, (std::vector<std::uint8_t>{0x01, 0x02, 0x00, 0x00, 0x00, 0x06, 0x01, 0x04, 0x00, 0x00, 0x00, 0x1C}));
}

TEST(ModbusCodec, WriteRequestGoldenBytes)
{
    EXPECT_EQ(writeSingleRequestPdu(100, 2), (std::vector<std::uint8_t>{0x06, 0x00, 0x64, 0x00, 0x02}));
}

TEST(ModbusCodec, ParsesReadResponse)
{
    const std::vector<std::uint8_t> pdu = {0x04, 0x04, 0x00, 0x01, 0x12, 0x34};
    auto result = parseReadResponse(FunctionCode::ReadInput, 2, pdu);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.value(), (std::vector<std::uint16_t>{0x0001, 0x1234}));
}

TEST(ModbusCodec, ExceptionReplyIsAProtocolError)
{
    const std::vector<std::uint8_t> pdu = {0x84, 0x0B};
    auto result = parseReadResponse(FunctionCode::ReadInput, 28, pdu);
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.error().kind, ErrorClass::Protocol);
    EXPECT_EQ(result.error().exceptionCode, 0x0B);
    EXPECT_FALSE(result.error().malformed);  // the stream is fine, only the request was refused
}

TEST(ModbusCodec, WrongByteCountIsMalformed)
{
    const std::vector<std::uint8_t> pdu = {0x04, 0x02, 0x00, 0x01};
    auto result = parseReadResponse(FunctionCode::ReadInput, 2, pdu);
    ASSERT_FALSE(result.ok());
    EXPECT_TRUE(result.error().malformed);
}

TEST(ModbusCodec, WriteEchoAndException)
{
    const auto request = writeSingleRequestPdu(100, 1);
    EXPECT_TRUE(parseWriteSingleResponse(request, request).ok());

    const std::vector<std::uint8_t> exception = {0x86, 0x06};
    auto busy = parseWriteSingleResponse(request, exception);
    ASSERT_FALSE(busy.ok());
    EXPECT_EQ(busy.error().exceptionCode, 0x06);

    const auto other = writeSingleRequestPdu(100, 2);
    auto mismatch = parseWriteSingleResponse(request, other);
    ASSERT_FALSE(mismatch.ok());
    EXPECT_TRUE(mismatch.error().malformed);
}

TEST(ModbusCodec, ThirtyTwoBitValuesAreLowWordFirst)
{
    const std::vector<std::uint16_t> registers = {0x5678, 0x1234};
    EXPECT_EQ(u32At(registers, 0), 0x12345678u);
    const std::vector<std::uint16_t> floatOne = {0x0000, 0x3F80};  // 1.0f = 0x3F800000
    EXPECT_FLOAT_EQ(f32At(floatOne, 0), 1.0f);
}
