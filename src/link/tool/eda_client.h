// eda_client.h - EDA feed: the adapter between the tool's EDA-like gRPC service and the coupler (architecture §5, §7).
//
// Threading: the protocol code (session, metadata, plan, resync, report stream) is written as plain
// blocking calls and runs on ONE dedicated thread, because gRPC brings its own threads and does not
// plug into Asio. Everything it learns is handed to the listener with asio::post, so the listener
// runs on the io_context thread. Nothing else is shared with the loop: no locks in the logic.
#pragma once

#include "logging/logger.h"
#include "settings.h"
#include "tool_events.h"
#include "tool_feed.h"

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class EdaClient final : public ToolFeed
{
public:
    /// `loop` is the executor of the io_context thread; `listener` is called there only and must outlive the client.
    EdaClient(config::EdaSettings config, asio::any_io_executor loop, ToolFeedListener& listener, logging::Logger log);
    ~EdaClient() override;

    EdaClient(const EdaClient&) = delete;
    EdaClient& operator=(const EdaClient&) = delete;

    void start() override;
    void stop() override;
    void requestResync() override;

private:
    class Impl;  // keeps the gRPC and protobuf headers out of this file
    std::unique_ptr<Impl> impl_;
};
