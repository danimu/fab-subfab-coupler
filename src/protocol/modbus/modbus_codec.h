// modbus_codec.h - pure Modbus TCP codec: building requests, parsing responses, classifying errors.
// No sockets and no clock, so everything here is testable with plain byte arrays
// (architecture §6 and §7.2).
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace modbus {

/// The three error classes of architecture §7.2.
enum class ErrorClass {
    Transport,  ///< timeout, connection lost: no usable answer
    Protocol,   ///< the device answered with an exception, or broke the protocol
    Semantic    ///< a well-formed answer whose content makes no sense (unknown state code, ...)
};

struct Error
{
    ErrorClass kind = ErrorClass::Transport;
    std::string detail;
    std::uint8_t exceptionCode = 0;  ///< Protocol: exception code of the reply, 0 if there was none
    bool malformed = false;          ///< Protocol: the reply broke the protocol, so the byte stream is not trusted
    std::string request;             ///< set by the client, e.g. "FC04 unit=1 addr=0 qty=28"
    std::chrono::milliseconds elapsed{0};  ///< set by the client
};

Error
transportError(std::string detail);
Error
semanticError(std::string detail);
Error
protocolError(std::uint8_t exceptionCode, std::string detail);
Error
malformedError(std::string detail);

struct Unit
{};  ///< value of an operation that has no result but can fail

/// A value or a classified error. (std::expected is C++23.)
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

enum class Function : std::uint8_t { ReadHolding = 0x03, ReadInput = 0x04, WriteSingle = 0x06 };

inline constexpr std::uint16_t MaxReadQuantity = 125;

const char*
exceptionName(std::uint8_t code);
const char*
errorClassName(ErrorClass kind);

/// One line for the log: class, detail, exception name, request and elapsed time.
std::string
describe(const Error& error);

// ---- requests
std::vector<std::uint8_t>
readRequestPdu(Function function, std::uint16_t address, std::uint16_t quantity);
std::vector<std::uint8_t>
writeSingleRequestPdu(std::uint16_t address, std::uint16_t value);

/// MBAP header + unit ID + PDU.
std::vector<std::uint8_t>
frameAdu(std::uint16_t transactionId, std::uint8_t unit, std::span<const std::uint8_t> pdu);

// ---- responses (PDU only; the framer has already removed the MBAP header)
Outcome<std::vector<std::uint16_t>>
parseReadResponse(Function function, std::uint16_t quantity, std::span<const std::uint8_t> pdu);

/// The normal response to FC06 is an echo of the request.
Outcome<Unit>
parseWriteSingleResponse(std::span<const std::uint8_t> requestPdu, std::span<const std::uint8_t> pdu);

// ---- register values: 32-bit values occupy two registers, low word first (Modbus guide §20.1)
std::uint32_t
u32At(std::span<const std::uint16_t> registers, std::size_t index);
float
f32At(std::span<const std::uint16_t> registers, std::size_t index);

}  // namespace modbus
