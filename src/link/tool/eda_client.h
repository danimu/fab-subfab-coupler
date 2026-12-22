// The protocol code uses blocking gRPC calls on one dedicated thread (gRPC does not plug into Asio);
// everything it learns is posted to the io_context thread, so the listener needs no locks.
#pragma once

#include "logging/logger.h"
#include "settings.h"
#include "tool_events.h"
#include "tool_feed.h"

#include <asio.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace coupler::tool {

class EdaClient final : public core::ToolFeed
{
public:
    EdaClient(config::EdaSettings settings,
              asio::any_io_executor ioExecutor,
              core::ToolFeedListener& listener,
              logging::Logger logger);
    ~EdaClient() override;

    EdaClient(const EdaClient&) = delete;
    EdaClient& operator=(const EdaClient&) = delete;

    void start() override;
    void stop() override;

private:
    class Impl;  // keeps the gRPC and protobuf headers out of this file
    std::unique_ptr<Impl> impl_;
};

}  // namespace coupler::tool
