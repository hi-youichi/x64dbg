#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class CliOutputFormat
{
    Text,
    Jsonl,
};

enum class CliExitPolicy
{
    Interactive,
    DetachOnExit,
    KillOnExit,
};

enum class CliExitCode : int
{
    Success = 0,
    CommandFailure = 1,
    InitializationFailure = 2,
    TargetFailure = 3,
    Timeout = 4,
    InternalError = 5,
    Cancelled = 6,
};

enum class CliOptionsError
{
    None,
    InvalidFormat,
    InvalidTimeout,
    ConflictingExitPolicy,
};

struct CliOptions
{
    CliOutputFormat format = CliOutputFormat::Text;
    CliExitPolicy exitPolicy = CliExitPolicy::Interactive;
    bool server = false;
    std::string serverListen = "127.0.0.1";
    std::string serverToken;
    std::string serverTokenFile;
    std::string serverReadonlyToken;
    std::string serverCertificate;
    std::string serverKey;
    uint32_t serverMaxClients = 8;
    uint32_t serverMaxQueuedBytes = 8 * 1024 * 1024;
    uint32_t serverMaxRequestsPerSecond = 0;
    std::string serverAuditFile;
    uint64_t serverAuditMaxBytes = 64 * 1024 * 1024;
    uint16_t serverPort = 8765;
    bool help = false;
    std::vector<std::string> batchCommands;
    uint32_t batchTimeoutMs = 0;
    std::string waitForState;
    bool noInitialBreak = false;
    std::string jsonlFile;
    std::string error;

    bool parseCurrentProcessCommandLine();
    static const char* helpText();
};
