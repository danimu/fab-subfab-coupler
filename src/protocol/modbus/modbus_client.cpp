#include "modbus_client.h"

#include <fmt/format.h>

namespace modbus {

namespace {

using asio::as_tuple;
using asio::cancel_after;
using asio::use_awaitable;
using std::chrono::duration_cast;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

const char*
functionName(Function function)
{
    switch (function) {
        case Function::ReadHolding:
            return "FC03";
        case Function::ReadInput:
            return "FC04";
        case Function::WriteSingle:
            return "FC06";
    }
    return "FC??";
}

/// Keeps `busy_` set for the duration of one request, also when the coroutine is cancelled.
class BusyGuard
{
public:
    explicit BusyGuard(bool& flag)
        : flag_(flag)
    {
        flag_ = true;
    }
    ~BusyGuard() { flag_ = false; }
    BusyGuard(const BusyGuard&) = delete;
    BusyGuard& operator=(const BusyGuard&) = delete;

private:
    bool& flag_;
};

}  // namespace

Client::Client(asio::any_io_executor executor, ClientConfig config)
    : socket_(executor)
    , config_(std::move(config))
{}

void
Client::close() noexcept
{
    asio::error_code ignored;
    socket_.close(ignored);
    framer_.reset();  // never mix bytes of an old connection with a new one
}

asio::awaitable<Outcome<Unit>>
Client::connect()
{
    close();
    const auto started = steady_clock::now();
    const auto fail = [&](std::string detail) -> Outcome<Unit> {
        Error error = transportError(std::move(detail));
        error.request = fmt::format("connect {}:{}", config_.host, config_.port);
        error.elapsed = duration_cast<milliseconds>(steady_clock::now() - started);
        close();
        return error;
    };

    asio::ip::tcp::resolver resolver(socket_.get_executor());
    auto [resolve_ec, endpoints] = co_await resolver.async_resolve(
        config_.host, std::to_string(config_.port), as_tuple(cancel_after(config_.connectTimeout, use_awaitable)));
    if (resolve_ec) {
        co_return fail("resolve: " + resolve_ec.message());
    }

    auto [connect_ec, endpoint] =
        co_await asio::async_connect(socket_, endpoints, as_tuple(cancel_after(config_.connectTimeout, use_awaitable)));
    if (connect_ec) {
        co_return fail(connect_ec == asio::error::operation_aborted ? "connect timeout" : connect_ec.message());
    }

    asio::error_code ignored;
    socket_.set_option(asio::ip::tcp::no_delay(true), ignored);        // no send delay
    socket_.set_option(asio::socket_base::keep_alive(true), ignored);  // detect dead peers
    co_return Unit{};
}

asio::awaitable<Outcome<std::vector<std::uint8_t>>>
Client::transact(std::uint8_t unit, const std::vector<std::uint8_t>& requestPdu, const std::string& what)
{
    const auto started = steady_clock::now();
    const auto describeRequest = [&] { return fmt::format("{} unit={}", what, unit); };
    const auto finish = [&](Error error) -> Outcome<std::vector<std::uint8_t>> {
        error.request = describeRequest();
        error.elapsed = duration_cast<milliseconds>(steady_clock::now() - started);
        if (error.kind == ErrorClass::Transport || error.malformed) {
            close();  // the stream may be mid-frame
        }
        return error;
    };

    if (busy_) {
        co_return finish(transportError("another request is in flight"));
    }
    if (!connected()) {
        co_return finish(transportError("not connected"));
    }
    BusyGuard guard(busy_);

    const std::uint16_t tid = ++nextTransactionId_;  // wraps 65535 -> 0
    const auto adu = frameAdu(tid, unit, requestPdu);
    const auto deadline = steady_clock::now() + config_.requestTimeout;

    auto [write_ec, written] = co_await asio::async_write(
        socket_, asio::buffer(adu), as_tuple(cancel_after(config_.requestTimeout, use_awaitable)));
    if (write_ec) {
        co_return finish(transportError(
            write_ec == asio::error::operation_aborted ? "send timeout" : "send failed: " + write_ec.message()));
    }

    for (;;) {
        MbapFrame frame{};
        switch (framer_.next(frame)) {
            case FrameStatus::Malformed:
                co_return finish(malformedError("invalid MBAP header"));
            case FrameStatus::NeedMore: {
                const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now());
                if (remaining.count() <= 0) {
                    co_return finish(transportError("response timeout"));
                }
                auto space = framer_.compact();
                auto [read_ec, n] = co_await socket_.async_read_some(asio::buffer(space.data(), space.size()),
                                                                     as_tuple(cancel_after(remaining, use_awaitable)));
                if (read_ec) {
                    co_return finish(transportError(read_ec == asio::error::operation_aborted ? "response timeout"
                                                    : read_ec == asio::error::eof
                                                        ? "connection closed by the device"
                                                        : "receive failed: " + read_ec.message()));
                }
                framer_.commit(n);
                continue;
            }
            case FrameStatus::Complete:
                if (frame.transactionId != tid) {
                    continue;  // late reply to an older request (one that timed out): discard, keep reading
                }
                if (frame.unitId != unit) {
                    co_return finish(malformedError(fmt::format("reply from unit {}", frame.unitId)));
                }
                co_return std::vector<std::uint8_t>(frame.pdu.begin(),
                                                    frame.pdu.end());  // copy: the view dies at the next read
        }
    }
}

asio::awaitable<Outcome<std::vector<std::uint16_t>>>
Client::readRegisters(Function function, std::uint8_t unit, std::uint16_t address, std::uint16_t quantity)
{
    const std::string what = fmt::format("{} addr={} qty={}", functionName(function), address, quantity);
    if (quantity == 0 || quantity > MaxReadQuantity) {
        Error error = semanticError("quantity out of range");
        error.request = what;
        co_return error;
    }
    auto reply = co_await transact(unit, readRequestPdu(function, address, quantity), what);
    if (!reply) {
        co_return reply.error();
    }
    auto registers = parseReadResponse(function, quantity, reply.value());
    if (!registers) {
        Error error = registers.error();
        error.request = fmt::format("{} unit={}", what, unit);
        if (error.malformed) {
            close();
        }
        co_return error;
    }
    co_return registers;
}

asio::awaitable<Outcome<std::vector<std::uint16_t>>>
Client::readInputRegisters(std::uint8_t unit, std::uint16_t address, std::uint16_t quantity)
{
    co_return co_await readRegisters(Function::ReadInput, unit, address, quantity);
}

asio::awaitable<Outcome<std::vector<std::uint16_t>>>
Client::readHoldingRegisters(std::uint8_t unit, std::uint16_t address, std::uint16_t quantity)
{
    co_return co_await readRegisters(Function::ReadHolding, unit, address, quantity);
}

asio::awaitable<Outcome<Unit>>
Client::writeSingleRegister(std::uint8_t unit, std::uint16_t address, std::uint16_t value)
{
    const std::string what = fmt::format("FC06 addr={} value={}", address, value);
    const auto request = writeSingleRequestPdu(address, value);
    auto reply = co_await transact(unit, request, what);
    if (!reply) {
        co_return reply.error();
    }
    auto result = parseWriteSingleResponse(request, reply.value());
    if (!result) {
        Error error = result.error();
        error.request = fmt::format("{} unit={}", what, unit);
        if (error.malformed) {
            close();
        }
        co_return error;
    }
    co_return result;
}

}  // namespace modbus
