#include "loader.h"

#include <fmt/format.h>
#include <yaml-cpp/yaml.h>
#include <fstream>
#include <set>
#include <sstream>

namespace coupler::config {

using namespace core;  // the settings types from core are used unqualified throughout

namespace {

using std::chrono::milliseconds;

class Section
{
public:
    Section(YAML::Node node, std::string path, std::vector<std::string>& errors)
        : node_(std::move(node))
        , path_(std::move(path))
        , errors_(errors)
    {
        if (!node_.IsDefined()) {
            ok_ = false;
        } else if (!node_.IsMap()) {
            fail(path_.empty() ? "<root>" : path_, "mapping required");
            ok_ = false;
        }
    }

    Section section(const std::string& key) { return Section(child(key), join(key), errors_); }

    std::string text(const std::string& key, bool allowEmpty = false)
    {
        const auto node = child(key);
        if (!ok_ || !node.IsDefined()) {
            return {};
        }
        if (!node.IsScalar()) {
            fail(join(key), "string required");
            return {};
        }
        auto value = node.Scalar();
        if (value.empty() && !allowEmpty) {
            fail(join(key), "must not be empty");
        }
        return value;
    }

    long long integer(const std::string& key, long long low, long long high)
    {
        const auto node = child(key);
        if (!ok_ || !node.IsDefined()) {
            return low;
        }
        long long value = 0;
        try {
            if (!node.IsScalar()) {
                throw YAML::BadConversion(node.Mark());
            }
            const auto& scalarText = node.Scalar();
            std::size_t parsedLength = 0;
            value = std::stoll(scalarText, &parsedLength);
            if (parsedLength != scalarText.size()) {
                throw YAML::BadConversion(node.Mark());
            }
        } catch (const std::exception&) {
            fail(join(key), "integer required");
            return low;
        }
        if (value < low || value > high) {
            fail(join(key), fmt::format("must be from {} to {}", low, high));
            return low;
        }
        return value;
    }

    milliseconds millis(const std::string& key, long long low, long long high)
    {
        return milliseconds(integer(key, low, high));
    }

    double number(const std::string& key, double low, double high)
    {
        const auto node = child(key);
        if (!ok_ || !node.IsDefined()) {
            return low;
        }
        double value = 0;
        try {
            if (!node.IsScalar()) {
                throw YAML::BadConversion(node.Mark());
            }
            const auto& scalarText = node.Scalar();
            std::size_t parsedLength = 0;
            value = std::stod(scalarText, &parsedLength);
            if (parsedLength != scalarText.size()) {
                throw YAML::BadConversion(node.Mark());
            }
        } catch (const std::exception&) {
            fail(join(key), "number required");
            return low;
        }
        if (!(value >= low && value <= high)) {  // negated so that NaN is rejected
            fail(join(key), fmt::format("must be from {} to {}", low, high));
            return low;
        }
        return value;
    }

    bool boolean(const std::string& key)
    {
        const auto node = child(key);
        if (!ok_ || !node.IsDefined()) {
            return false;
        }
        if (node.IsScalar() && (node.Scalar() == "true" || node.Scalar() == "false")) {
            return node.Scalar() == "true";
        }
        fail(join(key), "true or false required");
        return false;
    }

    std::vector<std::string> textList(const std::string& key)
    {
        std::vector<std::string> texts;
        const auto node = child(key);
        if (!ok_ || !node.IsDefined()) {
            return texts;
        }
        if (!node.IsSequence()) {
            fail(join(key), "list required");
            return texts;
        }
        for (std::size_t index = 0; index < node.size(); ++index) {
            if (!node[index].IsScalar() || node[index].Scalar().empty()) {
                fail(fmt::format("{}[{}]", join(key), index), "non-empty string required");
            } else {
                texts.push_back(node[index].Scalar());
            }
        }
        if (texts.empty() && errors_.empty()) {
            fail(join(key), "at least one entry required");
        }
        return texts;
    }

    void fail(const std::string& path, const std::string& problem) { errors_.push_back(path + ": " + problem); }
    void failKey(const std::string& key, const std::string& problem) { fail(join(key), problem); }

    void finish()
    {
        if (!ok_) {
            return;
        }
        for (const auto& entry : node_) {
            const auto key = entry.first.as<std::string>("");
            if (!seen_.count(key)) {
                fail(join(key), "unknown key");
            }
        }
    }

private:
    YAML::Node child(const std::string& key)
    {
        seen_.insert(key);
        if (!ok_) {
            return YAML::Node(YAML::NodeType::Undefined);
        }
        const auto node = node_[key];
        if (!node.IsDefined()) {
            fail(join(key), "missing key");
        }
        return node;
    }

    std::string join(const std::string& key) const { return path_.empty() ? key : path_ + "." + key; }

    YAML::Node node_;
    std::string path_;
    std::vector<std::string>& errors_;
    std::set<std::string> seen_;
    bool ok_ = true;
};

std::optional<LogLevel>
levelFromName(const std::string& name)
{
    if (name == "error") {
        return LogLevel::Error;
    }
    if (name == "warning") {
        return LogLevel::Warning;
    }
    if (name == "info") {
        return LogLevel::Info;
    }
    if (name == "debug") {
        return LogLevel::Debug;
    }
    return std::nullopt;
}

std::optional<IdlePolicy>
idlePolicyFromName(const std::string& name)
{
    if (name == "bounded") {
        return IdlePolicy::Bounded;
    }
    if (name == "deep") {
        return IdlePolicy::Deep;
    }
    return std::nullopt;
}

LevelTiming
parseLevelTiming(Section section)
{
    LevelTiming timing;
    timing.rampDown = section.millis("ramp_down_ms", 100, 600000);
    timing.recovery = section.millis("recovery_ms", 100, 600000);
    section.finish();
    return timing;
}

IdleHintTracker::Settings
parseIdleHintSettings(Section section)
{
    IdleHintTracker::Settings settings;
    settings.trustAfter = static_cast<std::size_t>(section.integer("trust_after", 1, 1000));
    settings.tolerance = section.millis("tolerance_ms", 0, 600000);
    section.finish();
    return settings;
}

// Every key is read even when `enabled` is false, so that a disabled section is still checked.
ControlSettings
parseControlSettings(Section control,
                     std::chrono::milliseconds pollPeriod,
                     bool& enabled,
                     const std::vector<std::string>& errors)
{
    ControlSettings settings;
    enabled = control.boolean("enabled");
    settings.clientId = static_cast<std::uint16_t>(control.integer("client_id", 1, 65535));
    settings.heartbeat = control.millis("heartbeat_ms", 50, 1000);  // the device watchdog is 2 s or more
    settings.decision.margin = control.millis("margin_ms", 0, 600000);
    settings.decision.hold = control.millis("hold_ms", 0, 600000);
    settings.verifyTimeout = control.millis("verify_timeout_ms", 100, 600000);
    settings.errorStreakLimit = static_cast<unsigned>(control.integer("error_streak_limit", 1, 100));
    settings.forecast.leadTime = control.millis("lead_time_ms", 0, 600000);
    settings.claimRetry = control.millis("claim_retry_ms", 100, 60000);

    const auto policyName = control.text("idle_policy");
    if (const auto policy = idlePolicyFromName(policyName)) {
        settings.decision.idlePolicy = *policy;
    } else if (!policyName.empty()) {
        control.failKey("idle_policy", "must be one of bounded, deep");
    }

    settings.decision.sleep1 = parseLevelTiming(control.section("sleep1"));
    settings.decision.sleep2 = parseLevelTiming(control.section("sleep2"));
    settings.idleHint = parseIdleHintSettings(control.section("idle_hint"));

    auto fullRateSection = control.section("full_rate");
    settings.fullRates.fuel = fullRateSection.number("fuel_slm", 0, 1e6);
    settings.fullRates.o2 = fullRateSection.number("o2_slm", 0, 1e6);
    settings.fullRates.n2 = fullRateSection.number("n2_slm", 0, 1e6);
    settings.fullRates.water = fullRateSection.number("water_lpm", 0, 1e6);
    fullRateSection.finish();

    if (errors.empty()) {
        if (pollPeriod > settings.heartbeat) {
            control.failKey("heartbeat_ms", "must be at least poll_ms (the heartbeat is sent from the poll cycle)");
        }
        if (settings.decision.sleep2.recovery < settings.decision.sleep1.recovery) {
            control.failKey("sleep2",
                            "recovery_ms must be at least that of sleep1 (a deeper level recovers more slowly)");
        }
    }
    control.finish();
    return settings;
}

}  // namespace

LoadResult
parseCouplerSettings(std::string_view yamlText, const std::string& source)
{
    LoadResult result;
    YAML::Node root;
    try {
        auto documents = YAML::LoadAll(std::string(yamlText));
        if (documents.size() != 1) {
            result.errors.push_back(fmt::format("{}: exactly one YAML document required", source));
            return result;
        }
        root = documents.front();
    } catch (const YAML::Exception& exception) {
        result.errors.push_back(fmt::format("{}: {}", source, exception.what()));
        return result;
    }

    CouplerSettings settings;
    Section rootSection(root, "", result.errors);

    auto logSection = rootSection.section("log");
    const auto levelName = logSection.text("level");
    if (const auto level = levelFromName(levelName)) {
        settings.log.level = *level;
    } else if (!levelName.empty()) {
        logSection.failKey("level", "must be one of error, warning, info, debug");
    }
    settings.log.file = logSection.text("file", true);
    logSection.finish();

    auto toolFeedSection = rootSection.section("tool_feed");
    auto edaSection = toolFeedSection.section("eda");
    EdaSettings edaSettings;
    const bool edaEnabled = edaSection.boolean("enabled");
    edaSettings.target = edaSection.text("target");
    if (!edaSettings.target.empty() && edaSettings.target.find(':') == std::string::npos) {
        edaSection.failKey("target", "expected host:port");
    }
    edaSettings.chambers = edaSection.textList("chambers");
    edaSettings.idleHint = edaSection.boolean("idle_hint");
    edaSettings.silence = edaSection.millis("silence_ms", 100, 600000);
    edaSettings.callTimeout = edaSection.millis("call_timeout_ms", 10, 600000);
    edaSettings.retry = edaSection.millis("retry_ms", 10, 600000);
    edaSection.finish();
    toolFeedSection.finish();
    if (edaEnabled) {
        settings.eda = std::move(edaSettings);
    }

    auto devices = rootSection.section("devices");
    auto abatementSection = devices.section("abatement");
    AbatementSettings abatementSettings;
    const bool abatementEnabled = abatementSection.boolean("enabled");
    abatementSettings.host = abatementSection.text("host");
    abatementSettings.port = static_cast<std::uint16_t>(abatementSection.integer("port", 1, 65535));
    abatementSettings.unit = static_cast<std::uint8_t>(abatementSection.integer("unit", 0, 247));
    abatementSettings.pollPeriod = abatementSection.millis("poll_ms", 20, 60000);
    abatementSettings.timeout = abatementSection.millis("timeout_ms", 10, 600000);
    abatementSettings.reconnect = abatementSection.millis("reconnect_ms", 10, 600000);
    abatementSettings.frozenAfter = abatementSection.millis("frozen_after_ms", 100, 600000);
    if (abatementSettings.frozenAfter < 3 * abatementSettings.pollPeriod && result.errors.empty()) {
        abatementSection.failKey("frozen_after_ms", "must be at least three times poll_ms");
    }
    bool controlEnabled = false;
    auto parsedControlSettings = parseControlSettings(
        abatementSection.section("control"), abatementSettings.pollPeriod, controlEnabled, result.errors);
    if (controlEnabled) {
        abatementSettings.control = std::move(parsedControlSettings);
    }
    abatementSection.finish();
    devices.finish();
    if (abatementEnabled) {
        settings.abatement = std::move(abatementSettings);
    }

    rootSection.finish();
    if (result.errors.empty()) {
        result.settings = std::move(settings);
    }
    return result;
}

LoadResult
loadCouplerSettings(const std::string& path)
{
    std::ifstream file(path);
    if (!file) {
        return LoadResult{std::nullopt, {fmt::format("{}: cannot open the file", path)}};
    }
    std::stringstream text;
    text << file.rdbuf();
    return parseCouplerSettings(text.str(), path);
}

}  // namespace coupler::config
