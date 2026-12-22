#pragma once
#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace coupler::logging {

enum class Level { Fatal = 1, Critical, Error, Warning, Notice, Info, Debug };  // lower value = more severe

enum class Component { Coupler, FabSim, SubfabSim, TestRunner };

const char*
componentName(Component component);

using Metadata = std::vector<std::pair<std::string, std::string>>;

struct Message
{
    std::chrono::system_clock::time_point timestamp;
    Level level;
    Component component;
    std::string subcomponent;
    std::string text;
    Metadata metadata;
};

// Padded to 7 characters so that the log columns line up.
const char*
levelName(Level level);

}  // namespace coupler::logging
