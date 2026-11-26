#pragma once
#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace logging {

enum class Level { Fatal = 1, Critical, Error, Warning, Notice, Info, Debug };  // lower value = more severe

/// The process that writes the log. A closed set, so every log line of the system names its origin the same way.
enum class Component { Coupler, FabSim, SubfabSim, TestRunner };

const char*
componentName(Component component);  ///< "Coupler", "FabSim", "SubfabSim", "TestRunner"

using Metadata = std::vector<std::pair<std::string, std::string>>;

struct Message
{
    std::chrono::system_clock::time_point timestamp;
    Level level;
    Component component;
    std::string subcomponent;  ///< the object or function the line comes from
    std::string text;
    Metadata metadata;
};

/// Padded to 7 characters so that log columns line up.
const char*
levelName(Level level);

}  // namespace logging
