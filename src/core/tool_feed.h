// tool_feed.h - the seam between a feed adapter (EDA now, HSMS in stage 2) and the coupler's logic
// (architecture §7, ToolFeed).
//
// A feed delivers normalized events to a listener. The listener is always called on the
// coupler's io_context thread, never on the feed's own threads, so the logic behind it needs no locks.
#pragma once

#include "tool_events.h"

#include <string>

class ToolFeedListener
{
public:
    virtual ~ToolFeedListener() = default;

    virtual void onToolEvent(const ToolEvent& event) = 0;
    virtual void onChamberEvent(const ChamberEvent& event) = 0;
    /// Delivered after every (re)sync: the full current state, as read from the tool.
    virtual void onSnapshot(const ToolSnapshot& snapshot) = 0;
    virtual void onStatus(Feed feed, FeedStatus status, const std::string& detail) = 0;
};

class ToolFeed
{
public:
    virtual ~ToolFeed() = default;

    /// Starts connecting; returns at once. Events then arrive at the listener.
    virtual void start() = 0;
    /// Stops the feed and waits until its own threads have ended. Must not be called from the io_context thread
    /// while the loop is needed to make progress.
    virtual void stop() = 0;
    /// Asks the feed to read the tool's current values again. Thread-safe.
    virtual void requestResync() = 0;
};
