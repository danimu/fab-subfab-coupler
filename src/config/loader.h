#pragma once

#include "settings.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace coupler::config {

struct LoadResult
{
    std::optional<CouplerSettings> settings;  // set exactly when `errors` is empty
    std::vector<std::string> errors;          // "yaml.path: problem", in document order
};

LoadResult
parseCouplerSettings(std::string_view yamlText, const std::string& source = "<text>");

LoadResult
loadCouplerSettings(const std::string& path);

}  // namespace coupler::config
