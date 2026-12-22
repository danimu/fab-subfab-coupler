#include "logging/log_service.h"

namespace coupler::logging {

LogService::LogService(std::unique_ptr<Backend> backend, Component component, Level initialLevel)
    : component_(component)
    , globalLevel_(initialLevel)
    , backend_(std::move(backend))
    , writerThread_([this] { runWriterThread(); })
{}

LogService::~LogService()
{
    {
        std::lock_guard lock(queueMutex_);
        stopRequested_ = true;
    }
    queueNotEmpty_.notify_one();
    writerThread_.join();
}

void
LogService::setGlobalLevel(Level level)
{
    globalLevel_.store(level, std::memory_order_relaxed);
}

Level
LogService::globalLevel() const
{
    return globalLevel_.load(std::memory_order_relaxed);
}

void
LogService::push(Message message)
{
    {
        std::lock_guard lock(queueMutex_);
        pendingMessages_.push_back(std::move(message));
    }
    queueNotEmpty_.notify_one();
}

void
LogService::runWriterThread()
{
    std::deque<Message> batch;
    for (;;) {
        {
            std::unique_lock lock(queueMutex_);
            queueNotEmpty_.wait(lock, [this] { return stopRequested_ || !pendingMessages_.empty(); });
            batch.swap(pendingMessages_);
            if (batch.empty()) {
                return;  // only reachable when stop was requested and the queue is drained
            }
        }
        for (const auto& message : batch) {
            backend_->write(message);
        }
        batch.clear();
    }
}

}  // namespace coupler::logging
