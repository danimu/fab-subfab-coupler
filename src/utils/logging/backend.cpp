#include "logging/backend.h"

#include <fmt/format.h>

#include <ctime>
#include <stdexcept>

namespace logging {

std::string
formatLine(const Message& message)
{
    using namespace std::chrono;
    const auto wholeSeconds = time_point_cast<seconds>(message.timestamp);
    const auto microseconds = duration_cast<std::chrono::microseconds>(message.timestamp - wholeSeconds).count();
    const std::time_t epochSeconds = system_clock::to_time_t(wholeSeconds);
    std::tm localTime{};
    localtime_r(&epochSeconds, &localTime);
    char dateAndTime[32];
    std::strftime(dateAndTime, sizeof(dateAndTime), "%b %e %H:%M:%S", &localTime);

    std::string singleLineText = message.text;
    for (auto& character : singleLineText) {  // one line per message keeps the file greppable
        if (character == '\n') {
            character = ' ';
        }
    }

    // "Mon DD HH:MM:SS.uuuuuu Component     : LEVEL  : subcomponent : text key=value"
    // The component column fits the longest name ("TestRunner"); a longer subcomponent just widens the line.
    std::string line = fmt::format("{}.{:06} {:<10}: {}: {:<10}: {}",
                                   dateAndTime,
                                   microseconds,
                                   componentName(message.component),
                                   levelName(message.level),
                                   message.subcomponent,
                                   singleLineText);
    for (const auto& [key, value] : message.metadata) {
        line += fmt::format(" {}={}", key, value);
    }
    return line;
}

void
ConsoleBackend::write(const Message& message)
{
    std::FILE* stream = message.level <= Level::Error ? stderr : stdout;
    fmt::print(stream, "{}\n", formatLine(message));
}

FileBackend::FileBackend(const std::string& path)
    : file_(std::fopen(path.c_str(), "a"))
{
    if (!file_) {
        throw std::runtime_error("cannot open log file " + path);
    }
    std::setvbuf(file_, nullptr, _IOLBF, 0);  // flush per line, so a crash loses nothing
}

FileBackend::~FileBackend()
{
    std::fclose(file_);
}

void
FileBackend::write(const Message& message)
{
    fmt::print(file_, "{}\n", formatLine(message));
}

}  // namespace logging
