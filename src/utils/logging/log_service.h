#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#include "logging/backend.h"

namespace logging {

class LogService
{
public:
    LogService(std::unique_ptr<Backend> backend, Component component, Level initialLevel = Level::Info);

    /// Drains the remaining messages, then joins the writer thread.
    ~LogService();

    LogService(const LogService&) = delete;
    LogService& operator=(const LogService&) = delete;

    Component component() const { return component_; }

    void setGlobalLevel(Level level);
    Level globalLevel() const;

    /// Thread-safe. Called by the loggers of all threads.
    void push(Message message);

private:
    void runWriterThread();

    const Component component_;
    std::atomic<Level> globalLevel_;
    std::unique_ptr<Backend> backend_;
    std::mutex queueMutex_;
    std::condition_variable queueNotEmpty_;
    std::deque<Message> pendingMessages_;
    bool stopRequested_ = false;
    std::thread writerThread_;  // LAST: starts only after every other member is constructed
};

}  // namespace logging
