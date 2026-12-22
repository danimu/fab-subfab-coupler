#include "logging/message.h"

namespace coupler::logging {

const char*
componentName(Component component)
{
    switch (component) {
        case Component::Coupler:
            return "Coupler";
        case Component::FabSim:
            return "FabSim";
        case Component::SubfabSim:
            return "SubfabSim";
        case Component::TestRunner:
            return "TestRunner";
    }
    return "?";
}

const char*
levelName(Level level)
{
    switch (level) {
        case Level::Fatal:
            return "FATAL  ";
        case Level::Critical:
            return "CRIT   ";
        case Level::Error:
            return "ERROR  ";
        case Level::Warning:
            return "WARNING";
        case Level::Notice:
            return "NOTICE ";
        case Level::Info:
            return "INFO   ";
        case Level::Debug:
            return "DEBUG  ";
    }
    return "INVALID";
}

}  // namespace coupler::logging
