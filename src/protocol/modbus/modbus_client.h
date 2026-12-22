// Runs on the coupler's single io_context thread. One request at a time: a request that finds another
// one in flight fails immediately instead of interleaving bytes without closing the connection.
// Any transport or framing error closes the connection, because the byte stream may be mid-frame.
#pragma once

#include "mbap_framer.h"
#include "modbus_codec.h"

#include <asio.hpp>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace coupler::modbus {

struct ClientConfig
{
    std::string host = "127.0.0.1";
    std::uint16_t port = 5020;
    std::chrono::milliseconds connectTimeout{1000};
    std::chrono::milliseconds requestTimeout{500};
};

class Client
{
public:
    Client(asio::any_io_executor executor, ClientConfig config);

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    bool connected() const noexcept { return socket_.is_open(); }

    asio::awaitable<Outcome<Unit>> connect();
    void close() noexcept;

    asio::awaitable<Outcome<std::vector<std::uint16_t>>>
    readInputRegisters(std::uint8_t unit, std::uint16_t address, std::uint16_t quantity);
    asio::awaitable<Outcome<std::vector<std::uint16_t>>>
    readHoldingRegisters(std::uint8_t unit, std::uint16_t address, std::uint16_t quantity);
    asio::awaitable<Outcome<Unit>> writeSingleRegister(std::uint8_t unit, std::uint16_t address, std::uint16_t value);

private:
    asio::awaitable<Outcome<std::vector<std::uint8_t>>>
    transact(std::uint8_t unit, const std::vector<std::uint8_t>& requestPdu, const std::string& what);

    asio::awaitable<Outcome<std::vector<std::uint16_t>>>
    readRegisters(FunctionCode function, std::uint8_t unit, std::uint16_t address, std::uint16_t quantity);

    asio::ip::tcp::socket socket_;
    ClientConfig config_;
    MbapFramer framer_;
    std::uint16_t nextTransactionId_ = 0;
    bool busy_ = false;
};

}  // namespace coupler::modbus
