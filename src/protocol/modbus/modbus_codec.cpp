#include "modbus_codec.h"

#include <fmt/format.h>
#include <algorithm>
#include <cstring>

namespace coupler::modbus {

namespace {

constexpr std::uint8_t ExceptionBit = 0x80;

constexpr std::uint8_t
highByte(std::uint16_t value)
{
    return static_cast<std::uint8_t>(value >> 8);
}

constexpr std::uint8_t
lowByte(std::uint16_t value)
{
    return static_cast<std::uint8_t>(value & 0xFF);
}

constexpr std::uint16_t
readBigEndian16(const std::uint8_t* data)
{
    return static_cast<std::uint16_t>((data[0] << 8) | data[1]);
}

}  // namespace

Error
transportError(std::string detail)
{
    Error error;
    error.kind = ErrorClass::Transport;
    error.detail = std::move(detail);
    return error;
}

Error
busyError(std::string detail)
{
    Error error;
    error.kind = ErrorClass::Busy;
    error.detail = std::move(detail);
    return error;
}

Error
semanticError(std::string detail)
{
    Error error;
    error.kind = ErrorClass::Semantic;
    error.detail = std::move(detail);
    return error;
}

Error
protocolError(std::uint8_t exceptionCode, std::string detail)
{
    Error error;
    error.kind = ErrorClass::Protocol;
    error.exceptionCode = exceptionCode;
    error.detail = std::move(detail);
    return error;
}

Error
malformedError(std::string detail)
{
    Error error = protocolError(0, std::move(detail));
    error.malformed = true;
    return error;
}

const char*
exceptionName(std::uint8_t code)
{
    switch (code) {
        case 0x01:
            return "ILLEGAL FUNCTION";
        case 0x02:
            return "ILLEGAL DATA ADDRESS";
        case 0x03:
            return "ILLEGAL DATA VALUE";
        case 0x04:
            return "SERVER DEVICE FAILURE";
        case 0x05:
            return "ACKNOWLEDGE";
        case 0x06:
            return "SERVER DEVICE BUSY";
        case 0x0A:
            return "GATEWAY PATH UNAVAILABLE";
        case 0x0B:
            return "GATEWAY TARGET FAILED TO RESPOND";
        default:
            return "UNKNOWN EXCEPTION";
    }
}

const char*
errorClassName(const ErrorClass kind)
{
    switch (kind) {
        case ErrorClass::Transport:
            return "transport";
        case ErrorClass::Protocol:
            return "protocol";
        case ErrorClass::Semantic:
            return "semantic";
        case ErrorClass::Busy:
            return "busy";
    }
    return "?";
}

std::string
describe(const Error& error)
{
    std::string text = fmt::format("{} error: {}", errorClassName(error.kind), error.detail);
    if (error.kind == ErrorClass::Protocol && error.exceptionCode != 0) {
        text += fmt::format(" 0x{:02X} {}", error.exceptionCode, exceptionName(error.exceptionCode));
    }
    if (!error.request.empty()) {
        text += fmt::format(" [{}, after {} ms]", error.request, error.elapsed.count());
    }
    return text;
}

std::vector<std::uint8_t>
readRequestPdu(FunctionCode fc, std::uint16_t address, std::uint16_t quantity)
{
    return {static_cast<std::uint8_t>(fc), highByte(address), lowByte(address), highByte(quantity), lowByte(quantity)};
}

std::vector<std::uint8_t>
writeSingleRequestPdu(std::uint16_t address, std::uint16_t value)
{
    return {static_cast<std::uint8_t>(FunctionCode::WriteSingle),
            highByte(address),
            lowByte(address),
            highByte(value),
            lowByte(value)};
}

std::vector<std::uint8_t>
frameAdu(std::uint16_t transactionId, std::uint8_t unit, std::span<const std::uint8_t> pdu)
{
    const auto length = static_cast<std::uint16_t>(pdu.size() + 1);  // the length field counts the unit ID
    std::vector<std::uint8_t> adu{
        highByte(transactionId), lowByte(transactionId), 0x00, 0x00, highByte(length), lowByte(length), unit};
    adu.insert(adu.end(), pdu.begin(), pdu.end());
    return adu;
}

Outcome<std::vector<std::uint16_t>>
parseReadResponse(FunctionCode fc, std::uint16_t quantity, std::span<const std::uint8_t> pdu)
{
    const auto code = static_cast<std::uint8_t>(fc);
    if (pdu.empty()) {
        return malformedError("empty response");
    }
    if (pdu[0] == (code | ExceptionBit)) {
        if (pdu.size() != 2) {
            return malformedError("malformed exception response");
        }
        return protocolError(pdu[1], "exception reply");
    }
    if (pdu[0] != code) {
        return malformedError(fmt::format("unexpected function code 0x{:02X}", pdu[0]));
    }
    if (pdu.size() != 2u + 2u * quantity || pdu[1] != 2u * quantity) {
        return malformedError("byte count does not match the request");
    }
    std::vector<std::uint16_t> registers(quantity);
    for (std::size_t index = 0; index < quantity; ++index) {
        registers[index] = readBigEndian16(&pdu[2 + 2 * index]);
    }
    return registers;
}

Outcome<Unit>
parseWriteSingleResponse(std::span<const std::uint8_t> requestPdu, std::span<const std::uint8_t> pdu)
{
    const auto code = static_cast<std::uint8_t>(FunctionCode::WriteSingle);
    if (pdu.size() == 2 && pdu[0] == (code | ExceptionBit)) {
        return protocolError(pdu[1], "exception reply");
    }
    if (!std::equal(pdu.begin(), pdu.end(), requestPdu.begin(), requestPdu.end())) {
        return malformedError("FC06 echo does not match the request");
    }
    return Unit{};
}

std::uint32_t
u32At(std::span<const std::uint16_t> registers, std::size_t index)
{
    return static_cast<std::uint32_t>(registers[index]) | static_cast<std::uint32_t>(registers[index + 1]) << 16;
}

float
f32At(std::span<const std::uint16_t> registers, std::size_t index)
{
    const std::uint32_t bits = u32At(registers, index);
    float value;
    std::memcpy(&value, &bits, sizeof value);
    return value;
}

}  // namespace coupler::modbus
