
#include "logger.h"

namespace coupler::logging {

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
    service_->push({.timestamp = std::chrono::system_clock::now(),
                    .level = level,
                    .component = service_->component(),
                    .subcomponent = subcomponent_,
                    .text = std::move(text),
                    .metadata = std::move(metadata)});
}

}  // namespace coupler::logging
