#pragma once

#include "logging/backend.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace coupler::logging {

class LogService
{
public:
    LogService(std::unique_ptr<Backend> backend, Component component, Level initialLevel = Level::Info);

    ~LogService();

    LogService(const LogService&) = delete;
    LogService& operator=(const LogService&) = delete;

    Component component() const { return component_; }

    void setGlobalLevel(Level level);
    Level globalLevel() const;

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

}  // namespace coupler::logging
