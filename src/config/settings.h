// settings.h - the coupler's settings as plain structs. A leaf: it includes only the standard library.
//
// The loader (loader.h) fills them from YAML; links and main.cpp consume them. The structs carry no
// defaults on purpose: config/coupler.yaml states every value.
#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace config {

enum class LogLevel { Error, Warning, Info, Debug };

struct LogSettings
{
    LogLevel level{};
    std::string file;  ///< empty: console only
};

/// Link A, EDA flavour.
struct EdaSettings
{
    std::string target;  ///< host:port of the tool's EDA service
    std::vector<std::string> chambers;
    std::chrono::milliseconds silence{};      ///< no report and no StreamPing for this long: stream is dead
    std::chrono::milliseconds callTimeout{};  ///< deadline of every unary call
    std::chrono::milliseconds retry{};        ///< pause between attempts to (re)connect
    std::chrono::milliseconds ping{};         ///< SessionPing period
    bool jobs = false;                        ///< subscribe to job events
    bool trace = false;                       ///< trace MFC1 FlowActual during executions
};

/// Link B: the abatement unit over Modbus TCP.
struct AbatementSettings
{
    std::string host;
    std::uint16_t port = 0;
    std::uint8_t unit = 0;
    std::chrono::milliseconds pollPeriod{};
    std::chrono::milliseconds connectTimeout{};
    std::chrono::milliseconds requestTimeout{};
    std::chrono::milliseconds reconnectMin{};
    std::chrono::milliseconds reconnectMax{};
    std::chrono::milliseconds frozenAfter{};  ///< scan counter unchanged this long: controller frozen
};

struct CouplerSettings
{
    LogSettings log;
    std::optional<EdaSettings> eda;              ///< nullopt: tool_feed.eda.enabled is false
    std::optional<AbatementSettings> abatement;  ///< nullopt: devices.abatement.enabled is false
};

}  // namespace config
