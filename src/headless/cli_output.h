#pragma once

#include "cli_options.h"

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <string>

class CliOutput
{
public:
    explicit CliOutput(CliOutputFormat format, const std::string& jsonlFile = {});
    ~CliOutput();
    bool isJsonl() const;
    bool isReady() const;

    void error(const std::string & message);
    void log(const char* message, bool html = false);
    void state(const char* state);
    void commandResult(const std::string & command, bool success);
    void exit(int code);
    void flush();

private:
    void writeJson(const std::string & type, const std::string & fields);
    void writeText(const std::string & text, bool stderrOutput = false);
    static std::string jsonEscape(const std::string & text);

    CliOutputFormat format;
    std::mutex mutex;
    std::atomic<uint64_t> sequence{0};
    FILE* jsonFile = nullptr;
    bool ready = true;
};
