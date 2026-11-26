
#include "logger.h"

namespace logging {

Logger::Logger(LogService& service, std::string subcomponent)
    : service_(&service)
    , subcomponent_(std::move(subcomponent))
{}

void
Logger::setLocalLevel(std::optional<Level> level)
{
    localLevel_ = level;
}

Level
Logger::activeLevel() const
{
    return localLevel_ ? *localLevel_ : service_->globalLevel();
}

void
Logger::submit(Level level, std::string text, Metadata metadata) const
{
    if (!isEnabled(level)) {
        return;
    }
    service_->push({std::chrono::system_clock::now(),
                    level,
                    service_->component(),
                    subcomponent_,
                    std::move(text),
                    std::move(metadata)});
}

}  // namespace logging
