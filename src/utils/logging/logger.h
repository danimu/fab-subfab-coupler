#pragma once

#include "logging/log_service.h"

#include <fmt/format.h>
#include <optional>
#include <string>

namespace logging {

class Logger
{
public:
    /// `subcomponent` names the object or function the lines come from ("poller", "eda"). The component
    /// (which process) is the log service's.
    Logger(LogService& service, std::string subcomponent);

    void setLocalLevel(std::optional<Level> level);  // nullopt = follow the global level
    Level activeLevel() const;
    bool isEnabled(Level level) const { return activeLevel() >= level; }

    /// Formats only if the level is enabled. The format string is checked at compile time with C++20.
    template<typename... Args>
    void log(Level level, fmt::format_string<Args...> format, Args&&... args) const
    {
        if (isEnabled(level)) {
            submit(level, fmt::format(format, std::forward<Args>(args)...));
        }
    }

    template<typename... Args>
    void debug(fmt::format_string<Args...> format, Args&&... args) const
    {
        log(Level::Debug, format, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void info(fmt::format_string<Args...> format, Args&&... args) const
    {
        log(Level::Info, format, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void warning(fmt::format_string<Args...> format, Args&&... args) const
    {
        log(Level::Warning, format, std::forward<Args>(args)...);
    }

    template<typename... Args>
    void error(fmt::format_string<Args...> format, Args&&... args) const
    {
        log(Level::Error, format, std::forward<Args>(args)...);
    }

    /// For an already built text, with optional structured fields. Checks the level itself.
    void submit(Level level, std::string text, Metadata metadata = {}) const;

private:
    LogService* service_;
    std::string subcomponent_;
    std::optional<Level> localLevel_;
};

}  // namespace logging
