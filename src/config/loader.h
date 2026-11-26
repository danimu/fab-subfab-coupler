// loader.h - reads config/coupler.yaml into CouplerSettings (settings.h).
//
// This is the only place that knows about YAML. Parsing is strict: every key is required, unknown
// keys are errors, and each error names the YAML path ("devices.abatement.poll_ms: ..."). The
// structs below carry no defaults of their own; the file states everything.
#pragma once

#include "settings.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace config {

struct LoadResult
{
    std::optional<CouplerSettings> settings;  ///< set exactly when `errors` is empty
    std::vector<std::string> errors;          ///< "path: problem", in document order
};

/// Parses and validates YAML text. `source` only appears in the error for unparsable text.
LoadResult
parseCouplerSettings(std::string_view yamlText, const std::string& source = "<text>");

/// Reads the file, then parse_coupler_settings(). An unreadable file is reported as an error entry.
LoadResult
loadCouplerSettings(const std::string& path);

}  // namespace config
