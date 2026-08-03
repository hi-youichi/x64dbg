#include "cli_options.h"
#include "stringutils.h"

#include <Windows.h>
#include <shellapi.h>
#include <memory>
#include <fstream>
#include <iterator>
#include <stdexcept>

static std::string trimToken(std::string token)
{
    const auto first = token.find_first_not_of(" \t\r\n");
    if(first == std::string::npos)
        return {};
    const auto last = token.find_last_not_of(" \t\r\n");
    return token.substr(first, last - first + 1);
}

static bool equals(const std::string & value, const char* expected)
{
    return _stricmp(value.c_str(), expected) == 0;
}

static std::string commandQuote(const std::string& value)
{
    std::string quoted = "\"";
    for(const auto ch : value)
    {
        if(ch == '\"')
            quoted += '\\';
        quoted += ch;
    }
    quoted += '\"';
    return quoted;
}

bool CliOptions::parseCurrentProcessCommandLine()
{
    int argc = 0;
    auto argv = std::unique_ptr<wchar_t* [], decltype(&::LocalFree)>(
        CommandLineToArgvW(GetCommandLineW(), &argc), ::LocalFree);
    if(!argv)
    {
        error = "CommandLineToArgvW failed";
        return false;
    }

    bool exitPolicySet = false;
    bool afterSeparator = false;
    for(int i = 1; i < argc; ++i)
    {
        const auto arg = Utf16ToUtf8(argv[i]);
        if(arg == "--")
        {
            afterSeparator = true;
            continue;
        }
        if(afterSeparator)
            continue;
        if(equals(arg, "--help"))
        {
            help = true;
        }
        else if(equals(arg, "--server"))
        {
            server = true;
        }
        else if(equals(arg, "--server-listen") || arg.rfind("--server-listen=", 0) == 0)
        {
            serverListen = arg == "--server-listen" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(16);
            if(serverListen.empty())
            {
                error = "--server-listen must not be empty";
                return false;
            }
        }
        else if(equals(arg, "--server-port") || arg.rfind("--server-port=", 0) == 0)
        {
            const auto port = arg == "--server-port" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(14);
            try
            {
                const auto value = std::stoul(port);
                if(value == 0 || value > 65535)
                    throw std::out_of_range("port");
                serverPort = static_cast<uint16_t>(value);
            }
            catch(const std::exception &)
            {
                error = "--server-port must be between 1 and 65535";
                return false;
            }
        }
        else if(equals(arg, "--server-token") || arg.rfind("--server-token=", 0) == 0)
        {
            serverToken = arg == "--server-token" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(15);
            if(serverToken.empty())
            {
                error = "--server-token must not be empty";
                return false;
            }
        }
        else if(equals(arg, "--token-file") || arg.rfind("--token-file=", 0) == 0)
        {
            serverTokenFile = arg == "--token-file" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(12);
            if(serverTokenFile.empty())
            {
                error = "--token-file must not be empty";
                return false;
            }
        }
        else if(equals(arg, "--server-readonly-token") || arg.rfind("--server-readonly-token=", 0) == 0)
        {
            serverReadonlyToken = arg == "--server-readonly-token" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(24);
            if(serverReadonlyToken.empty())
            {
                error = "--server-readonly-token must not be empty";
                return false;
            }
        }
        else if(equals(arg, "--server-cert") || arg.rfind("--server-cert=", 0) == 0)
        {
            serverCertificate = arg == "--server-cert" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(13);
            if(serverCertificate.empty())
            {
                error = "--server-cert must not be empty";
                return false;
            }
        }
        else if(equals(arg, "--server-key") || arg.rfind("--server-key=", 0) == 0)
        {
            serverKey = arg == "--server-key" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(12);
            if(serverKey.empty())
            {
                error = "--server-key must not be empty";
                return false;
            }
        }
        else if(equals(arg, "--server-max-clients") || arg.rfind("--server-max-clients=", 0) == 0)
        {
            const auto value = arg == "--server-max-clients" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(21);
            try
            {
                const auto parsed = std::stoul(value);
                if(parsed < 1 || parsed > 256)
                    throw std::out_of_range("max clients");
                serverMaxClients = static_cast<uint32_t>(parsed);
            }
            catch(const std::exception&)
            {
                error = "--server-max-clients must be between 1 and 256";
                return false;
            }
        }
        else if(equals(arg, "--server-max-queued-bytes") || arg.rfind("--server-max-queued-bytes=", 0) == 0)
        {
            const auto value = arg == "--server-max-queued-bytes" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(26);
            try
            {
                const auto parsed = std::stoul(value);
                if(parsed < 64 * 1024 || parsed > 64 * 1024 * 1024)
                    throw std::out_of_range("queued bytes");
                serverMaxQueuedBytes = static_cast<uint32_t>(parsed);
            }
            catch(const std::exception&)
            {
                error = "--server-max-queued-bytes must be between 65536 and 67108864";
                return false;
            }
        }
        else if(equals(arg, "--server-max-requests-per-second") || arg.rfind("--server-max-requests-per-second=", 0) == 0)
        {
            const auto value = arg == "--server-max-requests-per-second" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(std::string("--server-max-requests-per-second=").size());
            try
            {
                const auto parsed = std::stoul(value);
                if(parsed > 100000)
                    throw std::out_of_range("requests per second");
                serverMaxRequestsPerSecond = static_cast<uint32_t>(parsed);
            }
            catch(const std::exception&)
            {
                error = "--server-max-requests-per-second must be between 0 and 100000";
                return false;
            }
        }
        else if(equals(arg, "--server-audit-file") || arg.rfind("--server-audit-file=", 0) == 0)
        {
            serverAuditFile = arg == "--server-audit-file" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(std::string("--server-audit-file=").size());
            if(serverAuditFile.empty())
            {
                error = "--server-audit-file must not be empty";
                return false;
            }
        }
        else if(equals(arg, "--server-audit-max-bytes") || arg.rfind("--server-audit-max-bytes=", 0) == 0)
        {
            const auto value = arg == "--server-audit-max-bytes" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(std::string("--server-audit-max-bytes=").size());
            try
            {
                const auto parsed = std::stoull(value);
                if(parsed < 1024 * 1024 || parsed > 1024ULL * 1024 * 1024)
                    throw std::out_of_range("audit max bytes");
                serverAuditMaxBytes = static_cast<uint64_t>(parsed);
            }
            catch(const std::exception&)
            {
                error = "--server-audit-max-bytes must be between 1048576 and 1073741824";
                return false;
            }
        }
        else if(equals(arg, "--format") || arg.rfind("--format=", 0) == 0)
        {
            std::string format = arg == "--format" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(9);
            if(equals(format, "text"))
                this->format = CliOutputFormat::Text;
            else if(equals(format, "jsonl"))
                this->format = CliOutputFormat::Jsonl;
            else
            {
                error = "--format must be text or jsonl";
                return false;
            }
        }
        else if(equals(arg, "--command") || arg.rfind("--command=", 0) == 0)
        {
            const auto command = arg == "--command" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(10);
            if(command.empty())
            {
                error = "--command must not be empty";
                return false;
            }
            batchCommands.push_back(command);
        }
        else if(equals(arg, "--script") || arg.rfind("--script=", 0) == 0)
        {
            const auto path = arg == "--script" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(9);
            if(path.empty())
            {
                error = "--script must not be empty";
                return false;
            }
            batchCommands.push_back("scriptload " + commandQuote(path));
        }
        else if(equals(arg, "--timeout") || arg.rfind("--timeout=", 0) == 0)
        {
            const auto timeout = arg == "--timeout" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(10);
            try
            {
                const auto value = std::stoul(timeout);
                if(value == 0 || value > 24U * 60U * 60U * 1000U)
                    throw std::out_of_range("timeout");
                batchTimeoutMs = static_cast<uint32_t>(value);
            }
            catch(const std::exception &)
            {
                error = "--timeout must be between 1 and 86400000 milliseconds";
                return false;
            }
        }
        else if(equals(arg, "--wait-for") || arg.rfind("--wait-for=", 0) == 0)
        {
            waitForState = arg == "--wait-for" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(11);
            if(waitForState != "initialized"
                && waitForState != "running" && waitForState != "paused"
                && waitForState != "stopped" && waitForState != "detached")
            {
                error = "--wait-for must be initialized, running, paused, stopped or detached";
                return false;
            }
        }
        else if(equals(arg, "--no-initial-break"))
        {
            noInitialBreak = true;
        }
        else if(equals(arg, "--jsonl-file") || arg.rfind("--jsonl-file=", 0) == 0)
        {
            jsonlFile = arg == "--jsonl-file" && i + 1 < argc
                ? Utf16ToUtf8(argv[++i])
                : arg.substr(13);
            if(jsonlFile.empty())
            {
                error = "--jsonl-file must not be empty";
                return false;
            }
        }
        else if(equals(arg, "--detach-on-exit"))
        {
            if(exitPolicySet && exitPolicy != CliExitPolicy::DetachOnExit)
            {
                error = "--detach-on-exit conflicts with another exit policy";
                return false;
            }
            exitPolicy = CliExitPolicy::DetachOnExit;
            exitPolicySet = true;
        }
        else if(equals(arg, "--kill-on-exit"))
        {
            if(exitPolicySet && exitPolicy != CliExitPolicy::KillOnExit)
            {
                error = "--kill-on-exit conflicts with another exit policy";
                return false;
            }
            exitPolicy = CliExitPolicy::KillOnExit;
            exitPolicySet = true;
        }
    }
    if(!serverTokenFile.empty())
    {
        if(!serverToken.empty())
        {
            error = "--token-file conflicts with --server-token";
            return false;
        }
        std::ifstream input(serverTokenFile, std::ios::binary);
        if(!input)
        {
            error = "unable to read --token-file";
            return false;
        }
        serverToken.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        serverToken = trimToken(serverToken);
        if(serverToken.empty())
        {
            error = "--token-file must contain a non-empty token";
            return false;
        }
    }
    if(!serverReadonlyToken.empty() && serverReadonlyToken == serverToken)
    {
        error = "readonly token must differ from the control token";
        return false;
    }
    if(serverCertificate.empty() != serverKey.empty())
    {
        error = "--server-cert and --server-key must be provided together";
        return false;
    }
    const auto loopback = equals(serverListen, "127.0.0.1") || equals(serverListen, "localhost") || serverListen == "::1";
    if(server && !loopback && serverToken.empty() && serverReadonlyToken.empty() && serverCertificate.empty())
    {
        error = "non-loopback agent server requires a token or TLS certificate";
        return false;
    }
    if(!jsonlFile.empty() && format != CliOutputFormat::Jsonl)
    {
        error = "--jsonl-file requires --format jsonl";
        return false;
    }
    return true;
}

const char* CliOptions::helpText()
{
    return "x64dbg CLI host options:\n"
           "  --server                  Start the WebSocket agent server\n"
           "  --server-listen <addr>    WebSocket listen address\n"
           "  --server-port <port>      WebSocket listen port\n"
           "  --server-token <token>    Require JSON-RPC authentication\n"
           "  --token-file <path>       Read the control token from a file\n"
           "  --server-readonly-token   Read-only authentication token\n"
           "  --server-cert <path>      PEM certificate for WSS\n"
           "  --server-key <path>       PEM private key for WSS\n"
           "  --server-max-clients <n>  Maximum WebSocket clients (default 8)\n"
           "  --server-max-queued-bytes <n>  Per-client send queue limit\n"
           "  --server-max-requests-per-second <n>  Per-client request rate (0 disables)\n"
           "  --server-audit-file <path>  Append JSONL request audit records\n"
           "  --server-audit-max-bytes <n>  Rotate audit file at this size (default 64 MiB)\n"
           "  --format text|jsonl       Select output format\n"
           "  --command <command>      Execute a command and exit\n"
           "  --script <file>          Execute a script and exit\n"
           "  --args <arguments>       Target argument string\n"
           "  --cwd <directory>        Target working directory\n"
           "  --timeout <ms>           Stop batch mode after the timeout\n"
           "  --wait-for <state>      Wait for initialized/running/paused/stopped/detached\n"
           "  --no-initial-break      Automatically continue the first entry break\n"
           "  --jsonl-file <path>      Write JSONL records to a file\n"
           "  --detach-on-exit          Detach when the CLI exits\n"
           "  --kill-on-exit            Stop the debuggee when the CLI exits\n"
           "  --help                    Show this help\n"
           "\n"
           "Debugger options such as -c, -cf, -pid, -plugin, -userdir and --user-dir\n"
           "are handled by the x64dbg debugger engine.\n";
}
