
#pragma once

#include <cstdio>
#include <string>

#include "logging/message.h"

namespace logging {

class Backend
{
public:
    virtual ~Backend() = default;
    virtual void write(const Message& message) = 0;
};

std::string
formatLine(const Message& message);

class ConsoleBackend : public Backend
{
public:
    void write(const Message& message) override;
};

class FileBackend : public Backend
{
public:
    explicit FileBackend(const std::string& path);
    ~FileBackend() override;
    FileBackend(const FileBackend&) = delete;
    FileBackend& operator=(const FileBackend&) = delete;

    void write(const Message& message) override;

private:
    std::FILE* file_;
};

}  // namespace logging
