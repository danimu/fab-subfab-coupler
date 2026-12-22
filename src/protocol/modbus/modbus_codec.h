#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace coupler::modbus {

enum class ErrorClass {
    Transport,  // timeout, connection lost: no usable answer
    Protocol,   // the device answered with an exception, or broke the protocol
    Semantic,   // a well-formed answer whose content makes no sense (unknown state code, ...)
    Busy        // client already waits on pending request
};

struct Error
{
    ErrorClass kind = ErrorClass::Transport;
    std::string detail;
    std::uint8_t exceptionCode = 0;
    bool malformed = false;  // the reply broke the protocol, so the byte stream is not trusted
    std::string request;
    std::chrono::milliseconds elapsed{0};
};

Error
transportError(std::string detail);
Error
busyError(std::string detail);
Error
semanticError(std::string detail);
Error
protocolError(std::uint8_t exceptionCode, std::string detail);
Error
malformedError(std::string detail);

struct Unit
{};

// std::expected is C++23.
template<class T>
class Outcome
{
public:
    Outcome(T value)
        : state_(std::in_place_index<0>, std::move(value))
    {}
    Outcome(Error error)
        : state_(std::in_place_index<1>, std::move(error))
    {}

    bool ok() const noexcept { return state_.index() == 0; }
    explicit operator bool() const noexcept { return ok(); }

    T& value() { return std::get<0>(state_); }
    const T& value() const { return std::get<0>(state_); }
    Error& error() { return std::get<1>(state_); }
    const Error& error() const { return std::get<1>(state_); }

private:
    std::variant<T, Error> state_;
};

enum class FunctionCode : std::uint8_t { ReadHolding = 0x03, ReadInput = 0x04, WriteSingle = 0x06 };

inline constexpr std::uint16_t MaxReadQuantity = 125;

const char*
exceptionName(std::uint8_t code);
const char*
errorClassName(ErrorClass kind);

std::string
describe(const Error& error);

std::vector<std::uint8_t>
readRequestPdu(FunctionCode fc, std::uint16_t address, std::uint16_t quantity);
std::vector<std::uint8_t>
writeSingleRequestPdu(std::uint16_t address, std::uint16_t value);

std::vector<std::uint8_t>
frameAdu(std::uint16_t transactionId, std::uint8_t unit, std::span<const std::uint8_t> pdu);

Outcome<std::vector<std::uint16_t>>
parseReadResponse(FunctionCode fc, std::uint16_t quantity, std::span<const std::uint8_t> pdu);

Outcome<Unit>
parseWriteSingleResponse(std::span<const std::uint8_t> requestPdu, std::span<const std::uint8_t> pdu);

// 32-bit values occupy two registers, low word first.
std::uint32_t
u32At(std::span<const std::uint16_t> registers, std::size_t index);
float
f32At(std::span<const std::uint16_t> registers, std::size_t index);

}  // namespace coupler::modbus
