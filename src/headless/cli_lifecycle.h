#pragma once

#include "../bridge/bridgemain.h"

#include <condition_variable>
#include <cstdint>
#include <mutex>

enum class CliState
{
    Starting,
    Initialized,
    Launching,
    Running,
    Paused,
    Stopped,
    Detached,
    Failed,
    ShuttingDown,
};
class CliLifecycle
{
public:
    void onDebuggerState(DBGSTATE state);
    void set(CliState state);
    CliState state() const;
    uint64_t generation() const;
    bool waitFor(CliState expected, uint32_t timeoutMs, uint64_t afterGeneration = 0);
    static const char* toString(CliState state);

private:
    mutable std::mutex mutex;
    std::condition_variable condition;
    CliState current = CliState::Starting;
    DBGSTATE debuggerState = initialized;
    uint64_t currentGeneration = 0;
};
