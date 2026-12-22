
#pragma once

#include "tool_events.h"

#include <string>

namespace coupler::core {

class ToolFeedListener
{
public:
    virtual ~ToolFeedListener() = default;

    virtual void onToolEvent(const ToolEvent& event) = 0;
    virtual void onChamberEvent(const ChamberEvent& event) = 0;
    virtual void onSnapshot(const ToolSnapshot& snapshot) = 0;
    virtual void onStatus(Feed feed, FeedStatus status, const std::string& detail) = 0;
};

class ToolFeed
{
public:
    virtual ~ToolFeed() = default;

    virtual void start() = 0;
    // Blocks until the feed's own threads have ended: not from the io_context thread while the loop must progress.
    virtual void stop() = 0;
};

}  // namespace coupler::core
