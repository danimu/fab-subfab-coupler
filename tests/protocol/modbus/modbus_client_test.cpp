// The client against a scripted fake device on the loopback interface: no simulator needed.
#include "modbus_client.h"

#include <gtest/gtest.h>

#include <functional>

using asio::ip::tcp;
using namespace modbus;
using namespace std::chrono_literals;

// ASSERT_* returns void, which a coroutine cannot do: fail the test and co_return instead.
#define CO_ASSERT(condition)                    \
    if (!(condition)) {                         \
        ADD_FAILURE() << "failed: " #condition; \
        co_return;                              \
    }

namespace {

/// A fake device: accepts one connection, reads one request and lets the script answer it.
struct FakeDevice
{
    using Script = std::function<asio::awaitable<void>(tcp::socket&, std::vector<std::uint8_t> request)>;

    FakeDevice(asio::io_context& io, Script deviceScript)
        : acceptor(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0))
        , script(std::move(deviceScript))
    {
        asio::co_spawn(io, serve(), asio::detached);
    }

    std::uint16_t port() const { return acceptor.local_endpoint().port(); }

    asio::awaitable<void> serve()
    {
        tcp::socket socket = co_await acceptor.async_accept(asio::use_awaitable);
        std::vector<std::uint8_t> request(12);  // every request in these tests is a 12-byte ADU
        co_await asio::async_read(socket, asio::buffer(request), asio::use_awaitable);
        co_await script(socket, request);
        asio::steady_timer hold(socket.get_executor(), 300ms);  // keep the socket open while the client reads
        co_await hold.async_wait(asio::use_awaitable);
    }

    tcp::acceptor acceptor;
    Script script;
};

std::vector<std::uint8_t>
reply(std::uint16_t tid, std::uint8_t unit, std::vector<std::uint8_t> pdu)
{
    return frameAdu(tid, unit, pdu);
}

/// Runs `body` with a connected client and the fake device's script on one io_context.
template<class Body>
void
run(FakeDevice::Script script, Body body, std::chrono::milliseconds requestTimeout = 300ms)
{
    asio::io_context io;
    FakeDevice device(io, std::move(script));
    ClientConfig config;
    config.port = device.port();
    config.requestTimeout = requestTimeout;
    Client client(io.get_executor(), config);
    bool finished = false;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            auto connected = co_await client.connect();
            EXPECT_TRUE(connected.ok());
            co_await body(client);
            finished = true;
        },
        [](std::exception_ptr exception) {
            if (exception) {
                std::rethrow_exception(exception);
            }
        });
    io.run_for(3s);
    EXPECT_TRUE(finished);
}

}  // namespace

TEST(ModbusClient, ReadsRegistersFromAFragmentedReply)
{
    run(
        [](tcp::socket& socket, std::vector<std::uint8_t> request) -> asio::awaitable<void> {
            const std::uint16_t tid = static_cast<std::uint16_t>(request[0] << 8 | request[1]);
            const auto adu = reply(tid, 1, {0x04, 0x04, 0x00, 0x01, 0x00, 0x02});
            for (std::size_t i = 0; i < adu.size(); ++i) {  // one byte at a time
                co_await asio::async_write(socket, asio::buffer(&adu[i], 1), asio::use_awaitable);
                asio::steady_timer pause(socket.get_executor(), 5ms);
                co_await pause.async_wait(asio::use_awaitable);
            }
        },
        [](Client& client) -> asio::awaitable<void> {
            auto result = co_await client.readInputRegisters(1, 0, 2);
            CO_ASSERT(result.ok());
            EXPECT_EQ(result.value(), (std::vector<std::uint16_t>{1, 2}));
            EXPECT_TRUE(client.connected());
        });
}

TEST(ModbusClient, DiscardsAStaleReplyWithAnotherTransactionId)
{
    run(
        [](tcp::socket& socket, std::vector<std::uint8_t> request) -> asio::awaitable<void> {
            const std::uint16_t tid = static_cast<std::uint16_t>(request[0] << 8 | request[1]);
            auto stale = reply(static_cast<std::uint16_t>(tid + 100), 1, {0x04, 0x02, 0x0F, 0x0F});
            auto good = reply(tid, 1, {0x04, 0x02, 0x00, 0x2A});
            stale.insert(stale.end(), good.begin(), good.end());  // both arrive in one segment
            co_await asio::async_write(socket, asio::buffer(stale), asio::use_awaitable);
        },
        [](Client& client) -> asio::awaitable<void> {
            auto result = co_await client.readInputRegisters(1, 0, 1);
            CO_ASSERT(result.ok());
            EXPECT_EQ(result.value().at(0), 42);
        });
}

TEST(ModbusClient, ExceptionReplyKeepsTheConnection)
{
    run(
        [](tcp::socket& socket, std::vector<std::uint8_t> request) -> asio::awaitable<void> {
            const std::uint16_t tid = static_cast<std::uint16_t>(request[0] << 8 | request[1]);
            co_await asio::async_write(socket, asio::buffer(reply(tid, 1, {0x84, 0x0B})), asio::use_awaitable);
        },
        [](Client& client) -> asio::awaitable<void> {
            auto result = co_await client.readInputRegisters(1, 0, 28);
            CO_ASSERT(!result.ok());
            EXPECT_EQ(result.error().kind, ErrorClass::Protocol);
            EXPECT_EQ(result.error().exceptionCode, 0x0B);
            EXPECT_TRUE(client.connected());  // a refused request says nothing about the byte stream
        });
}

TEST(ModbusClient, SilenceIsATimeoutAndClosesTheConnection)
{
    run([](tcp::socket&, std::vector<std::uint8_t>) -> asio::awaitable<void> { co_return; },  // never answers
        [](Client& client) -> asio::awaitable<void> {
            auto result = co_await client.readInputRegisters(1, 0, 28);
            CO_ASSERT(!result.ok());
            EXPECT_EQ(result.error().kind, ErrorClass::Transport);
            EXPECT_GE(result.error().elapsed, 190ms);  // the configured 200 ms timeout, minus timer rounding
            EXPECT_LT(result.error().elapsed, 400ms);
            EXPECT_FALSE(client.connected());
        },
        200ms);
}

TEST(ModbusClient, WriteIsAcceptedOnEcho)
{
    run(
        [](tcp::socket& socket, std::vector<std::uint8_t> request) -> asio::awaitable<void> {
            co_await asio::async_write(socket, asio::buffer(request), asio::use_awaitable);  // echo
        },
        [](Client& client) -> asio::awaitable<void> {
            auto result = co_await client.writeSingleRegister(1, 100, 1);
            EXPECT_TRUE(result.ok());
        });
}

TEST(ModbusClient, ConnectionRefusedIsATransportError)
{
    asio::io_context io;
    ClientConfig config;
    config.port = 1;  // nothing listens on port 1
    Client client(io.get_executor(), config);
    bool finished = false;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            auto result = co_await client.connect();
            EXPECT_FALSE(result.ok());
            EXPECT_EQ(result.error().kind, ErrorClass::Transport);
            finished = true;
        },
        asio::detached);
    io.run_for(3s);
    EXPECT_TRUE(finished);
}
