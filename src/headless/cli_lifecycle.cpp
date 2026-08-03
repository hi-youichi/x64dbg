#include "cli_lifecycle.h"

#include <chrono>

void CliLifecycle::set(CliState next)
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        current = next;
        ++currentGeneration;
    }
    condition.notify_all();
}
void CliLifecycle::onDebuggerState(DBGSTATE stateValue)
{
    CliState next = CliState::Initialized;
    switch(stateValue)
    {
    case initialized: next = CliState::Initialized; break;
    case paused: next = CliState::Paused; break;
    case running: next = CliState::Running; break;
    case stopped: next = CliState::Stopped; break;
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        debuggerState = stateValue;
    }
    set(next);
}

CliState CliLifecycle::state() const
{
    std::lock_guard<std::mutex> lock(mutex);
    return current;
}

uint64_t CliLifecycle::generation() const
{
    std::lock_guard<std::mutex> lock(mutex);
    return currentGeneration;
}

bool CliLifecycle::waitFor(CliState expected, uint32_t timeoutMs, uint64_t afterGeneration)
{
    std::unique_lock<std::mutex> lock(mutex);
    auto predicate = [&]
    {
        return current == expected && currentGeneration > afterGeneration;
    };
    if(timeoutMs == INFINITE)
    {
        condition.wait(lock, predicate);
        return true;
    }
    return condition.wait_for(lock, std::chrono::milliseconds(timeoutMs), predicate);
}

const char* CliLifecycle::toString(CliState stateValue)
{
    switch(stateValue)
    {
    case CliState::Starting: return "starting";
    case CliState::Initialized: return "initialized";
    case CliState::Launching: return "launching";
    case CliState::Running: return "running";
    case CliState::Paused: return "paused";
    case CliState::Stopped: return "stopped";
    case CliState::Detached: return "detached";
    case CliState::Failed: return "failed";
    case CliState::ShuttingDown: return "shutting_down";
    }
    return "unknown";
}
