#include "../bridge/bridgemain.h"
#include "../bridge/startupargs.h"
#include "stringutils.h"
#include "../dbg/_plugins.h"
#include "../dbg/_dbgfunctions.h"
#include "../dbg/concurrentqueue/blockingconcurrentqueue.h"

#include <atomic>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <map>
#include <mutex>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "cli_lifecycle.h"
#include "cli_options.h"
#include "cli_output.h"
#include "agent_server.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCryptographicHash>
#include <QStringList>
#include <QVariant>

#include <TlHelp32.h>

#define Cmd(x) DbgCmdExecDirect(x)
#define Eval(x) DbgValFromString(x)
#define dprintf(x, ...) _plugin_logprintf("[" PLUGIN_NAME "] " x, __VA_ARGS__)
#define dputs(x) _plugin_logprintf("[" PLUGIN_NAME "] %s\n", x)

static std::vector<SCRIPTTYPEINFO> scriptInfo;
static std::mutex scriptInfoMutex;
static int curScriptId = 0;
static bool dbgStopped = false;
static DWORD dwGuiThreadId = 0;
static moodycamel::BlockingConcurrentQueue<std::function<bool()>> queue;
static constexpr DWORD NoShutdownCtrlType = MAXDWORD;
static std::atomic<bool> shutdownRequested{ false };
static std::atomic<bool> consoleCloseRequested{ false };
static std::atomic<DWORD> shutdownCtrlType{ NoShutdownCtrlType };
static std::atomic<HANDLE> commandThreadHandle{ nullptr };
static std::atomic<int> cliExitCode{ 0 };
static std::atomic<unsigned long long> agentOperationSequence{ 0 };
static std::atomic<unsigned long long> agentStopSequence{ 0 };
static std::atomic<duint> agentRunToAddress{ 0 };
static std::atomic<unsigned long long> agentRunToOperation{ 0 };
static std::atomic<duint> agentEntryBreakpointAddress{ 0 };
static std::atomic<bool> agentDetachPending{ false };
static std::atomic<int> agentExitPolicyOverride{ -1 };
static std::mutex redirectLogMutex;
static FILE* redirectLogFile = nullptr;
static CliOutput* cliOutput = nullptr;
static AgentServer* activeAgentServer = nullptr;
static CliLifecycle cliLifecycle;
static CliExitPolicy cliExitPolicy = CliExitPolicy::Interactive;
static bool agentInitialBreakSent = false;
static std::atomic<bool> cliNoInitialBreak{ false };
static std::atomic<bool> cliInitialBreakAutoContinued{ false };
static std::atomic<DWORD> agentProcessId{ 0 };
static std::string agentProcessIdentity;
static std::map<std::string, duint> agentKnownModules;
static std::set<DWORD> agentKnownThreads;
static std::mutex agentLaunchEnvironmentMutex;
static QJsonObject agentLaunchEnvironment;

static std::string agentProcessImagePath(DWORD pid)
{
    if(pid == 0)
        return {};
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if(process == nullptr)
        return {};
    wchar_t imagePath[32768] = {};
    DWORD imagePathLength = static_cast<DWORD>(_countof(imagePath));
    const auto success = QueryFullProcessImageNameW(process, 0, imagePath, &imagePathLength) != FALSE;
    CloseHandle(process);
    return success ? QString::fromWCharArray(imagePath, imagePathLength).toUtf8().toStdString() : std::string();
}

static DWORD agentParentProcessId(DWORD pid)
{
    if(pid == 0)
        return 0;
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if(snapshot == INVALID_HANDLE_VALUE)
        return 0;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD parent = 0;
    if(Process32FirstW(snapshot, &entry))
    {
        do
        {
            if(entry.th32ProcessID == pid)
            {
                parent = entry.th32ParentProcessID;
                break;
            }
        }
        while(Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return parent;
}

static std::string agentProcessIdentityForPid(DWORD pid)
{
    if(pid == 0)
        return {};
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if(process == nullptr)
        return std::to_string(pid);
    FILETIME creation{}, exitTime{}, kernel{}, user{};
    const auto success = GetProcessTimes(process, &creation, &exitTime, &kernel, &user) != FALSE;
    CloseHandle(process);
    if(!success)
        return std::to_string(pid);
    const auto time = (static_cast<unsigned long long>(creation.dwHighDateTime) << 32)
        | creation.dwLowDateTime;
    std::ostringstream identity;
    identity << pid << ":0x" << std::hex << std::uppercase << time;
    return identity.str();
}

struct AgentEnvironmentBackup
{
    std::wstring name;
    bool existed = false;
    std::wstring value;
};

static bool agentReadEnvironmentVariable(const std::wstring& name, std::wstring& value)
{
    DWORD capacity = 256;
    for(;;)
    {
        std::vector<wchar_t> buffer(capacity);
        const auto length = GetEnvironmentVariableW(name.c_str(), buffer.data(), capacity);
        if(length == 0)
        {
            const auto error = GetLastError();
            if(error == ERROR_ENVVAR_NOT_FOUND)
            {
                value.clear();
                return false;
            }
            if(error == ERROR_SUCCESS)
            {
                value.clear();
                return true;
            }
            return false;
        }
        if(length < capacity - 1)
        {
            value.assign(buffer.data(), length);
            return true;
        }
        capacity = length + 1;
    }
}

static void agentRestoreEnvironment(const std::vector<AgentEnvironmentBackup>& backups)
{
    for(auto iterator = backups.rbegin(); iterator != backups.rend(); ++iterator)
    {
        if(iterator->existed)
            SetEnvironmentVariableW(iterator->name.c_str(), iterator->value.c_str());
        else
            SetEnvironmentVariableW(iterator->name.c_str(), nullptr);
    }
}

static bool agentApplyLaunchEnvironment(const QJsonObject& environment, std::vector<AgentEnvironmentBackup>& backups)
{
    backups.clear();
    backups.reserve(environment.size());
    for(auto iterator = environment.constBegin(); iterator != environment.constEnd(); ++iterator)
    {
        const auto name = Utf8ToUtf16(iterator.key().toStdString());
        AgentEnvironmentBackup backup;
        backup.name = name;
        backup.existed = agentReadEnvironmentVariable(name, backup.value);
        backups.push_back(backup);

        const auto value = iterator.value().isNull()
            ? std::wstring()
            : Utf8ToUtf16(iterator.value().toString().toStdString());
        if(!SetEnvironmentVariableW(name.c_str(), iterator.value().isNull() ? nullptr : value.c_str()))
        {
            agentRestoreEnvironment(backups);
            backups.clear();
            return false;
        }
    }
    return true;
}

static void setCliExitCode(CliExitCode code)
{
    auto expected = static_cast<int>(CliExitCode::Success);
    cliExitCode.compare_exchange_strong(expected, static_cast<int>(code));
}

static std::string agentHex(duint value)
{
    std::ostringstream stream;
    stream << "0x" << std::hex << std::uppercase << value;
    return stream.str();
}

static bool agentDecodeCompressedHex(const QString& text, std::vector<unsigned char>& data)
{
    data.clear();
    const auto input = text.toStdString();
    const auto hexValue = [](char value) -> int
    {
        if(value >= '0' && value <= '9')
            return value - '0';
        if(value >= 'a' && value <= 'f')
            return value - 'a' + 10;
        if(value >= 'A' && value <= 'F')
            return value - 'A' + 10;
        return -1;
    };
    for(size_t index = 0; index < input.size();)
    {
        if(std::isspace(static_cast<unsigned char>(input[index])))
        {
            ++index;
            continue;
        }
        if(index + 1 >= input.size())
            return false;
        const auto high = hexValue(input[index++]);
        const auto low = hexValue(input[index++]);
        if(high < 0 || low < 0)
            return false;
        const auto byte = static_cast<unsigned char>((high << 4) | low);
        data.push_back(byte);
        if(index >= input.size() || input[index] != '{')
            continue;
        ++index;
        const auto repeatStart = index;
        while(index < input.size() && input[index] != '}')
            ++index;
        if(index >= input.size() || repeatStart == index)
            return false;
        size_t repeat = 0;
        for(size_t repeatIndex = repeatStart; repeatIndex < index; ++repeatIndex)
        {
            const auto digit = hexValue(input[repeatIndex]);
            if(digit < 0 || repeat > ((std::numeric_limits<size_t>::max)() - static_cast<size_t>(digit)) / 16)
                return false;
            repeat = repeat * 16 + static_cast<size_t>(digit);
        }
        ++index;
        if(repeat < 1 || repeat > 1024 * 1024 * 16)
            return false;
        data.insert(data.end(), repeat - 1, byte);
    }
    return true;
}

static std::string agentRegisterSnapshotJson(const REGDUMP_AVX512& registers)
{
    const auto& context = registers.regcontext;
    std::ostringstream json;
    json << "{\"cax\":\"" << agentHex(context.cax)
         << "\",\"ccx\":\"" << agentHex(context.ccx)
         << "\",\"cdx\":\"" << agentHex(context.cdx)
         << "\",\"cbx\":\"" << agentHex(context.cbx)
         << "\",\"csp\":\"" << agentHex(context.csp)
         << "\",\"cbp\":\"" << agentHex(context.cbp)
         << "\",\"csi\":\"" << agentHex(context.csi)
         << "\",\"cdi\":\"" << agentHex(context.cdi)
#ifdef _WIN64
         << "\",\"r8\":\"" << agentHex(context.r8)
         << "\",\"r9\":\"" << agentHex(context.r9)
         << "\",\"r10\":\"" << agentHex(context.r10)
         << "\",\"r11\":\"" << agentHex(context.r11)
         << "\",\"r12\":\"" << agentHex(context.r12)
         << "\",\"r13\":\"" << agentHex(context.r13)
         << "\",\"r14\":\"" << agentHex(context.r14)
         << "\",\"r15\":\"" << agentHex(context.r15)
#endif
         << "\",\"cip\":\"" << agentHex(context.cip)
         << "\",\"eflags\":\"" << agentHex(context.eflags) << "\"}";
    return json.str();
}

static std::string agentRawHex(const void* data, size_t size)
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    std::ostringstream json;
    json << std::hex << std::setfill('0');
    for(size_t index = 0; index < size; ++index)
        json << std::setw(2) << static_cast<unsigned int>(bytes[index]);
    return json.str();
}

static std::string agentSimdSnapshotJson(const REGDUMP_AVX512& registers)
{
    const auto& context = registers.regcontext;
    std::ostringstream json;
    json << "{\"zmm\":[";
    for(size_t index = 0; index < sizeof(context.ZmmRegisters) / sizeof(context.ZmmRegisters[0]); ++index)
    {
        if(index)
            json << ',';
        json << "{\"name\":\"zmm" << index << "\",\"data_hex\":\""
             << agentRawHex(&context.ZmmRegisters[index], sizeof(context.ZmmRegisters[index])) << "\"}";
    }
    json << "],\"opmask\":[";
    for(size_t index = 0; index < sizeof(context.Opmask) / sizeof(context.Opmask[0]); ++index)
    {
        if(index)
            json << ',';
        json << "{\"name\":\"k" << index << "\",\"value\":\""
             << agentHex(context.Opmask[index]) << "\"}";
    }
    json << "],\"mxcsr\":\"" << agentHex(context.MxCsr) << "\"}";
    return json.str();
}

static std::string agentDebugContextJson(const REGDUMP_AVX512& registers)
{
    const auto& context = registers.regcontext;
    std::ostringstream json;
    json << "{\"dr0\":\"" << agentHex(context.dr0)
         << "\",\"dr1\":\"" << agentHex(context.dr1)
         << "\",\"dr2\":\"" << agentHex(context.dr2)
         << "\",\"dr3\":\"" << agentHex(context.dr3)
         << "\",\"dr6\":\"" << agentHex(context.dr6)
         << "\",\"dr7\":\"" << agentHex(context.dr7)
         << "\",\"segments\":{\"cs\":\"" << agentHex(context.cs)
         << "\",\"ss\":\"" << agentHex(context.ss)
         << "\",\"ds\":\"" << agentHex(context.ds)
         << "\",\"es\":\"" << agentHex(context.es)
         << "\",\"fs\":\"" << agentHex(context.fs)
         << "\",\"gs\":\"" << agentHex(context.gs) << "\"}}";
    return json.str();
}

static std::string agentThreadContextJson(const THREADCONTEXT& context)
{
    std::ostringstream json;
    json << "{\"cax\":\"" << agentHex(context.cax)
         << "\",\"ccx\":\"" << agentHex(context.ccx)
         << "\",\"cdx\":\"" << agentHex(context.cdx)
         << "\",\"cbx\":\"" << agentHex(context.cbx)
         << "\",\"csp\":\"" << agentHex(context.csp)
         << "\",\"cbp\":\"" << agentHex(context.cbp)
         << "\",\"csi\":\"" << agentHex(context.csi)
         << "\",\"cdi\":\"" << agentHex(context.cdi)
#ifdef _WIN64
         << "\",\"r8\":\"" << agentHex(context.r8)
         << "\",\"r9\":\"" << agentHex(context.r9)
         << "\",\"r10\":\"" << agentHex(context.r10)
         << "\",\"r11\":\"" << agentHex(context.r11)
         << "\",\"r12\":\"" << agentHex(context.r12)
         << "\",\"r13\":\"" << agentHex(context.r13)
         << "\",\"r14\":\"" << agentHex(context.r14)
         << "\",\"r15\":\"" << agentHex(context.r15)
#endif
         << "\",\"cip\":\"" << agentHex(context.cip)
         << "\",\"eflags\":\"" << agentHex(context.eflags)
         << "\",\"dr0\":\"" << agentHex(context.dr0)
         << "\",\"dr1\":\"" << agentHex(context.dr1)
         << "\",\"dr2\":\"" << agentHex(context.dr2)
         << "\",\"dr3\":\"" << agentHex(context.dr3)
         << "\",\"dr6\":\"" << agentHex(context.dr6)
         << "\",\"dr7\":\"" << agentHex(context.dr7) << "\"}";
    return json.str();
}

static std::string agentBytes(const std::vector<unsigned char>& bytes)
{
    std::ostringstream stream;
    stream << std::hex << std::setfill('0');
    for(const auto byte : bytes)
        stream << std::setw(2) << static_cast<unsigned int>(byte);
    return stream.str();
}

static bool agentParsePattern(const std::string& text, std::vector<int>& pattern)
{
    std::string compact;
    for(const auto ch : text)
    {
        if(!std::isspace(static_cast<unsigned char>(ch)))
            compact.push_back(ch);
    }
    if(compact.empty() || compact.size() % 2 != 0)
        return false;
    for(size_t i = 0; i < compact.size(); i += 2)
    {
        const auto high = compact[i];
        const auto low = compact[i + 1];
        if(high == '?' && low == '?')
        {
            pattern.push_back(-1);
            continue;
        }
        if(high == '?' || low == '?')
            return false;
        const auto hex = [](char value) -> int
        {
            if(value >= '0' && value <= '9') return value - '0';
            if(value >= 'a' && value <= 'f') return value - 'a' + 10;
            if(value >= 'A' && value <= 'F') return value - 'A' + 10;
            return -1;
        };
        const auto highValue = hex(high);
        const auto lowValue = hex(low);
        if(highValue < 0 || lowValue < 0)
            return false;
        pattern.push_back((highValue << 4) | lowValue);
    }
    return !pattern.empty();
}

static bool agentPagination(const QJsonObject& params, int defaultLimit, int maxLimit, int& offset, int& limit, std::string& error)
{
    offset = 0;
    limit = defaultLimit;
    const auto readInt = [&](const QString& name, int& target) -> bool
    {
        if(!params.contains(name))
            return true;
        const auto value = params.value(name);
        bool ok = value.isDouble();
        target = ok ? value.toInt() : value.toString().toInt(&ok);
        return ok;
    };
    if(!readInt(QStringLiteral("offset"), offset) || !readInt(QStringLiteral("limit"), limit)
        || offset < 0 || limit < 1 || limit > maxLimit)
    {
        error = "offset must be non-negative and limit must be between 1 and " + std::to_string(maxLimit);
        return false;
    }
    return true;
}

static std::string agentJsonEscape(const std::string& value)
{
    std::ostringstream stream;
    for(const auto ch : value)
    {
        switch(ch)
        {
        case '\\': stream << "\\\\"; break;
        case '"': stream << "\\\""; break;
        case '\n': stream << "\\n"; break;
        case '\r': stream << "\\r"; break;
        case '\t': stream << "\\t"; break;
        default:
            if(static_cast<unsigned char>(ch) < 0x20)
                stream << ' ';
            else
                stream << ch;
            break;
        }
    }
    return stream.str();
}

static const char* agentSymbolStatusName(duint address)
{
    const auto status = DbgFunctions() && DbgFunctions()->ModSymbolStatus
        ? DbgFunctions()->ModSymbolStatus(address) : MODSYMUNLOADED;
    return status == MODSYMLOADED ? "loaded"
        : status == MODSYMLOADING ? "loading" : "unloaded";
}

static std::string agentSourceLocationJson(duint address)
{
    char sourceFile[MAX_STRING_SIZE] = "";
    int sourceLine = 0;
    const auto found = DbgFunctions() && DbgFunctions()->GetSourceFromAddr
        && DbgFunctions()->GetSourceFromAddr(address, sourceFile, &sourceLine);
    std::ostringstream json;
    json << "{\"address\":\"" << agentHex(address) << "\",\"found\":" << (found ? "true" : "false")
         << ",\"symbol_status\":\"" << agentSymbolStatusName(address) << "\"";
    if(found)
        json << ",\"source_file\":\"" << agentJsonEscape(sourceFile)
             << "\",\"source_line\":" << sourceLine;
    json << '}';
    return json.str();
}

static std::string agentInstructionJson(duint address)
{
    DISASM_INSTR instruction{};
    DbgDisasmAt(address, &instruction);
    if(instruction.instr_size <= 0 || instruction.instruction[0] == '\0')
        return "{}";

    std::ostringstream json;
    json << "{\"address\":\"" << agentHex(address)
         << "\",\"size\":" << instruction.instr_size
         << ",\"type\":" << static_cast<int>(instruction.type)
         << ",\"argcount\":" << instruction.argcount
         << ",\"instruction\":\"" << agentJsonEscape(instruction.instruction)
         << "\",\"arguments\":[";
    const auto argumentCount = instruction.argcount < 3 ? instruction.argcount : 3;
    for(int argumentIndex = 0; argumentIndex < argumentCount; ++argumentIndex)
    {
        if(argumentIndex)
            json << ',';
        const auto& argument = instruction.arg[argumentIndex];
        json << "{\"index\":" << argumentIndex
             << ",\"type\":" << static_cast<int>(argument.type)
             << ",\"segment\":" << static_cast<int>(argument.segment)
             << ",\"mnemonic\":\"" << agentJsonEscape(argument.mnemonic)
             << "\",\"constant\":\"" << agentHex(argument.constant)
             << "\",\"value\":\"" << agentHex(argument.value)
             << "\",\"memvalue\":\"" << agentHex(argument.memvalue) << "\"}";
    }
    json << "]";
    std::vector<unsigned char> rawBytes(static_cast<size_t>(instruction.instr_size));
    if(DbgMemRead(address, rawBytes.data(), static_cast<duint>(rawBytes.size())))
        json << ",\"bytes\":\"" << agentBytes(rawBytes) << "\"";
    SYMBOLINFOCPP symbol;
    if(DbgGetSymbolInfoAt(address, &symbol))
    {
        const auto name = symbol.undecoratedSymbol != nullptr
            ? symbol.undecoratedSymbol : symbol.decoratedSymbol;
        if(name != nullptr)
            json << ",\"symbol\":\"" << agentJsonEscape(name) << "\"";
    }
    json << ",\"source\":" << agentSourceLocationJson(address) << "}";
    return json.str();
}

static std::string agentHardwareBreakpointContextJson(const REGDUMP_AVX512& registers, duint instructionAddress)
{
    EXCEPTION_DEBUG_INFO exceptionInfo{};
    const auto hardwareAtInstruction = DbgGetBpxTypeAt(instructionAddress) == bp_hardware;
    if(!hardwareAtInstruction && (!DbgGetLastException(&exceptionInfo)
        || exceptionInfo.ExceptionRecord.ExceptionCode != EXCEPTION_SINGLE_STEP))
        return "{}";
    const auto debugStatus = registers.regcontext.dr6;
    if((debugStatus & 0xF) == 0 && !hardwareAtInstruction)
        return "{}";

    BPMAP breakpoints{};
    DbgGetBpList(bp_hardware, &breakpoints);
    std::ostringstream json;
    json << "{\"kind\":\"hardware\",\"dr6\":\"" << agentHex(debugStatus)
         << "\",\"slots\":[";
    bool first = true;
    for(int index = 0; index < breakpoints.count; ++index)
    {
        const auto& breakpoint = breakpoints.bp[index];
        const auto slotTriggered = breakpoint.slot <= 3
            && (debugStatus & (static_cast<duint>(1) << breakpoint.slot)) != 0;
        const auto instructionTriggered = hardwareAtInstruction && breakpoint.addr == instructionAddress;
        if(!breakpoint.enabled || (!slotTriggered && !instructionTriggered))
            continue;
        if(!first)
            json << ',';
        first = false;
        const auto access = breakpoint.typeEx == hw_write ? "write"
            : breakpoint.typeEx == hw_execute ? "execute" : "read_write";
        const auto size = breakpoint.hwSize == hw_word ? 2
            : breakpoint.hwSize == hw_dword ? 4
            : breakpoint.hwSize == hw_qword ? 8 : 1;
        json << "{\"slot\":" << breakpoint.slot
             << ",\"address\":\"" << agentHex(breakpoint.addr)
             << "\",\"access\":\"" << access
             << "\",\"size\":" << size
             << ",\"name\":\"" << agentJsonEscape(breakpoint.name) << "\"}";
    }
    json << "]}";
    if(breakpoints.bp)
        BridgeFree(breakpoints.bp);
    return first ? "{}" : json.str();
}

static std::string agentMemoryBreakpointContextJson()
{
    EXCEPTION_DEBUG_INFO exceptionInfo{};
    if(!DbgGetLastException(&exceptionInfo))
        return "{}";
    const auto& record = exceptionInfo.ExceptionRecord;
    if(record.ExceptionCode != EXCEPTION_GUARD_PAGE
        && record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return "{}";
    if(record.NumberParameters < 2)
        return "{}";

    const auto accessKind = record.ExceptionInformation[0] == 0 ? "read"
        : record.ExceptionInformation[0] == 1 ? "write"
        : record.ExceptionInformation[0] == 8 ? "execute" : "unknown";
    const auto accessAddress = static_cast<duint>(record.ExceptionInformation[1]);
    BPMAP breakpoints{};
    DbgGetBpList(bp_memory, &breakpoints);
    const BRIDGEBP* matched = nullptr;
    for(int index = 0; index < breakpoints.count; ++index)
    {
        const auto& breakpoint = breakpoints.bp[index];
        if(!breakpoint.enabled)
            continue;
        const auto inRange = accessAddress >= breakpoint.addr
            && (breakpoint.memSize == 0 || accessAddress - breakpoint.addr < breakpoint.memSize);
        if(inRange)
        {
            matched = &breakpoint;
            break;
        }
    }
    if(!matched)
    {
        if(breakpoints.bp)
            BridgeFree(breakpoints.bp);
        return "{}";
    }
    const auto configuredAccess = matched->typeEx == mem_read ? "read"
        : matched->typeEx == mem_write ? "write"
        : matched->typeEx == mem_execute ? "execute" : "access";
    std::ostringstream json;
    json << "{\"kind\":\"memory\",\"exception_code\":\"" << agentHex(record.ExceptionCode)
         << "\",\"access\":\"" << accessKind
         << "\",\"configured_access\":\"" << configuredAccess
         << "\",\"access_address\":\"" << agentHex(accessAddress)
         << "\",\"breakpoint_address\":\"" << agentHex(matched->addr)
         << "\",\"breakpoint_size\":" << matched->memSize
         << ",\"name\":\"" << agentJsonEscape(matched->name) << "\"}";
    if(breakpoints.bp)
        BridgeFree(breakpoints.bp);
    return json.str();
}

static std::string agentRunToExpression(const std::string& command)
{
    constexpr auto prefix = "bp \"";
    constexpr auto runSuffix = "; run";
    if(command.rfind(prefix, 0) != 0 || command.size() <= strlen(prefix) + strlen(runSuffix))
        return {};
    const auto suffixOffset = command.size() - strlen(runSuffix);
    if(command.compare(suffixOffset, strlen(runSuffix), runSuffix) != 0)
        return {};
    size_t breakpointMarker = std::string::npos;
    for(size_t i = strlen(prefix); i < suffixOffset; ++i)
    {
        if(command[i] != '"' || (i > 0 && command[i - 1] == '\\'))
            continue;
        breakpointMarker = i;
        break;
    }
    if(breakpointMarker == std::string::npos)
        return {};
    auto expression = command.substr(strlen(prefix), breakpointMarker - strlen(prefix));
    std::string unescaped;
    unescaped.reserve(expression.size());
    for(size_t i = 0; i < expression.size(); ++i)
    {
        if(expression[i] == '\\' && i + 1 < expression.size() && expression[i + 1] == '"')
            ++i;
        unescaped.push_back(expression[i]);
    }
    return unescaped;
}

static bool agentHexDecode(const std::string& text, std::vector<unsigned char>& bytes)
{
    if(text.empty() || (text.size() % 2) != 0)
        return false;
    bytes.clear();
    bytes.reserve(text.size() / 2);
    for(size_t i = 0; i < text.size(); i += 2)
    {
        const auto high = static_cast<unsigned char>(text[i]);
        const auto low = static_cast<unsigned char>(text[i + 1]);
        if(!std::isxdigit(high) || !std::isxdigit(low))
            return false;
        const auto nibble = [](unsigned char value)
        {
            if(value >= '0' && value <= '9')
                return static_cast<unsigned char>(value - '0');
            if(value >= 'a' && value <= 'f')
                return static_cast<unsigned char>(value - 'a' + 10);
            return static_cast<unsigned char>(value - 'A' + 10);
        };
        bytes.push_back(static_cast<unsigned char>((nibble(high) << 4) | nibble(low)));
    }
    return true;
}

static void stopRedirectLog()
{
    std::lock_guard<std::mutex> lock(redirectLogMutex);
    if(redirectLogFile)
    {
        fclose(redirectLogFile);
        redirectLogFile = nullptr;
    }
}

static void startRedirectLog(const char* filename)
{
    stopRedirectLog();
    if(filename == nullptr || *filename == '\0')
        return;

    FILE* file = nullptr;
    if(_wfopen_s(&file, Utf8ToUtf16(filename).c_str(), L"ab") != 0 || file == nullptr)
    {
        if(cliOutput)
            cliOutput->error(std::string("failed to redirect log to ") + filename);
        return;
    }

    std::lock_guard<std::mutex> lock(redirectLogMutex);
    redirectLogFile = file;
}

static void appendRedirectedLog(const char* text)
{
    if(text == nullptr || *text == '\0')
        return;

    std::lock_guard<std::mutex> lock(redirectLogMutex);
    if(redirectLogFile == nullptr)
        return;

    fwrite(text, 1, strlen(text), redirectLogFile);
    fflush(redirectLogFile);
}

static void requestShutdown()
{
    if(shutdownRequested.exchange(true))
        return;
    queue.enqueue([]()
    {
        return false;
    });
}

static const char* shutdownCtrlTypeToString(DWORD ctrlType)
{
    switch(ctrlType)
    {
    case CTRL_C_EVENT:
        return "Ctrl+C";
    case CTRL_BREAK_EVENT:
        return "Ctrl+Break";
    case CTRL_CLOSE_EVENT:
        return "console close";
    case CTRL_LOGOFF_EVENT:
        return "logoff";
    case CTRL_SHUTDOWN_EVENT:
        return "system shutdown";
    default:
        return nullptr;
    }
}

static BOOL WINAPI consoleCtrlHandler(DWORD ctrlType)
{
    switch(ctrlType)
    {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        shutdownCtrlType = ctrlType;
        consoleCloseRequested = true;
        setCliExitCode(CliExitCode::Cancelled);
        requestShutdown();
        if(auto handle = commandThreadHandle.load())
            CancelSynchronousIo(handle);
        return TRUE;
    default:
        return FALSE;
    }
}

struct GuiState
{
    duint disasm = 0;
    duint cip = 0;
    duint dump = 0;
    duint stack = 0;
    duint csp = 0;
    duint graph = 0;
    duint memmap = 0;
    duint symmod = 0;
    std::string globalNotes;
    std::string debuggeeNotes;
} guistate;

extern "C" __declspec(dllexport) int _gui_guiinit(int argc, char* argv[])
{
    shutdownRequested = false;
    consoleCloseRequested = false;
    shutdownCtrlType = NoShutdownCtrlType;
    commandThreadHandle = nullptr;
    cliExitCode = 0;
    agentOperationSequence = 0;
    agentStopSequence = 0;
    agentRunToAddress = 0;
    agentRunToOperation = 0;
    agentEntryBreakpointAddress = 0;
    agentExitPolicyOverride = -1;
    agentInitialBreakSent = false;
    cliNoInitialBreak = false;
    cliInitialBreakAutoContinued = false;
    agentKnownModules.clear();
    agentKnownThreads.clear();

    CliOptions options;
    if(!options.parseCurrentProcessCommandLine())
    {
        CliOutput output(CliOutputFormat::Text);
        output.error(options.error);
        return 2;
    }
    if(options.help)
    {
        CliOutput output(options.format, options.jsonlFile);
        output.log(CliOptions::helpText());
        output.flush();
        return 0;
    }
    CliOutput output(options.format, options.jsonlFile);
    if(!output.isReady())
    {
        output.error("unable to open --jsonl-file");
        output.flush();
        return static_cast<int>(CliExitCode::InternalError);
    }
    cliOutput = &output;
    cliExitPolicy = options.exitPolicy;
    cliNoInitialBreak = options.noInitialBreak;
    cliLifecycle.set(CliState::Starting);

    std::unique_ptr<QCoreApplication> qtApplication;
    if(options.server)
    {
        int qtArgc = 1;
        char qtArg0[] = "x64dbg-cli";
        char* qtArgv[] = { qtArg0, nullptr };
        qtApplication = std::make_unique<QCoreApplication>(qtArgc, qtArgv);
    }

    // Init debugger
    const char* errormsg = DbgInitBlocking();
    if(errormsg)
    {
        output.error(errormsg);
        cliLifecycle.set(CliState::Failed);
        setCliExitCode(CliExitCode::InitializationFailure);
        output.exit(cliExitCode.load());
        cliOutput = nullptr;
        return cliExitCode.load();
    }
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);

    cliLifecycle.set(CliState::Initialized);
    output.state(CliLifecycle::toString(cliLifecycle.state()));
    std::unique_ptr<AgentServer> agentServer;
    if(options.server)
    {
        agentServer = std::make_unique<AgentServer>(!options.serverCertificate.empty());
        activeAgentServer = agentServer.get();
        agentServer->setResourceLimits(options.serverMaxClients, options.serverMaxQueuedBytes);
        agentServer->setRequestRateLimit(options.serverMaxRequestsPerSecond);
        agentServer->setAuditFile(options.serverAuditFile);
        agentServer->setAuditMaxBytes(options.serverAuditMaxBytes);
        agentServer->setStateProvider([]()
        {
            return std::string(CliLifecycle::toString(cliLifecycle.state()));
        });
        agentServer->setPluginCommandValidator([](int pluginHandle, const std::string& command)
        {
            return DbgPluginCommandExists(pluginHandle, command.c_str());
        });
        agentServer->setInspectionHandler([](const std::string& method, const QJsonObject& params, std::string& result, std::string& error)
        {
            if(method == "process.info")
            {
                if(!DbgIsDebugging())
                {
                    error = "process information is unavailable until a debuggee is active";
                    return false;
                }
                const auto pid = DbgGetProcessId();
                const auto tid = DbgGetThreadId();
                QJsonObject info;
                info[QStringLiteral("pid")] = static_cast<qint64>(pid);
                info[QStringLiteral("thread_id")] = static_cast<qint64>(tid);
                info[QStringLiteral("peb")] = QString::fromStdString(agentHex(DbgGetPebAddress(pid)));
                info[QStringLiteral("debug_engine")] = static_cast<int>(DbgGetDebugEngine());
                info[QStringLiteral("architecture")] = sizeof(void*) == 8 ? QStringLiteral("x64") : QStringLiteral("x86");
                info[QStringLiteral("state")] = QString::fromUtf8(CliLifecycle::toString(cliLifecycle.state()));
                info[QStringLiteral("identity")] = QString::fromStdString(agentProcessIdentityForPid(pid));
                info[QStringLiteral("image")] = QString::fromStdString(agentProcessImagePath(pid));
                info[QStringLiteral("parent_pid")] = static_cast<qint64>(agentParentProcessId(pid));
                DWORD sessionId = 0;
                if(ProcessIdToSessionId(pid, &sessionId))
                    info[QStringLiteral("session_id")] = static_cast<qint64>(sessionId);
                HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if(process != nullptr)
                {
                    BOOL wow64 = FALSE;
                    if(IsWow64Process(process, &wow64))
                        info[QStringLiteral("wow64")] = wow64 != FALSE;
                    CloseHandle(process);
                }
                result = QJsonDocument(info).toJson(QJsonDocument::Compact).toStdString();
                return true;
            }
            if(method == "process.children")
            {
                if(!DbgIsDebugging())
                {
                    error = "child process information is unavailable until a debuggee is active";
                    return false;
                }
                const auto parentPid = DbgGetProcessId();
                const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                if(snapshot == INVALID_HANDLE_VALUE)
                {
                    error = "failed to enumerate processes";
                    return false;
                }
                PROCESSENTRY32W entry{};
                entry.dwSize = sizeof(entry);
                QJsonArray children;
                if(Process32FirstW(snapshot, &entry))
                {
                    do
                    {
                        if(entry.th32ParentProcessID != parentPid || entry.th32ProcessID == parentPid)
                            continue;
                        QJsonObject child;
                        child[QStringLiteral("pid")] = static_cast<qint64>(entry.th32ProcessID);
                        child[QStringLiteral("parent_pid")] = static_cast<qint64>(entry.th32ParentProcessID);
                        child[QStringLiteral("thread_count")] = static_cast<qint64>(entry.cntThreads);
                        child[QStringLiteral("exe_name")] = QString::fromWCharArray(entry.szExeFile);
                        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
                        if(process != nullptr)
                        {
                            wchar_t imagePath[32768] = {};
                            DWORD imagePathLength = static_cast<DWORD>(_countof(imagePath));
                            if(QueryFullProcessImageNameW(process, 0, imagePath, &imagePathLength))
                                child[QStringLiteral("image")] = QString::fromWCharArray(imagePath, imagePathLength);
                            CloseHandle(process);
                        }
                        children.append(child);
                    }
                    while(Process32NextW(snapshot, &entry));
                }
                CloseHandle(snapshot);
                QJsonObject output;
                output[QStringLiteral("parent_pid")] = static_cast<qint64>(parentPid);
                output[QStringLiteral("children")] = children;
                output[QStringLiteral("count")] = children.size();
                result = QJsonDocument(output).toJson(QJsonDocument::Compact).toStdString();
                return true;
            }
            if(method == "script.status")
            {
                char* status = nullptr;
                if(!DbgGetScriptStatus(&status) || status == nullptr)
                {
                    error = "script status is unavailable";
                    return false;
                }
                result.assign(status);
                BridgeFree(status);
                return true;
            }
            if(method == "plugin.list" || method == "plugin.capabilities")
            {
                char* plugins = nullptr;
                if(!DbgGetPluginList(&plugins) || plugins == nullptr)
                {
                    error = "plugin list is unavailable";
                    return false;
                }
                result.assign(plugins);
                BridgeFree(plugins);
                return true;
            }
            if(method == "debug.context")
            {
                if(!DbgIsDebugging())
                {
                    error = "debug context is unavailable until a debuggee is active";
                    return false;
                }
                REGDUMP_AVX512 registers{};
                if(!DbgGetRegDumpEx(&registers, sizeof(registers)))
                {
                    error = "debug context is available only while paused";
                    return false;
                }
                if(params.contains(QStringLiteral("include_simd")) && !params.value(QStringLiteral("include_simd")).isBool())
                {
                    error = "include_simd must be a boolean";
                    return false;
                }
                if(params.contains(QStringLiteral("include_debug")) && !params.value(QStringLiteral("include_debug")).isBool())
                {
                    error = "include_debug must be a boolean";
                    return false;
                }
                const auto includeSimd = params.value(QStringLiteral("include_simd")).toBool(false);
                const auto includeDebug = params.value(QStringLiteral("include_debug")).toBool(false);
                result = std::string("{\"stop_id\":") + std::to_string(agentStopSequence.load())
                    + ",\"pid\":" + std::to_string(DbgGetProcessId())
                    + ",\"thread_id\":" + std::to_string(DbgGetThreadId())
                    + ",\"registers\":" + agentRegisterSnapshotJson(registers);
                if(includeSimd)
                    result += ",\"simd\":" + agentSimdSnapshotJson(registers);
                if(includeDebug)
                    result += ",\"debug\":" + agentDebugContextJson(registers);
                result += "}";
                return true;
            }
            if(method == "registers.read")
            {
                REGDUMP_AVX512 registers{};
                if(!DbgGetRegDumpEx(&registers, sizeof(registers)))
                {
                    error = "registers are unavailable unless the debuggee is paused";
                    return false;
                }
                if(params.contains(QStringLiteral("include_simd")) && !params.value(QStringLiteral("include_simd")).isBool())
                {
                    error = "include_simd must be a boolean";
                    return false;
                }
                if(params.contains(QStringLiteral("include_debug")) && !params.value(QStringLiteral("include_debug")).isBool())
                {
                    error = "include_debug must be a boolean";
                    return false;
                }
                const auto includeSimd = params.value(QStringLiteral("include_simd")).toBool(false);
                const auto includeDebug = params.value(QStringLiteral("include_debug")).toBool(false);
                const auto& context = registers.regcontext;
                std::ostringstream json;
                json << "{\"cax\":\"" << agentHex(context.cax)
                     << "\",\"ccx\":\"" << agentHex(context.ccx)
                     << "\",\"cdx\":\"" << agentHex(context.cdx)
                     << "\",\"cbx\":\"" << agentHex(context.cbx)
                     << "\",\"csp\":\"" << agentHex(context.csp)
                     << "\",\"cbp\":\"" << agentHex(context.cbp)
                     << "\",\"csi\":\"" << agentHex(context.csi)
                     << "\",\"cdi\":\"" << agentHex(context.cdi)
#ifdef _WIN64
                     << "\",\"r8\":\"" << agentHex(context.r8)
                     << "\",\"r9\":\"" << agentHex(context.r9)
                     << "\",\"r10\":\"" << agentHex(context.r10)
                     << "\",\"r11\":\"" << agentHex(context.r11)
                     << "\",\"r12\":\"" << agentHex(context.r12)
                     << "\",\"r13\":\"" << agentHex(context.r13)
                     << "\",\"r14\":\"" << agentHex(context.r14)
                     << "\",\"r15\":\"" << agentHex(context.r15)
#endif
                     << "\",\"cip\":\"" << agentHex(context.cip)
                     << "\",\"eflags\":\"" << agentHex(context.eflags) << "\"";
                if(includeSimd)
                    json << ",\"simd\":" << agentSimdSnapshotJson(registers);
                if(includeDebug)
                    json << ",\"debug\":" << agentDebugContextJson(registers);
                json << "}";
                result = json.str();
                return true;
            }
            if(method == "registers.write")
            {
                if(!params.value(QStringLiteral("confirm")).isBool()
                    || !params.value(QStringLiteral("confirm")).toBool())
                {
                    error = "registers.write requires confirm=true";
                    return false;
                }
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "register writes are available only while the debuggee is paused";
                    return false;
                }
                const auto values = params.value(QStringLiteral("registers"));
                if(params.contains(QStringLiteral("registers")) && !values.isObject())
                {
                    error = "registers must be an object";
                    return false;
                }
                const auto simdValues = params.value(QStringLiteral("simd"));
                if(params.contains(QStringLiteral("simd")) && !simdValues.isObject())
                {
                    error = "simd must be an object";
                    return false;
                }
                const auto expectedValues = params.value(QStringLiteral("expected_registers"));
                if(params.contains(QStringLiteral("expected_registers")) && !expectedValues.isObject())
                {
                    error = "expected_registers must be an object";
                    return false;
                }
                const auto generalValues = values.toObject();
                const auto vectorValues = simdValues.toObject();
                if(generalValues.isEmpty() && vectorValues.isEmpty())
                {
                    error = "registers or simd must contain at least one entry";
                    return false;
                }
                if(generalValues.size() + vectorValues.size() > 32)
                {
                    error = "registers and simd must contain at most 32 entries in total";
                    return false;
                }
                static const QSet<QString> writableRegisters = {
                    QStringLiteral("cax"), QStringLiteral("ccx"), QStringLiteral("cdx"), QStringLiteral("cbx"),
                    QStringLiteral("csp"), QStringLiteral("cbp"), QStringLiteral("csi"), QStringLiteral("cdi"),
                    QStringLiteral("cip"), QStringLiteral("eflags"), QStringLiteral("rflags"),
                    QStringLiteral("rax"), QStringLiteral("rbx"), QStringLiteral("rcx"), QStringLiteral("rdx"),
                    QStringLiteral("rsi"), QStringLiteral("rdi"), QStringLiteral("rsp"), QStringLiteral("rbp"),
                    QStringLiteral("rip"), QStringLiteral("r8"), QStringLiteral("r9"), QStringLiteral("r10"),
                    QStringLiteral("r11"), QStringLiteral("r12"), QStringLiteral("r13"), QStringLiteral("r14"),
                    QStringLiteral("r15"), QStringLiteral("eax"), QStringLiteral("ebx"), QStringLiteral("ecx"),
                    QStringLiteral("edx"), QStringLiteral("esi"), QStringLiteral("edi"), QStringLiteral("esp"),
                    QStringLiteral("ebp"), QStringLiteral("eip")
                };
                struct RegisterWrite
                {
                    QString name;
                    duint value;
                };
                struct SimdWrite
                {
                    QString name;
                    std::vector<unsigned char> data;
                };
                std::vector<RegisterWrite> writes;
                writes.reserve(generalValues.size());
                for(auto it = generalValues.constBegin(); it != generalValues.constEnd(); ++it)
                {
                    const auto name = it.key().toLower();
                    if(!writableRegisters.contains(name))
                    {
                        error = "unsupported writable register: " + name.toStdString();
                        return false;
                    }
                    QString valueText;
                    if(it.value().isString())
                        valueText = it.value().toString();
                    else if(it.value().isDouble())
                        valueText = QString::number(it.value().toVariant().toLongLong());
                    else
                    {
                        error = "register values must be strings or numbers";
                        return false;
                    }
                    const auto expression = valueText.toStdString();
                    if(expression.empty() || !DbgIsValidExpression(expression.c_str()))
                    {
                        error = "invalid value for register: " + name.toStdString();
                        return false;
                    }
                    const auto value = DbgValFromString(expression.c_str());
                    const auto expected = expectedValues.toObject().value(name);
                    if(!expected.isUndefined())
                    {
                        QString expectedText;
                        if(expected.isString())
                            expectedText = expected.toString();
                        else if(expected.isDouble())
                            expectedText = QString::number(expected.toVariant().toLongLong());
                        else
                        {
                            error = "expected register values must be strings or numbers";
                            return false;
                        }
                        const auto expectedExpression = expectedText.toStdString();
                        if(expectedExpression.empty() || !DbgIsValidExpression(expectedExpression.c_str()))
                        {
                            error = "invalid expected value for register: " + name.toStdString();
                            return false;
                        }
                        if(DbgValFromString(name.toStdString().c_str())
                            != DbgValFromString(expectedExpression.c_str()))
                        {
                            error = "register write precondition failed: expected_registers does not match current value for "
                                + name.toStdString();
                            return false;
                        }
                    }
                    writes.push_back({name, value});
                }
                std::vector<SimdWrite> simdWrites;
                simdWrites.reserve(vectorValues.size());
                for(auto it = vectorValues.constBegin(); it != vectorValues.constEnd(); ++it)
                {
                    const auto name = it.key().toLower();
                    const auto isZmm = name.startsWith(QStringLiteral("zmm"));
                    const auto isYmm = name.startsWith(QStringLiteral("ymm"));
                    const auto isXmm = name.startsWith(QStringLiteral("xmm"));
                    const auto isK = name.startsWith(QStringLiteral("k"));
                    bool ok = false;
                    const auto indexText = (isZmm || isYmm || isXmm) ? name.mid(3) : isK ? name.mid(1) : QString();
                    const auto index = indexText.toInt(&ok);
#ifdef _WIN64
                    const auto maxZmm = 32;
                    const auto maxYmm = 16;
                    const auto maxXmm = 16;
#else
                    const auto maxZmm = 8;
                    const auto maxYmm = 8;
                    const auto maxXmm = 8;
#endif
                    const auto maxIndex = isZmm ? maxZmm : isYmm ? maxYmm : isXmm ? maxXmm : 8;
                    if((!isZmm && !isYmm && !isXmm && !isK) || !ok || index < 0 || index >= maxIndex)
                    {
                        error = "unsupported SIMD register: " + name.toStdString();
                        return false;
                    }
                    if(!it.value().isString())
                    {
                        error = "SIMD register values must be hexadecimal strings: " + name.toStdString();
                        return false;
                    }
                    std::vector<unsigned char> data;
                    if(!agentDecodeCompressedHex(it.value().toString(), data))
                    {
                        error = "invalid hexadecimal data for SIMD register: " + name.toStdString();
                        return false;
                    }
                    const auto expectedSize = isZmm ? size_t(64) : isYmm ? size_t(32) : isXmm ? size_t(16) : size_t(8);
                    if(data.size() != expectedSize)
                    {
                        error = "SIMD register has invalid width: " + name.toStdString();
                        return false;
                    }
                    simdWrites.push_back({name, std::move(data)});
                }
                std::ostringstream json;
                json << "{\"updated\":[";
                for(size_t index = 0; index < writes.size(); ++index)
                {
                    if(index)
                        json << ',';
                    const auto registerName = writes[index].name.toStdString();
                    const auto oldValue = DbgValFromString(registerName.c_str());
                    if(!DbgValSetScalar(registerName.c_str(), writes[index].value))
                    {
                        error = "failed to write register: " + writes[index].name.toStdString();
                        return false;
                    }
                    json << "{\"register\":\"" << agentJsonEscape(writes[index].name.toStdString())
                         << "\",\"old_value\":\"" << agentHex(oldValue)
                         << "\",\"value\":\"" << agentHex(writes[index].value) << "\"}";
                }
                for(size_t index = 0; index < simdWrites.size(); ++index)
                {
                    if(index || !writes.empty())
                        json << ',';
                    const auto& write = simdWrites[index];
                    const auto target = std::string("_") + write.name.toUpper().toStdString();
                    if(!DbgValSetBuffer(target.c_str(), write.data.data(), write.data.size()))
                    {
                        error = "failed to write SIMD register: " + write.name.toStdString();
                        return false;
                    }
                    json << "{\"register\":\"" << agentJsonEscape(write.name.toStdString())
                         << "\",\"data_hex\":\"" << agentRawHex(write.data.data(), write.data.size()) << "\"}";
                }
                json << "],\"count\":" << (writes.size() + simdWrites.size());
                if(!simdWrites.empty())
                    json << ",\"simd_count\":" << simdWrites.size();
                json << '}';
                result = json.str();
                return true;
            }
            if(method == "memory.search")
            {
                if(!DbgIsDebugging())
                {
                    error = "memory search is unavailable until a debuggee is active";
                    return false;
                }
                const auto patternText = params.value(QStringLiteral("pattern")).toString().toStdString();
                std::vector<int> pattern;
                if(!agentParsePattern(patternText, pattern))
                {
                    error = "pattern must be hexadecimal byte pairs with ?? wildcards";
                    return false;
                }
                auto resultOffset = 0;
                auto resultLimit = 100;
                if(params.contains(QStringLiteral("max_results")))
                {
                    const auto value = params.value(QStringLiteral("max_results"));
                    bool ok = value.isDouble();
                    resultLimit = ok ? value.toInt() : value.toString().toInt(&ok);
                    if(!ok || resultLimit < 1 || resultLimit > 10000)
                    {
                        error = "max_results must be between 1 and 10000";
                        return false;
                    }
                }
                if(params.contains(QStringLiteral("offset")))
                {
                    const auto value = params.value(QStringLiteral("offset"));
                    bool ok = value.isDouble();
                    resultOffset = ok ? value.toInt() : value.toString().toInt(&ok);
                    if(!ok || resultOffset < 0 || resultOffset > 1000000)
                    {
                        error = "offset must be between 0 and 1000000";
                        return false;
                    }
                }
                if(params.contains(QStringLiteral("limit")))
                {
                    const auto value = params.value(QStringLiteral("limit"));
                    bool ok = value.isDouble();
                    resultLimit = ok ? value.toInt() : value.toString().toInt(&ok);
                    if(!ok || resultLimit < 1 || resultLimit > 10000)
                    {
                        error = "limit must be between 1 and 10000";
                        return false;
                    }
                }
                const auto searchLimit = resultOffset + resultLimit;
                duint rangeStart = 0;
                duint rangeEnd = (std::numeric_limits<duint>::max)();
                for(const auto& item : { std::pair<QString, duint*>{QStringLiteral("start"), &rangeStart}, std::pair<QString, duint*>{QStringLiteral("end"), &rangeEnd} })
                {
                    if(!params.contains(item.first))
                        continue;
                    const auto expression = params.value(item.first).toString().toStdString();
                    if(expression.empty() || !DbgIsValidExpression(expression.c_str()))
                    {
                        error = item.first.toStdString() + " must be a valid address expression";
                        return false;
                    }
                    *item.second = DbgValFromString(expression.c_str());
                }
                if(rangeEnd <= rangeStart)
                {
                    error = "end must be greater than start";
                    return false;
                }
                MEMMAP memoryMap{};
                if(!DbgMemMap(&memoryMap))
                {
                    error = "unable to enumerate memory map";
                    return false;
                }
                std::vector<duint> matches;
                constexpr duint chunkSize = 1024 * 1024;
                for(int pageIndex = 0; pageIndex < memoryMap.count && static_cast<int>(matches.size()) < searchLimit; ++pageIndex)
                {
                    const auto& page = memoryMap.page[pageIndex];
                    const auto& mbi = page.mbi;
                    if(mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
                        continue;
                    const auto rawBase = reinterpret_cast<duint>(mbi.BaseAddress);
                    const auto regionStart = rawBase > rangeStart ? rawBase : rangeStart;
                    const auto rawEnd = reinterpret_cast<duint>(mbi.BaseAddress) + static_cast<duint>(mbi.RegionSize);
                    const auto regionEnd = rawEnd < rangeEnd ? rawEnd : rangeEnd;
                    if(regionEnd <= regionStart || regionEnd - regionStart < pattern.size())
                        continue;
                    for(duint chunkStart = regionStart; chunkStart < regionEnd && static_cast<int>(matches.size()) < searchLimit; )
                    {
                        const auto candidateChunkEnd = chunkStart + chunkSize;
                        const auto chunkEnd = candidateChunkEnd < regionEnd ? candidateChunkEnd : regionEnd;
                        const auto isLast = chunkEnd == regionEnd;
                        const auto overlap = static_cast<duint>(pattern.size() - 1);
                        const auto readEnd = chunkEnd > regionEnd - overlap ? regionEnd : chunkEnd + overlap;
                        const auto readSize = readEnd - chunkStart;
                        std::vector<unsigned char> bytes(static_cast<size_t>(readSize));
                        if(DbgMemRead(chunkStart, bytes.data(), readSize))
                        {
                            const auto scanLimit = isLast ? readSize - pattern.size() + 1 : readSize - overlap;
                            for(duint offset = 0; offset < scanLimit && static_cast<int>(matches.size()) < searchLimit; ++offset)
                            {
                                bool found = true;
                                for(size_t patternIndex = 0; patternIndex < pattern.size(); ++patternIndex)
                                {
                                    if(pattern[patternIndex] >= 0 && bytes[static_cast<size_t>(offset + patternIndex)] != static_cast<unsigned char>(pattern[patternIndex]))
                                    {
                                        found = false;
                                        break;
                                    }
                                }
                                if(found)
                                    matches.push_back(chunkStart + offset);
                            }
                        }
                        if(chunkEnd <= chunkStart)
                            break;
                        chunkStart = chunkEnd;
                    }
                }
                if(memoryMap.page)
                    BridgeFree(memoryMap.page);
                std::ostringstream json;
                json << "{\"pattern\":\"" << agentJsonEscape(patternText) << "\",\"matches\":[";
                const auto returnedEnd = (std::min)(static_cast<int>(matches.size()), resultOffset + resultLimit);
                for(int i = resultOffset; i < returnedEnd; ++i)
                {
                    if(i > resultOffset)
                        json << ',';
                    json << "\"" << agentHex(matches[i]) << "\"";
                }
                json << "],\"truncated\":" << (static_cast<int>(matches.size()) >= searchLimit ? "true" : "false")
                     << ",\"offset\":" << resultOffset
                     << ",\"limit\":" << resultLimit
                     << ",\"next_offset\":";
                if(static_cast<int>(matches.size()) >= searchLimit)
                    json << returnedEnd;
                else
                    json << "null";
                json << "}";
                result = json.str();
                return true;
            }
            if(method == "breakpoint.list")
            {
                BPMAP breakpoints{};
                DbgGetBpList(bp_none, &breakpoints);
                std::ostringstream json;
                json << "{\"breakpoints\":[";
                for(int i = 0; i < breakpoints.count; ++i)
                {
                    if(i)
                        json << ',';
                    const auto& breakpoint = breakpoints.bp[i];
                    json << "{\"type\":" << static_cast<int>(breakpoint.type)
                         << ",\"address\":\"" << agentHex(breakpoint.addr)
                         << "\",\"type_ex\":" << static_cast<int>(breakpoint.typeEx)
                         << ",\"enabled\":" << (breakpoint.enabled ? "true" : "false")
                         << ",\"active\":" << (breakpoint.active ? "true" : "false")
                         << ",\"singleshoot\":" << (breakpoint.singleshoot ? "true" : "false")
                         << ",\"fast_resume\":" << (breakpoint.fastResume ? "true" : "false")
                         << ",\"silent\":" << (breakpoint.silent ? "true" : "false")
                         << ",\"hit_count\":" << breakpoint.hitCount
                         << ",\"slot\":" << breakpoint.slot
                         << ",\"hardware_size\":" << static_cast<int>(breakpoint.hwSize)
                         << ",\"memory_size\":" << breakpoint.memSize
                         << ",\"name\":\"" << agentJsonEscape(breakpoint.name)
                         << "\",\"module\":\"" << agentJsonEscape(breakpoint.mod)
                         << "\",\"condition\":\"" << agentJsonEscape(breakpoint.breakCondition)
                         << "\",\"log_text\":\"" << agentJsonEscape(breakpoint.logText)
                         << "\",\"log_condition\":\"" << agentJsonEscape(breakpoint.logCondition)
                         << "\",\"command\":\"" << agentJsonEscape(breakpoint.commandText)
                         << "\",\"command_condition\":\"" << agentJsonEscape(breakpoint.commandCondition) << "\"}";
                }
                json << "]}";
                if(breakpoints.bp)
                    BridgeFree(breakpoints.bp);
                result = json.str();
                return true;
            }
            if(method == "symbols.lookup")
            {
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                if(addressText.empty() || !DbgIsValidExpression(addressText.c_str()))
                {
                    error = "valid address expression is required";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                SYMBOLINFO symbol{};
                const auto found = DbgGetSymbolInfoAt(address, &symbol);
                std::ostringstream json;
                json << "{\"address\":\"" << agentHex(address) << "\",\"found\":" << (found ? "true" : "false")
                     << ",\"symbol_status\":\"" << agentSymbolStatusName(address) << "\""
                     << ",\"source\":" << agentSourceLocationJson(address);
                if(found)
                {
                    json << ",\"symbol_address\":\"" << agentHex(symbol.addr)
                         << "\",\"type\":" << static_cast<int>(symbol.type)
                         << ",\"ordinal\":" << symbol.ordinal
                         << ",\"decorated\":\"" << agentJsonEscape(symbol.decoratedSymbol ? symbol.decoratedSymbol : "")
                         << "\",\"undecorated\":\"" << agentJsonEscape(symbol.undecoratedSymbol ? symbol.undecoratedSymbol : "") << "\"";
                    if(symbol.freeDecorated && symbol.decoratedSymbol)
                        BridgeFree(symbol.decoratedSymbol);
                    if(symbol.freeUndecorated && symbol.undecoratedSymbol)
                        BridgeFree(symbol.undecoratedSymbol);
                }
                json << '}';
                result = json.str();
                return true;
            }
            if(method == "symbols.source_lookup")
            {
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                if(addressText.empty() || !DbgIsValidExpression(addressText.c_str()))
                {
                    error = "valid address expression is required";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                char sourceFile[MAX_STRING_SIZE] = "";
                int sourceLine = 0;
                const auto found = DbgFunctions() && DbgFunctions()->GetSourceFromAddr
                    && DbgFunctions()->GetSourceFromAddr(address, sourceFile, &sourceLine);
                std::ostringstream json;
                json << "{\"address\":\"" << agentHex(address) << "\",\"found\":" << (found ? "true" : "false");
                if(found)
                    json << ",\"source_file\":\"" << agentJsonEscape(sourceFile)
                         << "\",\"source_line\":" << sourceLine;
                json << '}';
                result = json.str();
                return true;
            }
            if(method == "symbols.source_lookup_many")
            {
                const auto addresses = params.value(QStringLiteral("addresses"));
                if(!addresses.isArray() || addresses.toArray().isEmpty() || addresses.toArray().size() > 1024)
                {
                    error = "addresses must contain 1 to 1024 address expressions";
                    return false;
                }
                std::ostringstream json;
                json << "{\"results\":[";
                const auto values = addresses.toArray();
                for(int i = 0; i < values.size(); ++i)
                {
                    const auto expression = values[i].toString().toStdString();
                    if(expression.empty() || !DbgIsValidExpression(expression.c_str()))
                    {
                        error = "addresses must contain valid address expressions";
                        return false;
                    }
                    if(i)
                        json << ',';
                    json << agentSourceLocationJson(DbgValFromString(expression.c_str()));
                }
                json << "],\"count\":" << values.size() << '}';
                result = json.str();
                return true;
            }
            if(method == "symbols.source_address")
            {
                const auto sourceFile = params.value(QStringLiteral("source_file")).toString().toStdString();
                const auto moduleText = params.value(QStringLiteral("module")).toString().toStdString();
                bool lineOk = false;
                const auto sourceLine = params.value(QStringLiteral("source_line")).toVariant().toInt(&lineOk);
                if(sourceFile.empty() || moduleText.empty() || !lineOk || sourceLine <= 0)
                {
                    error = "source_file, module expression/name and positive source_line are required";
                    return false;
                }
                duint module = 0;
                if(DbgIsValidExpression(moduleText.c_str()))
                    module = DbgValFromString(moduleText.c_str());
                if(module == 0)
                {
                    MEMMAP map{};
                    if(DbgMemMap(&map))
                    {
                        const auto requestedModule = QString::fromStdString(moduleText);
                        for(int i = 0; i < map.count && module == 0; ++i)
                        {
                            const auto name = QString::fromUtf8(map.page[i].info);
                            const auto separator = name.lastIndexOf(QChar('\\'));
                            const auto basename = separator >= 0 ? name.mid(separator + 1) : name;
                            if(name.compare(requestedModule, Qt::CaseInsensitive) == 0
                                || basename.compare(requestedModule, Qt::CaseInsensitive) == 0)
                                module = reinterpret_cast<duint>(map.page[i].mbi.AllocationBase);
                        }
                        if(map.page)
                            BridgeFree(map.page);
                    }
                }
                if(module == 0)
                {
                    error = "module expression/name could not be resolved";
                    return false;
                }
                const auto address = DbgFunctions() && DbgFunctions()->GetAddrFromLineEx
                    ? DbgFunctions()->GetAddrFromLineEx(module, sourceFile.c_str(), sourceLine) : 0;
                std::ostringstream json;
                json << "{\"module\":\"" << agentHex(module)
                     << "\",\"source_file\":\"" << agentJsonEscape(sourceFile)
                     << "\",\"source_line\":" << sourceLine
                     << ",\"found\":" << (address != 0 ? "true" : "false")
                     << ",\"symbol_status\":\"" << agentSymbolStatusName(module) << "\"";
                if(address != 0)
                    json << ",\"address\":\"" << agentHex(address) << "\"";
                json << '}';
                result = json.str();
                return true;
            }
            if(method == "memory.read")
            {
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "memory read is available only while the debuggee is paused";
                    return false;
                }
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                const auto size = params.value(QStringLiteral("size")).toInt();
                if(addressText.empty() || size <= 0 || size > 1024 * 1024)
                {
                    error = "address is required and size must be between 1 and 1048576";
                    return false;
                }
                if(!DbgIsValidExpression(addressText.c_str()))
                {
                    error = "invalid address expression";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                std::vector<unsigned char> bytes(static_cast<size_t>(size));
                if(!DbgMemRead(address, bytes.data(), static_cast<duint>(bytes.size())))
                {
                    error = "memory read failed";
                    return false;
                }
                result = std::string("{\"address\":\"") + agentHex(address) + "\",\"size\":" + std::to_string(bytes.size()) + ",\"data_hex\":\"" + agentBytes(bytes) + "\"}";
                return true;
            }
            if(method == "memory.hash")
            {
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "memory hash is available only while the debuggee is paused";
                    return false;
                }
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                const auto size = params.value(QStringLiteral("size")).toVariant().toLongLong();
                if(addressText.empty() || size < 1 || size > 64LL * 1024 * 1024 || !DbgIsValidExpression(addressText.c_str()))
                {
                    error = "address must be valid and size must be between 1 and 67108864";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                std::vector<unsigned char> bytes(static_cast<size_t>(size));
                if(!DbgMemRead(address, bytes.data(), static_cast<duint>(bytes.size())))
                {
                    error = "memory hash read failed";
                    return false;
                }
                const auto hash = QCryptographicHash::hash(
                    QByteArray(reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size())),
                    QCryptographicHash::Sha256).toHex().toStdString();
                result = std::string("{\"address\":\"") + agentHex(address)
                    + "\",\"size\":" + std::to_string(bytes.size())
                    + ",\"algorithm\":\"sha256\",\"hash\":\"" + hash + "\"}";
                return true;
            }
            if(method == "memory.pointer_chain")
            {
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "pointer chain is available only while the debuggee is paused";
                    return false;
                }
                const auto baseText = params.value(QStringLiteral("base")).toString().toStdString();
                const auto offsets = params.value(QStringLiteral("offsets"));
                if(baseText.empty() || !DbgIsValidExpression(baseText.c_str()) || !offsets.isArray()
                    || offsets.toArray().isEmpty() || offsets.toArray().size() > 64)
                {
                    error = "base must be a valid expression and offsets must contain 1 to 64 values";
                    return false;
                }
                std::vector<qint64> parsedOffsets;
                for(const auto& item : offsets.toArray())
                {
                    bool ok = item.isDouble();
                    qint64 offset = ok ? item.toVariant().toLongLong() : 0;
                    if(item.isString())
                        offset = item.toString().toLongLong(&ok, 0);
                    if(!ok)
                    {
                        error = "every pointer-chain offset must be an integer";
                        return false;
                    }
                    parsedOffsets.push_back(offset);
                }
                duint current = DbgValFromString(baseText.c_str());
                std::ostringstream json;
                json << "{\"base\":\"" << agentHex(current)
                     << "\",\"pointer_size\":" << sizeof(duint) << ",\"steps\":[";
                for(size_t i = 0; i < parsedOffsets.size(); ++i)
                {
                    duint value = 0;
                    if(!DbgMemRead(current, &value, sizeof(value)))
                    {
                        error = "pointer chain dereference failed";
                        return false;
                    }
                    const auto offset = parsedOffsets[i];
                    const auto next = offset >= 0
                        ? value + static_cast<duint>(offset)
                        : value - static_cast<duint>(-(offset + 1)) - static_cast<duint>(1);
                    if(i)
                        json << ',';
                    json << "{\"index\":" << i
                         << ",\"read_address\":\"" << agentHex(current)
                         << "\",\"value\":\"" << agentHex(value)
                         << "\",\"offset\":" << offset
                         << ",\"next_address\":\"" << agentHex(next) << "\"}";
                    current = next;
                }
                json << "],\"final_address\":\"" << agentHex(current) << "\"}";
                result = json.str();
                return true;
            }
            if(method == "memory.write")
            {
                if(!params.value(QStringLiteral("confirm")).isBool() || !params.value(QStringLiteral("confirm")).toBool())
                {
                    error = "memory.write requires confirm=true";
                    return false;
                }
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "memory write is available only while the debuggee is paused";
                    return false;
                }
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                const auto dataText = params.value(QStringLiteral("data_hex")).toString().toStdString();
                const auto hasExpected = params.contains(QStringLiteral("expected_data_hex"));
                const auto expectedText = params.value(QStringLiteral("expected_data_hex")).toString().toStdString();
                std::vector<unsigned char> bytes;
                std::vector<unsigned char> expectedBytes;
                if(addressText.empty() || dataText.size() > 2 * 1024 * 1024 || !agentHexDecode(dataText, bytes)
                    || (hasExpected && (expectedText.empty() || !agentHexDecode(expectedText, expectedBytes))))
                {
                    error = "address and a non-empty even-length data_hex (up to 1 MiB) are required; expected_data_hex must be valid hex when provided";
                    return false;
                }
                if(hasExpected && expectedBytes.size() != bytes.size())
                {
                    error = "expected_data_hex must have the same size as data_hex";
                    return false;
                }
                if(!DbgIsValidExpression(addressText.c_str()))
                {
                    error = "invalid address expression";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                std::vector<unsigned char> oldBytes(bytes.size());
                if(!DbgMemRead(address, oldBytes.data(), static_cast<duint>(oldBytes.size())))
                {
                    error = "unable to read original bytes before memory write";
                    return false;
                }
                if(hasExpected && oldBytes != expectedBytes)
                {
                    error = "memory write precondition failed: expected_data_hex does not match current bytes";
                    return false;
                }
                if(!DbgMemWrite(address, bytes.data(), static_cast<duint>(bytes.size())))
                {
                    error = "memory write failed";
                    return false;
                }
                result = std::string("{\"address\":\"") + agentHex(address)
                    + "\",\"size\":" + std::to_string(bytes.size())
                    + ",\"old_data_hex\":\"" + agentBytes(oldBytes)
                    + "\",\"new_data_hex\":\"" + agentBytes(bytes) + "\"}";
                return true;
            }
            if(method == "memory.protect")
            {
                if(!params.value(QStringLiteral("confirm")).isBool()
                    || !params.value(QStringLiteral("confirm")).toBool())
                {
                    error = "memory.protect requires confirm=true";
                    return false;
                }
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "memory.protect is available only while the debuggee is paused";
                    return false;
                }
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                const auto rights = params.value(QStringLiteral("rights")).toString().toStdString();
                const auto hasExpected = params.contains(QStringLiteral("expected_rights"));
                const auto expectedRights = params.value(QStringLiteral("expected_rights")).toString().toStdString();
                if(addressText.empty() || rights.empty() || rights.size() > 64
                    || (hasExpected && (expectedRights.empty() || expectedRights.size() > 64)))
                {
                    error = "address and a non-empty rights string are required; expected_rights must be non-empty when provided";
                    return false;
                }
                if(!DbgIsValidExpression(addressText.c_str()))
                {
                    error = "invalid address expression";
                    return false;
                }
                if(!DbgFunctions() || !DbgFunctions()->GetPageRights || !DbgFunctions()->SetPageRights)
                {
                    error = "page rights API is unavailable";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                char oldRights[RIGHTS_STRING_SIZE] = {};
                if(!DbgFunctions()->GetPageRights(address, oldRights))
                {
                    error = "unable to read current page rights";
                    return false;
                }
                if(hasExpected && expectedRights != oldRights)
                {
                    error = "memory protection precondition failed: expected_rights does not match current rights";
                    return false;
                }
                auto canonicalToName = [](const std::string& value)
                {
                    if(value.size() != 5 || (value[4] != '-' && value[4] != 'G' && value[4] != 'g'))
                        return value;
                    const auto base = value.substr(0, 4);
                    std::string name;
                    if(base == "----") name = "NoAccess";
                    else if(base == "-R--") name = "ReadOnly";
                    else if(base == "-RW-") name = "ReadWrite";
                    else if(base == "-RWC") name = "WriteCopy";
                    else if(base == "E---") name = "Execute";
                    else if(base == "ER--") name = "ExecuteRead";
                    else if(base == "ERW-") name = "ExecuteReadWrite";
                    else if(base == "ERWC") name = "ExecuteWriteCopy";
                    else return value;
                    if(value[4] == 'G' || value[4] == 'g')
                        name.insert(name.begin(), 'G');
                    return name;
                };
                const auto setRights = canonicalToName(rights);
                if(!DbgFunctions()->SetPageRights(address, setRights.c_str()))
                {
                    error = "unable to set page rights";
                    return false;
                }
                char newRights[RIGHTS_STRING_SIZE] = {};
                if(!DbgFunctions()->GetPageRights(address, newRights))
                {
                    error = "page rights changed but the new rights could not be read";
                    return false;
                }
                result = std::string("{\"address\":\"") + agentHex(address)
                    + "\",\"old_rights\":\"" + agentJsonEscape(oldRights)
                    + "\",\"new_rights\":\"" + agentJsonEscape(newRights) + "\"}";
                return true;
            }
            if(method == "memory.find_pointers")
            {
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "pointer search is available only while the debuggee is paused";
                    return false;
                }
                const auto targetText = params.value(QStringLiteral("target")).toString().toStdString();
                if(targetText.empty() || !DbgIsValidExpression(targetText.c_str()))
                {
                    error = "target must be a valid address expression";
                    return false;
                }
                const auto target = DbgValFromString(targetText.c_str());
                auto maxResults = params.value(QStringLiteral("max_results")).toInt(1000);
                auto maxScanBytes = params.contains(QStringLiteral("max_scan_bytes"))
                    ? params.value(QStringLiteral("max_scan_bytes")).toVariant().toLongLong()
                    : 64LL * 1024 * 1024;
                auto alignment = params.value(QStringLiteral("alignment")).toInt(static_cast<int>(sizeof(duint)));
                if(maxResults < 1 || maxResults > 10000 || maxScanBytes < static_cast<qint64>(sizeof(duint))
                    || maxScanBytes > 512LL * 1024 * 1024 || alignment < 1 || alignment > 16)
                {
                    error = "max_results, max_scan_bytes or alignment is out of range";
                    return false;
                }
                duint rangeStart = 0;
                duint rangeEnd = (std::numeric_limits<duint>::max)();
                for(const auto& item : { std::pair<QString, duint*>{QStringLiteral("start"), &rangeStart}, std::pair<QString, duint*>{QStringLiteral("end"), &rangeEnd} })
                {
                    if(!params.contains(item.first))
                        continue;
                    const auto expression = params.value(item.first).toString().toStdString();
                    if(expression.empty() || !DbgIsValidExpression(expression.c_str()))
                    {
                        error = item.first.toStdString() + " must be a valid address expression";
                        return false;
                    }
                    *item.second = DbgValFromString(expression.c_str());
                }
                if(rangeEnd <= rangeStart)
                {
                    error = "end must be greater than start";
                    return false;
                }
                MEMMAP memoryMap{};
                if(!DbgMemMap(&memoryMap))
                {
                    error = "unable to enumerate memory map";
                    return false;
                }
                std::vector<duint> matches;
                duint scannedBytes = 0;
                constexpr duint chunkSize = 1024 * 1024;
                for(int pageIndex = 0; pageIndex < memoryMap.count && static_cast<int>(matches.size()) < maxResults && scannedBytes < static_cast<duint>(maxScanBytes); ++pageIndex)
                {
                    const auto& page = memoryMap.page[pageIndex];
                    const auto& mbi = page.mbi;
                    if(mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
                        continue;
                    const auto rawBase = reinterpret_cast<duint>(mbi.BaseAddress);
                    const auto regionStart = rawBase > rangeStart ? rawBase : rangeStart;
                    const auto rawEnd = rawBase + static_cast<duint>(mbi.RegionSize);
                    const auto regionEnd = rawEnd < rangeEnd ? rawEnd : rangeEnd;
                    if(regionEnd <= regionStart || regionEnd - regionStart < sizeof(duint))
                        continue;
                    for(duint chunkStart = regionStart; chunkStart < regionEnd && static_cast<int>(matches.size()) < maxResults && scannedBytes < static_cast<duint>(maxScanBytes); )
                    {
                        const auto remaining = regionEnd - chunkStart;
                        const auto allowed = static_cast<duint>(maxScanBytes) - scannedBytes;
                        const auto readSize = remaining < chunkSize ? (remaining < allowed ? remaining : allowed) : (chunkSize < allowed ? chunkSize : allowed);
                        if(readSize < sizeof(duint))
                            break;
                        std::vector<unsigned char> bytes(static_cast<size_t>(readSize));
                        if(DbgMemRead(chunkStart, bytes.data(), readSize))
                        {
                            for(duint offset = 0; offset + sizeof(duint) <= readSize && static_cast<int>(matches.size()) < maxResults; offset += static_cast<duint>(alignment))
                            {
                                duint value = 0;
                                memcpy(&value, bytes.data() + offset, sizeof(value));
                                if(value == target)
                                    matches.push_back(chunkStart + offset);
                            }
                        }
                        scannedBytes += readSize;
                        chunkStart += readSize;
                    }
                }
                if(memoryMap.page)
                    BridgeFree(memoryMap.page);
                std::ostringstream json;
                json << "{\"target\":\"" << agentHex(target)
                     << "\",\"pointer_size\":" << sizeof(duint)
                     << ",\"scanned_bytes\":" << scannedBytes
                     << ",\"truncated\":" << (static_cast<int>(matches.size()) >= maxResults || scannedBytes >= static_cast<duint>(maxScanBytes) ? "true" : "false")
                     << ",\"matches\":[";
                for(size_t i = 0; i < matches.size(); ++i)
                {
                    if(i)
                        json << ',';
                    json << '\"' << agentHex(matches[i]) << '\"';
                }
                json << "]}";
                result = json.str();
                return true;
            }
            if(method == "memory.map")
            {
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                MEMMAP map{};
                if(!DbgMemMap(&map))
                {
                    error = "memory map is unavailable";
                    return false;
                }
                std::ostringstream json;
                json << "{\"count\":" << map.count << ",\"offset\":" << offset << ",\"limit\":" << limit << ",\"regions\":[";
                const auto end = map.count < offset + limit ? map.count : offset + limit;
                for(int i = offset; i < end; ++i)
                {
                    if(i)
                        json << ',';
                    const auto& page = map.page[i];
                    json << "{\"base\":\"" << agentHex(reinterpret_cast<duint>(page.mbi.BaseAddress))
                         << "\",\"size\":\"" << agentHex(static_cast<duint>(page.mbi.RegionSize))
                         << "\",\"state\":\"" << agentHex(static_cast<duint>(page.mbi.State))
                         << "\",\"protect\":\"" << agentHex(static_cast<duint>(page.mbi.Protect))
                         << "\",\"type\":\"" << agentHex(static_cast<duint>(page.mbi.Type))
                         << "\",\"info\":\"" << agentJsonEscape(page.info) << "\"}";
                }
                json << "]";
                if(end < map.count)
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << "}";
                if(map.page)
                    BridgeFree(map.page);
                result = json.str();
                return true;
            }
            if(method == "code.assemble")
            {
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "assembly is available only while the debuggee is paused";
                    return false;
                }
                if(!params.value(QStringLiteral("confirm")).isBool() || !params.value(QStringLiteral("confirm")).toBool())
                {
                    error = "code.assemble requires confirm=true";
                    return false;
                }
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                const auto instruction = params.value(QStringLiteral("instruction")).toString();
                if(addressText.empty() || !DbgIsValidExpression(addressText.c_str()))
                {
                    error = "address must be a valid expression";
                    return false;
                }
                if(instruction.trimmed().isEmpty() || instruction.size() > 512)
                {
                    error = "instruction must be non-empty and at most 512 characters";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                if(!DbgAssembleAt(address, instruction.toUtf8().constData()))
                {
                    error = "assembly failed";
                    return false;
                }
                DISASM_INSTR disassembled{};
                DbgDisasmAt(address, &disassembled);
                std::ostringstream json;
                json << "{\"address\":\"" << agentHex(address)
                     << "\",\"instruction\":\"" << agentJsonEscape(instruction.toStdString())
                     << "\",\"success\":true";
                if(disassembled.instr_size > 0)
                {
                    std::vector<unsigned char> bytes(static_cast<size_t>(disassembled.instr_size));
                    if(DbgMemRead(address, bytes.data(), static_cast<duint>(bytes.size())))
                        json << ",\"bytes\":\"" << agentBytes(bytes) << "\"";
                    json << ",\"disassembly\":\"" << agentJsonEscape(disassembled.instruction) << "\"";
                }
                json << '}';
                result = json.str();
                return true;
            }
            if(method == "search.references")
            {
                if(!DbgIsDebugging())
                {
                    error = "reference search is unavailable until a debuggee is active";
                    return false;
                }
                const auto targetText = params.value(QStringLiteral("target")).toString().toStdString();
                if(targetText.empty() || !DbgIsValidExpression(targetText.c_str()))
                {
                    error = "target must be a valid address expression";
                    return false;
                }
                const auto target = DbgValFromString(targetText.c_str());
                const auto offset = params.value(QStringLiteral("offset")).toInt(0);
                const auto limit = params.value(QStringLiteral("limit")).toInt(256);
                if(offset < 0 || limit < 1 || limit > 10000)
                {
                    error = "offset must be non-negative and limit must be between 1 and 10000";
                    return false;
                }

                XREF_INFO info{};
                const auto found = DbgXrefGet(target, &info);
                const auto total = found ? static_cast<qint64>(info.refcount) : 0;
                const auto begin = std::min<qint64>(offset, total);
                const auto end = std::min<qint64>(begin + limit, total);
                const auto typeName = [](const XREFTYPE type)
                {
                    switch(type)
                    {
                    case XREF_CALL:
                        return "call";
                    case XREF_JMP:
                        return "jump";
                    case XREF_DATA:
                        return "data";
                    default:
                        return "unknown";
                    }
                };
                std::ostringstream json;
                json << "{\"target\":\"" << agentHex(target)
                     << "\",\"total\":" << total
                     << ",\"offset\":" << offset
                     << ",\"limit\":" << limit
                     << ",\"references\":[";
                for(qint64 index = begin; index < end; ++index)
                {
                    if(index != begin)
                        json << ',';
                    const auto& reference = info.references[index];
                    json << "{\"from\":\"" << agentHex(reference.addr)
                         << "\",\"type\":" << static_cast<int>(reference.type)
                         << ",\"type_name\":\"" << typeName(reference.type) << "\"}";
                }
                json << "]";
                if(end < total)
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << '}';
                if(info.references)
                    BridgeFree(info.references);
                result = json.str();
                return true;
            }
            if(method == "code.analyze")
            {
                if(!DbgIsDebugging())
                {
                    error = "code analysis is unavailable until a debuggee is active";
                    return false;
                }
                const auto entryText = params.value(QStringLiteral("entry")).toString().toStdString();
                if(entryText.empty() || !DbgIsValidExpression(entryText.c_str()))
                {
                    error = "entry is required and must be a valid address expression";
                    return false;
                }
                const auto entry = DbgValFromString(entryText.c_str());
                duint functionStart = 0;
                duint functionEnd = 0;
                const auto hasFunction = DbgFunctionGet(entry, &functionStart, &functionEnd);
                duint argumentStart = 0;
                duint argumentEnd = 0;
                const auto hasArgument = DbgArgumentGet(entry, &argumentStart, &argumentEnd);
                const auto functionTypeName = [](FUNCTYPE type)
                {
                    switch(type)
                    {
                    case FUNC_BEGIN: return "begin";
                    case FUNC_MIDDLE: return "middle";
                    case FUNC_END: return "end";
                    case FUNC_SINGLE: return "single";
                    default: return "none";
                    }
                };
                const auto loopTypeName = [](LOOPTYPE type)
                {
                    switch(type)
                    {
                    case LOOP_BEGIN: return "begin";
                    case LOOP_MIDDLE: return "middle";
                    case LOOP_ENTRY: return "entry";
                    case LOOP_END: return "end";
                    case LOOP_SINGLE: return "single";
                    default: return "none";
                    }
                };
                const auto xrefTypeName = [](XREFTYPE type)
                {
                    switch(type)
                    {
                    case XREF_CALL: return "call";
                    case XREF_JMP: return "jump";
                    case XREF_DATA: return "data";
                    default: return "unknown";
                    }
                };
                std::ostringstream json;
                json << "{\"entry\":\"" << agentHex(entry) << "\",\"function\":{\"found\":"
                     << (hasFunction ? "true" : "false")
                     << ",\"type\":\"" << functionTypeName(DbgGetFunctionTypeAt(entry)) << "\"";
                if(hasFunction)
                    json << ",\"start\":\"" << agentHex(functionStart)
                         << "\",\"end\":\"" << agentHex(functionEnd) << "\"";
                json << "},\"argument\":{\"found\":" << (hasArgument ? "true" : "false");
                if(hasArgument)
                    json << ",\"start\":\"" << agentHex(argumentStart)
                         << "\",\"end\":\"" << agentHex(argumentEnd) << "\"";
                json << "},\"loops\":[";
                bool firstLoop = true;
                for(int depth = 0; depth < 32; ++depth)
                {
                    duint loopStart = 0;
                    duint loopEnd = 0;
                    if(!DbgLoopGet(depth, entry, &loopStart, &loopEnd))
                        continue;
                    if(!firstLoop)
                        json << ',';
                    firstLoop = false;
                    json << "{\"depth\":" << depth
                         << ",\"start\":\"" << agentHex(loopStart)
                         << "\",\"end\":\"" << agentHex(loopEnd)
                         << "\",\"type\":\"" << loopTypeName(DbgGetLoopTypeAt(entry, depth)) << "\"}";
                }
                json << "],\"xrefs\":[";
                XREF_INFO xrefs{};
                const auto hasXrefs = DbgXrefGet(entry, &xrefs);
                const auto xrefCount = hasXrefs ? xrefs.refcount : 0;
                for(duint index = 0; index < xrefCount; ++index)
                {
                    if(index)
                        json << ',';
                    json << "{\"from\":\"" << agentHex(xrefs.references[index].addr)
                         << "\",\"type\":\"" << xrefTypeName(xrefs.references[index].type) << "\"}";
                }
                json << "],\"cfg\":{";
                BridgeCFGraphList graph{};
                const auto hasGraph = DbgAnalyzeFunction(entry, &graph);
                if(hasGraph)
                {
                    json << "\"entry_point\":\"" << agentHex(graph.entryPoint)
                         << "\",\"nodes\":" << graph.nodes.count;
                    duint graphInstructionCount = 0;
                    const auto nodes = static_cast<const BridgeCFNodeList*>(graph.nodes.data);
                    for(int nodeIndex = 0; nodeIndex < graph.nodes.count; ++nodeIndex)
                        graphInstructionCount += static_cast<duint>(nodes[nodeIndex].instrs.count);
                    json << ",\"instructions\":" << graphInstructionCount;
                }
                else
                    json << "\"found\":false";
                json << "}}";
                if(xrefs.references)
                    BridgeFree(xrefs.references);
                if(hasGraph)
                    BridgeCFGraph::Free(&graph);
                result = json.str();
                return true;
            }
            if(method == "modules.list")
            {
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                MEMMAP map{};
                if(!DbgMemMap(&map))
                {
                    error = "memory map is unavailable";
                    return false;
                }
                struct ModuleRecord
                {
                    std::string name;
                    duint base = 0;
                };
                std::set<std::string> seen;
                std::vector<ModuleRecord> modules;
                for(int i = 0; i < map.count; ++i)
                {
                    const auto& page = map.page[i];
                    const std::string name(page.info);
                    if(name.empty() || !seen.insert(name).second)
                        continue;
                    modules.push_back({name, reinterpret_cast<duint>(page.mbi.AllocationBase)});
                }
                std::ostringstream json;
                json << "{\"total\":" << modules.size() << ",\"offset\":" << offset << ",\"limit\":" << limit << ",\"modules\":[";
                bool first = true;
                const auto end = static_cast<int>(modules.size()) < offset + limit ? static_cast<int>(modules.size()) : offset + limit;
                for(int i = offset; i < end; ++i)
                {
                    if(!first)
                        json << ',';
                    first = false;
                    json << "{\"name\":\"" << agentJsonEscape(modules[i].name)
                         << "\",\"base\":\"" << agentHex(modules[i].base)
                         << "\",\"symbol_status\":\"" << agentSymbolStatusName(modules[i].base) << "\"}";
                }
                json << "]";
                if(end < static_cast<int>(modules.size()))
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << "}";
                if(map.page)
                    BridgeFree(map.page);
                result = json.str();
                return true;
            }
            if(method == "function.list")
            {
                if(!DbgIsDebugging())
                {
                    error = "function list is unavailable until a debuggee is active";
                    return false;
                }
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 4096, offset, limit, error))
                    return false;
                char* records = nullptr;
                if(!DbgGetFunctionList(offset, limit, &records) || records == nullptr)
                {
                    error = "function list is unavailable";
                    return false;
                }
                result.assign(records);
                BridgeFree(records);
                return true;
            }
            if(method == "handles.list")
            {
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                const auto functions = DbgFunctions();
                if(functions == nullptr || functions->EnumHandles == nullptr)
                {
                    error = "handle enumeration is unavailable";
                    return false;
                }
                BridgeList<HANDLEINFO> handleList;
                if(!functions->EnumHandles(&handleList))
                {
                    error = "handle enumeration failed";
                    return false;
                }
                const auto handleCount = handleList.Count();
                std::ostringstream json;
                json << "{\"total\":" << handleCount << ",\"offset\":" << offset << ",\"limit\":" << limit << ",\"handles\":[";
                bool first = true;
                const auto end = handleCount < offset + limit ? handleCount : offset + limit;
                for(int i = offset; i < end; ++i)
                {
                    if(!first)
                        json << ',';
                    first = false;
                    char name[1024] = {};
                    char typeName[256] = {};
                    const auto& handle = handleList[static_cast<size_t>(i)];
                    bool named = functions->GetHandleName != nullptr
                        && functions->GetHandleName(handle.Handle, name, sizeof(name), typeName, sizeof(typeName));
                    json << "{\"handle\":\"" << agentHex(handle.Handle)
                         << "\",\"type_number\":" << static_cast<unsigned int>(handle.TypeNumber)
                         << ",\"granted_access\":\"" << agentHex(handle.GrantedAccess) << "\"";
                    if(named)
                        json << ",\"name\":\"" << agentJsonEscape(name) << "\",\"type\":\"" << agentJsonEscape(typeName) << "\"";
                    json << "}";
                }
                json << "]";
                if(end < handleCount)
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << "}";
                result = json.str();
                return true;
            }
            if(method == "patch.list")
            {
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                const auto functions = DbgFunctions();
                if(functions == nullptr || functions->PatchEnum == nullptr)
                {
                    error = "patch enumeration is unavailable";
                    return false;
                }
                size_t byteSize = 0;
                if(!functions->PatchEnum(nullptr, &byteSize) || byteSize % sizeof(DBGPATCHINFO) != 0)
                {
                    error = "patch enumeration failed";
                    return false;
                }
                const auto count = static_cast<int>(byteSize / sizeof(DBGPATCHINFO));
                std::vector<DBGPATCHINFO> patches(static_cast<size_t>(count));
                if(count > 0 && !functions->PatchEnum(patches.data(), nullptr))
                {
                    error = "patch enumeration failed";
                    return false;
                }
                std::ostringstream json;
                json << "{\"total\":" << count << ",\"offset\":" << offset << ",\"limit\":" << limit << ",\"patches\":[";
                bool first = true;
                const auto end = count < offset + limit ? count : offset + limit;
                for(int i = offset; i < end; ++i)
                {
                    if(!first)
                        json << ',';
                    first = false;
                    const auto& patch = patches[static_cast<size_t>(i)];
                    json << "{\"address\":\"" << agentHex(patch.addr)
                         << "\",\"module\":\"" << agentJsonEscape(patch.mod)
                         << "\",\"old_byte\":" << static_cast<unsigned int>(patch.oldbyte)
                         << ",\"new_byte\":" << static_cast<unsigned int>(patch.newbyte) << "}";
                }
                json << "]";
                if(end < count)
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << "}";
                result = json.str();
                return true;
            }
            if(method == "annotations.get" || method == "annotations.set")
            {
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                if(addressText.empty() || !DbgIsValidExpression(addressText.c_str()))
                {
                    error = "valid address expression is required";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                if(address == 0)
                {
                    error = "address must be non-zero";
                    return false;
                }
                if(method == "annotations.set")
                {
                    const auto hasComment = params.contains(QStringLiteral("comment"));
                    const auto hasBookmark = params.contains(QStringLiteral("bookmark"));
                    const auto hasLabel = params.contains(QStringLiteral("label"));
                    if(!hasComment && !hasBookmark && !hasLabel)
                    {
                        error = "comment, bookmark or label is required";
                        return false;
                    }
                    if(hasComment && !params.value(QStringLiteral("comment")).isString() && !params.value(QStringLiteral("comment")).isNull())
                    {
                        error = "comment must be a string or null";
                        return false;
                    }
                    if(hasBookmark && !params.value(QStringLiteral("bookmark")).isBool())
                    {
                        error = "bookmark must be a boolean";
                        return false;
                    }
                    if(hasLabel && !params.value(QStringLiteral("label")).isString() && !params.value(QStringLiteral("label")).isNull())
                    {
                        error = "label must be a string or null";
                        return false;
                    }
                    if(hasComment)
                    {
                        const auto comment = params.value(QStringLiteral("comment"));
                        const auto text = comment.isNull() ? std::string() : comment.toString().toStdString();
                        if(text.size() >= MAX_COMMENT_SIZE || (comment.isNull() ? !DbgSetCommentAt(address, "") : !DbgSetCommentAt(address, text.c_str())))
                        {
                            error = "setting comment failed";
                            return false;
                        }
                    }
                    if(hasBookmark && !DbgSetBookmarkAt(address, params.value(QStringLiteral("bookmark")).toBool()))
                    {
                        error = "setting bookmark failed";
                        return false;
                    }
                    if(hasLabel)
                    {
                        const auto labelValue = params.value(QStringLiteral("label"));
                        const auto text = labelValue.isNull() ? std::string() : labelValue.toString().toStdString();
                        if(text.size() >= MAX_LABEL_SIZE || !DbgSetLabelAt(address, text.c_str()))
                        {
                            error = "setting label failed";
                            return false;
                        }
                    }
                }
                char module[MAX_MODULE_SIZE] = {};
                char label[MAX_LABEL_SIZE] = {};
                char comment[MAX_COMMENT_SIZE] = {};
                const auto hasModule = DbgGetModuleAt(address, module);
                const auto hasLabel = DbgGetLabelAt(address, SEG_DEFAULT, label);
                const auto hasComment = DbgGetCommentAt(address, comment);
                duint functionStart = 0;
                duint functionEnd = 0;
                const auto hasFunction = DbgFunctionGet(address, &functionStart, &functionEnd);
                std::ostringstream json;
                json << "{\"address\":\"" << agentHex(address)
                     << "\",\"module\":\"" << agentJsonEscape(hasModule ? module : "")
                     << "\",\"label\":\"" << agentJsonEscape(hasLabel ? label : "")
                     << "\",\"comment\":\"" << agentJsonEscape(hasComment ? comment : "")
                     << "\",\"bookmark\":" << (DbgGetBookmarkAt(address) ? "true" : "false")
                     << ",\"function\":{\"found\":" << (hasFunction ? "true" : "false")
                     << ",\"start\":\"" << agentHex(functionStart)
                     << "\",\"end\":\"" << agentHex(functionEnd) << "\"}}";
                result = json.str();
                return true;
            }
            if(method == "annotations.list")
            {
                if(!DbgIsDebugging())
                {
                    error = "annotation list is unavailable until a debuggee is active";
                    return false;
                }
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 4096, offset, limit, error))
                    return false;
                char* records = nullptr;
                if(!DbgGetAnnotations(offset, limit, &records) || records == nullptr)
                {
                    error = "annotation list is unavailable";
                    return false;
                }
                result.assign(records);
                BridgeFree(records);
                return true;
            }
            if(method == "patch.apply" || method == "patch.restore")
            {
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "patch operations are available only while the debuggee is paused";
                    return false;
                }
                if(!params.value(QStringLiteral("confirm")).isBool() || !params.value(QStringLiteral("confirm")).toBool())
                {
                    error = method == "patch.apply" ? "patch.apply requires confirm=true" : "patch.restore requires confirm=true";
                    return false;
                }
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                if(addressText.empty() || !DbgIsValidExpression(addressText.c_str()))
                {
                    error = "valid address expression is required";
                    return false;
                }
                const auto address = DbgValFromString(addressText.c_str());
                const auto functions = DbgFunctions();
                if(functions == nullptr)
                {
                    error = "patch operations are unavailable";
                    return false;
                }
                if(method == "patch.apply")
                {
                    const auto dataText = params.value(QStringLiteral("data_hex")).toString().toStdString();
                    std::vector<unsigned char> bytes;
                    if(address == 0 || dataText.empty() || dataText.size() > 2 * 1024 * 1024 || !agentHexDecode(dataText, bytes))
                    {
                        error = "address and a non-empty even-length data_hex (up to 1 MiB) are required";
                        return false;
                    }
                    std::vector<unsigned char> oldBytes(bytes.size());
                    if(!DbgMemRead(address, oldBytes.data(), static_cast<duint>(oldBytes.size())))
                    {
                        error = "unable to read original bytes before patch apply";
                        return false;
                    }
                    if(functions->MemPatch == nullptr || !functions->MemPatch(address, bytes.data(), static_cast<duint>(bytes.size())))
                    {
                        error = "patch apply failed";
                        return false;
                    }
                    result = std::string("{\"address\":\"") + agentHex(address)
                        + "\",\"size\":" + std::to_string(bytes.size())
                        + ",\"old_data_hex\":\"" + agentBytes(oldBytes)
                        + "\",\"new_data_hex\":\"" + agentBytes(bytes) + "\"}";
                    return true;
                }
                if(address == 0 || functions->PatchRestore == nullptr || !functions->PatchRestore(address))
                {
                    error = "patch restore failed";
                    return false;
                }
                result = std::string("{\"address\":\"") + agentHex(address) + "\",\"restored\":true}";
                return true;
            }
            if(method == "connections.list")
            {
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                const auto functions = DbgFunctions();
                if(functions == nullptr || functions->EnumTcpConnections == nullptr)
                {
                    error = "TCP connection enumeration is unavailable";
                    return false;
                }
                BridgeList<TCPCONNECTIONINFO> connectionList;
                if(!functions->EnumTcpConnections(&connectionList))
                {
                    error = "TCP connection enumeration failed";
                    return false;
                }
                const auto count = connectionList.Count();
                std::ostringstream json;
                json << "{\"total\":" << count << ",\"offset\":" << offset << ",\"limit\":" << limit << ",\"connections\":[";
                bool first = true;
                const auto end = count < offset + limit ? count : offset + limit;
                for(int i = offset; i < end; ++i)
                {
                    if(!first)
                        json << ',';
                    first = false;
                    const auto& connection = connectionList[static_cast<size_t>(i)];
                    json << "{\"remote_address\":\"" << agentJsonEscape(connection.RemoteAddress)
                         << "\",\"remote_port\":" << connection.RemotePort
                         << ",\"local_address\":\"" << agentJsonEscape(connection.LocalAddress)
                         << "\",\"local_port\":" << connection.LocalPort
                         << ",\"state\":" << connection.State
                         << ",\"state_text\":\"" << agentJsonEscape(connection.StateText) << "\"}";
                }
                json << "]";
                if(end < count)
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << "}";
                result = json.str();
                return true;
            }
            if(method == "seh.list")
            {
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "SEH inspection is available only while the debuggee is paused";
                    return false;
                }
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                const auto functions = DbgFunctions();
                if(functions == nullptr || functions->GetSEHChain == nullptr)
                {
                    error = "SEH chain inspection is unavailable";
                    return false;
                }
                DBGSEHCHAIN chain{};
                functions->GetSEHChain(&chain);
                const auto count = static_cast<int>(chain.total);
                std::ostringstream json;
                json << "{\"total\":" << count << ",\"offset\":" << offset << ",\"limit\":" << limit << ",\"records\":[";
                bool first = true;
                const auto end = count < offset + limit ? count : offset + limit;
                for(int i = offset; i < end; ++i)
                {
                    if(!first)
                        json << ',';
                    first = false;
                    const auto& record = chain.records[i];
                    json << "{\"address\":\"" << agentHex(record.addr)
                         << "\",\"handler\":\"" << agentHex(record.handler) << "\"}";
                }
                json << "]";
                if(end < count)
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << "}";
                if(chain.records)
                    BridgeFree(chain.records);
                result = json.str();
                return true;
            }
            if(method == "modules.pe")
            {
                const auto module = params.value(QStringLiteral("module")).toString().toStdString();
                if(module.empty())
                {
                    error = "module is required";
                    return false;
                }
                char* records = nullptr;
                if(!DbgGetModulePe(module.c_str(), &records) || records == nullptr)
                {
                    error = "PE metadata is unavailable for the specified module";
                    return false;
                }
                result.assign(records);
                BridgeFree(records);
                return true;
            }
            if(method == "windows.list")
            {
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                const auto functions = DbgFunctions();
                if(functions == nullptr || functions->EnumWindows == nullptr)
                {
                    error = "window enumeration is unavailable";
                    return false;
                }
                BridgeList<WINDOW_INFO> windowList;
                if(!functions->EnumWindows(&windowList))
                {
                    error = "window enumeration failed";
                    return false;
                }
                const auto count = windowList.Count();
                std::ostringstream json;
                json << "{\"total\":" << count << ",\"offset\":" << offset << ",\"limit\":" << limit << ",\"windows\":[";
                bool first = true;
                const auto end = count < offset + limit ? count : offset + limit;
                for(int i = offset; i < end; ++i)
                {
                    if(!first)
                        json << ',';
                    first = false;
                    const auto& window = windowList[static_cast<size_t>(i)];
                    json << "{\"handle\":\"" << agentHex(window.handle)
                         << "\",\"parent\":\"" << agentHex(window.parent)
                         << "\",\"thread_id\":" << window.threadId
                         << ",\"wnd_proc\":\"" << agentHex(window.wndProc)
                         << "\",\"enabled\":" << (window.enabled ? "true" : "false")
                         << ",\"style\":\"" << agentHex(window.style)
                         << "\",\"style_ex\":\"" << agentHex(window.styleEx)
                         << "\",\"position\":{\"left\":" << window.position.left
                         << ",\"top\":" << window.position.top
                         << ",\"right\":" << window.position.right
                         << ",\"bottom\":" << window.position.bottom << "}"
                         << ",\"title\":\"" << agentJsonEscape(window.windowTitle)
                         << "\",\"class\":\"" << agentJsonEscape(window.windowClass) << "\"}";
                }
                json << "]";
                if(end < count)
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << "}";
                result = json.str();
                return true;
            }
            if(method == "heaps.list")
            {
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                const auto functions = DbgFunctions();
                if(functions == nullptr || functions->EnumHeaps == nullptr)
                {
                    error = "heap enumeration is unavailable";
                    return false;
                }
                BridgeList<HEAPINFO> heapList;
                if(!functions->EnumHeaps(&heapList))
                {
                    error = "heap enumeration failed";
                    return false;
                }
                const auto count = heapList.Count();
                std::ostringstream json;
                json << "{\"total\":" << count << ",\"offset\":" << offset << ",\"limit\":" << limit << ",\"heaps\":[";
                bool first = true;
                const auto end = count < offset + limit ? count : offset + limit;
                for(int i = offset; i < end; ++i)
                {
                    if(!first)
                        json << ',';
                    first = false;
                    const auto& heap = heapList[static_cast<size_t>(i)];
                    json << "{\"address\":\"" << agentHex(heap.addr)
                         << "\",\"size\":\"" << agentHex(heap.size)
                         << "\",\"flags\":\"" << agentHex(heap.flags) << "\"}";
                }
                json << "]";
                if(end < count)
                    json << ",\"next_offset\":" << end;
                else
                    json << ",\"next_offset\":null";
                json << "}";
                result = json.str();
                return true;
            }
            if(method == "modules.sections" || method == "modules.imports" || method == "modules.exports")
            {
                const auto module = params.value(QStringLiteral("module")).toString().toStdString();
                if(module.empty())
                {
                    error = "module is required";
                    return false;
                }
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 1000, offset, limit, error))
                    return false;
                const auto kind = method.substr(strlen("modules."));
                char* records = nullptr;
                if(!DbgGetModuleInspect(module.c_str(), kind.c_str(), offset, limit, &records) || records == nullptr)
                {
                    error = "module inspection failed or module was not found";
                    return false;
                }
                result.assign(records);
                BridgeFree(records);
                return true;
            }
            if(method == "disassemble")
            {
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                const auto count = params.value(QStringLiteral("count")).toInt();
                if(addressText.empty() || count <= 0 || count > 256 || !DbgIsValidExpression(addressText.c_str()))
                {
                    error = "address is required and count must be between 1 and 256";
                    return false;
                }
                duint address = DbgValFromString(addressText.c_str());
                std::ostringstream json;
                json << "{\"instructions\":[";
                for(int i = 0; i < count; ++i)
                {
                    DISASM_INSTR instruction{};
                    DbgDisasmAt(address, &instruction);
                    if(instruction.instr_size <= 0 || instruction.instruction[0] == '\0')
                    {
                        if(i == 0)
                        {
                            error = "unable to disassemble address";
                            return false;
                        }
                        break;
                    }
                    if(i)
                        json << ',';
                    json << "{\"address\":\"" << agentHex(address)
                         << "\",\"size\":" << instruction.instr_size
                         << ",\"type\":" << static_cast<int>(instruction.type)
                         << ",\"argcount\":" << instruction.argcount
                         << ",\"instruction\":\"" << agentJsonEscape(instruction.instruction) << "\""
                         << ",\"arguments\":[";
                    const auto argumentCount = instruction.argcount < 3 ? instruction.argcount : 3;
                    for(int argumentIndex = 0; argumentIndex < argumentCount; ++argumentIndex)
                    {
                        if(argumentIndex)
                            json << ',';
                        const auto& argument = instruction.arg[argumentIndex];
                        json << "{\"index\":" << argumentIndex
                             << ",\"type\":" << static_cast<int>(argument.type)
                             << ",\"segment\":" << static_cast<int>(argument.segment)
                             << ",\"mnemonic\":\"" << agentJsonEscape(argument.mnemonic)
                             << "\",\"constant\":\"" << agentHex(argument.constant)
                             << "\",\"value\":\"" << agentHex(argument.value)
                             << "\",\"memvalue\":\"" << agentHex(argument.memvalue) << "\"}";
                    }
                    json << "]}";
                    std::vector<unsigned char> rawBytes(static_cast<size_t>(instruction.instr_size));
                    if(DbgMemRead(address, rawBytes.data(), static_cast<duint>(rawBytes.size())))
                        json.seekp(-1, std::ios_base::cur) << ",\"bytes\":\"" << agentBytes(rawBytes) << "\"}";
                    else
                        json.seekp(-1, std::ios_base::cur) << '}';
                    SYMBOLINFOCPP symbol;
                    if(DbgGetSymbolInfoAt(address, &symbol))
                    {
                        const auto name = symbol.undecoratedSymbol != nullptr
                            ? symbol.undecoratedSymbol : symbol.decoratedSymbol;
                        if(name != nullptr)
                            json.seekp(-1, std::ios_base::cur) << ",\"symbol\":\"" << agentJsonEscape(name) << "\"}";
                    }
                    json.seekp(-1, std::ios_base::cur) << ",\"source\":" << agentSourceLocationJson(address) << "}";
                    address += static_cast<duint>(instruction.instr_size);
                }
                json << "]}";
                result = json.str();
                return true;
            }
            if(method == "debug.control_flow")
            {
                if(!DbgIsDebugging())
                {
                    error = "control-flow analysis is unavailable until a debuggee is active";
                    return false;
                }
                const auto entryText = params.value(QStringLiteral("entry")).toString().toStdString();
                const auto maxNodes = params.value(QStringLiteral("max_nodes")).toInt(512);
                if(entryText.empty() || !DbgIsValidExpression(entryText.c_str()) || maxNodes <= 0 || maxNodes > 4096)
                {
                    error = "entry is required and max_nodes must be between 1 and 4096";
                    return false;
                }
                BridgeCFGraphList graph{};
                const auto entry = DbgValFromString(entryText.c_str());
                if(!DbgAnalyzeFunction(entry, &graph))
                {
                    error = "control-flow analysis failed for the specified entry";
                    return false;
                }
                duint functionStart = 0;
                duint functionEnd = 0;
                const auto hasFunctionRange = DbgFunctionGet(entry, &functionStart, &functionEnd);
                const auto nodeData = static_cast<const BridgeCFNodeList*>(graph.nodes.data);
                const auto nodeCount = graph.nodes.count < maxNodes ? graph.nodes.count : maxNodes;
                std::ostringstream json;
                json << "{\"entry_point\":\"" << agentHex(graph.entryPoint) << "\",\"total_nodes\":"
                     << graph.nodes.count;
                if(hasFunctionRange)
                    json << ",\"function_start\":\"" << agentHex(functionStart)
                         << "\",\"function_end\":\"" << agentHex(functionEnd) << "\"";
                json << ",\"nodes\":[";
                for(int i = 0; i < nodeCount; ++i)
                {
                    if(i)
                        json << ',';
                    const auto& node = nodeData[i];
                    json << "{\"start\":\"" << agentHex(node.start)
                         << "\",\"end\":\"" << agentHex(node.end)
                         << "\",\"brtrue\":\"" << agentHex(node.brtrue)
                         << "\",\"brfalse\":\"" << agentHex(node.brfalse)
                         << "\",\"instruction_count\":" << node.icount
                         << ",\"terminal\":" << (node.terminal ? "true" : "false")
                         << ",\"split\":" << (node.split ? "true" : "false")
                         << ",\"indirect_call\":" << (node.indirectcall ? "true" : "false")
                         << ",\"source\":" << agentSourceLocationJson(node.start)
                         << ",\"exits\":[";
                    const auto exits = static_cast<const duint*>(node.exits.data);
                    for(int exitIndex = 0; exitIndex < node.exits.count; ++exitIndex)
                    {
                        if(exitIndex)
                            json << ',';
                        json << '\"' << agentHex(exits[exitIndex]) << '\"';
                    }
                    json << "],\"instructions\":[";
                    const auto instructions = static_cast<const BridgeCFInstruction*>(node.instrs.data);
                    for(int instructionIndex = 0; instructionIndex < node.instrs.count; ++instructionIndex)
                    {
                        if(instructionIndex)
                            json << ',';
                        DISASM_INSTR disassembled{};
                        DbgDisasmAt(instructions[instructionIndex].addr, &disassembled);
                        json << "{\"address\":\"" << agentHex(instructions[instructionIndex].addr) << '\"';
                        if(disassembled.instr_size > 0 && disassembled.instruction[0] != '\0')
                            json << ",\"size\":" << disassembled.instr_size
                                 << ",\"instruction\":\"" << agentJsonEscape(disassembled.instruction) << '\"';
                        json << ",\"detail\":" << agentInstructionJson(instructions[instructionIndex].addr);
                        json << ",\"source\":" << agentSourceLocationJson(instructions[instructionIndex].addr);
                        json << '}';
                    }
                    json << "]}";
                }
                json << "]";
                if(nodeCount < graph.nodes.count)
                    json << ",\"next_offset\":" << nodeCount;
                else
                    json << ",\"next_offset\":null";
                json << '}';
                BridgeCFGraph::Free(&graph);
                result = json.str();
                return true;
            }
            if(method == "stack.read")
            {
                const auto addressText = params.value(QStringLiteral("address")).toString().toStdString();
                const auto size = params.value(QStringLiteral("size")).toInt();
                duint address = 0;
                if(addressText.empty())
                {
                    REGDUMP_AVX512 registers{};
                    if(!DbgGetRegDumpEx(&registers, sizeof(registers)))
                    {
                        error = "stack address is unavailable unless the debuggee is paused";
                        return false;
                    }
                    address = registers.regcontext.csp;
                }
                else if(!DbgIsValidExpression(addressText.c_str()))
                {
                    error = "invalid stack address expression";
                    return false;
                }
                else
                    address = DbgValFromString(addressText.c_str());
                if(size <= 0 || size > 4096)
                {
                    error = "size must be between 1 and 4096";
                    return false;
                }
                std::vector<unsigned char> bytes(static_cast<size_t>(size));
                if(!DbgMemRead(address, bytes.data(), static_cast<duint>(bytes.size())))
                {
                    error = "stack read failed";
                    return false;
                }
                STACK_COMMENT comment{};
                const auto hasComment = DbgStackCommentGet(address, &comment);
                result = std::string("{\"address\":\"") + agentHex(address)
                    + "\",\"size\":" + std::to_string(bytes.size())
                    + ",\"data_hex\":\"" + agentBytes(bytes)
                    + "\",\"comment\":\"" + (hasComment ? agentJsonEscape(comment.comment) : "") + "\"}";
                return true;
            }
            if(method == "debug.stack_trace")
            {
                if(!DbgIsDebugging())
                {
                    error = "stack trace is unavailable until a debuggee is active";
                    return false;
                }
                auto maxFrames = params.value(QStringLiteral("max_frames")).toInt(64);
                if(maxFrames <= 0 || maxFrames > 256)
                {
                    error = "max_frames must be between 1 and 256";
                    return false;
                }
                if(!DbgFunctions() || !DbgFunctions()->GetCallStack)
                {
                    error = "call stack provider is unavailable";
                    return false;
                }
                bool threadIdOk = false;
                const auto threadIdValue = params.value(QStringLiteral("thread_id")).toVariant().toLongLong(&threadIdOk);
                const auto hasThreadId = params.contains(QStringLiteral("thread_id"));
                if(hasThreadId && (!threadIdOk || threadIdValue < 1 || threadIdValue > (std::numeric_limits<DWORD>::max)()))
                {
                    error = "thread_id must be a positive integer";
                    return false;
                }
                DBGCALLSTACK callstack{};
                HANDLE stackThread = nullptr;
                if(hasThreadId)
                {
                    if(!DbgFunctions()->GetCallStackByThread)
                    {
                        error = "thread-specific call stack provider is unavailable";
                        return false;
                    }
                    stackThread = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
                                             FALSE, static_cast<DWORD>(threadIdValue));
                    if(!stackThread)
                    {
                        error = "thread could not be opened for stack walking";
                        return false;
                    }
                    DbgFunctions()->GetCallStackByThread(stackThread, &callstack);
                }
                else if(params.value(QStringLiteral("cache")).toBool(false) && DbgFunctions()->GetCallStackEx)
                    DbgFunctions()->GetCallStackEx(&callstack, true);
                else
                    DbgFunctions()->GetCallStack(&callstack);
                std::ostringstream json;
                json << "{\"frames\":[";
                const auto count = callstack.total < maxFrames ? callstack.total : maxFrames;
                for(int i = 0; i < count; ++i)
                {
                    if(i)
                        json << ',';
                    const auto& frame = callstack.entries[i];
                    json << "{\"index\":" << i
                         << ",\"address\":\"" << agentHex(frame.addr)
                         << "\",\"from\":\"" << agentHex(frame.from)
                         << "\",\"to\":\"" << agentHex(frame.to)
                         << "\",\"stack_address\":\"" << agentHex(frame.addr)
                         << "\",\"call_address\":\"" << agentHex(frame.from)
                         << "\",\"return_address\":\"" << agentHex(frame.to)
                         << "\",\"comment\":\"" << agentJsonEscape(frame.comment) << "\"";
                    SYMBOLINFOCPP symbol;
                    if(DbgGetSymbolInfoAt(frame.to, &symbol))
                    {
                        const auto name = symbol.undecoratedSymbol != nullptr
                            ? symbol.undecoratedSymbol : symbol.decoratedSymbol;
                        if(name != nullptr)
                            json << ",\"symbol\":\"" << agentJsonEscape(name) << "\"";
                    }
                    char sourceFile[MAX_STRING_SIZE] = "";
                    int sourceLine = 0;
                    if(DbgFunctions() && DbgFunctions()->GetSourceFromAddr
                        && DbgFunctions()->GetSourceFromAddr(frame.to, sourceFile, &sourceLine))
                        json << ",\"source_file\":\"" << agentJsonEscape(sourceFile)
                             << "\",\"source_line\":" << sourceLine;
                    json << ",\"source\":" << agentSourceLocationJson(frame.to);
                    json << '}';
                }
                json << "],\"total\":" << callstack.total << '}';
                if(callstack.entries)
                    BridgeFree(callstack.entries);
                if(stackThread)
                    CloseHandle(stackThread);
                result = json.str();
                return true;
            }
            if(method == "debug.stack_frame")
            {
                if(!DbgIsDebugging())
                {
                    error = "stack frame is unavailable until a debuggee is active";
                    return false;
                }
                bool indexOk = false;
                const auto indexValue = params.value(QStringLiteral("index"));
                const auto frameIndex = indexValue.isString()
                    ? indexValue.toString().toInt(&indexOk)
                    : indexValue.toInt(-1);
                if(!indexValue.isString())
                    indexOk = indexValue.isDouble();
                if(!indexOk || frameIndex < 0 || frameIndex > 255)
                {
                    error = "index must be between 0 and 255";
                    return false;
                }
                auto parseWindow = [&](const QString& name, int defaultValue, int& value)
                {
                    if(!params.contains(name))
                    {
                        value = defaultValue;
                        return true;
                    }
                    const auto item = params.value(name);
                    bool ok = item.isDouble();
                    value = ok ? item.toInt() : item.toString().toInt(&ok);
                    return ok && value >= 0 && value <= 4096;
                };
                int stackBefore = 0;
                int stackAfter = 128;
                if(!parseWindow(QStringLiteral("stack_before"), 0, stackBefore)
                    || !parseWindow(QStringLiteral("stack_after"), 128, stackAfter)
                    || stackBefore + stackAfter < 1 || stackBefore + stackAfter > 4096)
                {
                    error = "stack_before and stack_after must total between 1 and 4096 bytes";
                    return false;
                }
                bool threadIdOk = false;
                const auto hasThreadId = params.contains(QStringLiteral("thread_id"));
                const auto threadIdValue = params.value(QStringLiteral("thread_id")).toVariant().toLongLong(&threadIdOk);
                if(hasThreadId && (!threadIdOk || threadIdValue < 1 || threadIdValue > (std::numeric_limits<DWORD>::max)()))
                {
                    error = "thread_id must be a positive integer";
                    return false;
                }
                if(!DbgFunctions() || !DbgFunctions()->GetCallStack)
                {
                    error = "call stack provider is unavailable";
                    return false;
                }
                DBGCALLSTACK callstack{};
                HANDLE stackThread = nullptr;
                if(hasThreadId)
                {
                    if(!DbgFunctions()->GetCallStackByThread)
                    {
                        error = "thread-specific call stack provider is unavailable";
                        return false;
                    }
                    stackThread = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
                                             FALSE, static_cast<DWORD>(threadIdValue));
                    if(!stackThread)
                    {
                        error = "thread could not be opened for stack walking";
                        return false;
                    }
                    DbgFunctions()->GetCallStackByThread(stackThread, &callstack);
                }
                else
                    DbgFunctions()->GetCallStack(&callstack);
                if(frameIndex >= callstack.total || callstack.entries == nullptr)
                {
                    if(callstack.entries)
                        BridgeFree(callstack.entries);
                    if(stackThread)
                        CloseHandle(stackThread);
                    error = "stack frame index is out of range";
                    return false;
                }
                const auto& frame = callstack.entries[frameIndex];
                if(frame.addr < static_cast<duint>(stackBefore))
                {
                    BridgeFree(callstack.entries);
                    if(stackThread)
                        CloseHandle(stackThread);
                    error = "stack frame address underflow";
                    return false;
                }
                const auto stackAddress = frame.addr - static_cast<duint>(stackBefore);
                std::vector<unsigned char> bytes(static_cast<size_t>(stackBefore + stackAfter));
                if(!DbgMemRead(stackAddress, bytes.data(), static_cast<duint>(bytes.size())))
                {
                    BridgeFree(callstack.entries);
                    if(stackThread)
                        CloseHandle(stackThread);
                    error = "stack frame memory read failed";
                    return false;
                }
                QJsonObject output;
                output[QStringLiteral("index")] = frameIndex;
                output[QStringLiteral("address")] = QString::fromStdString(agentHex(frame.addr));
                output[QStringLiteral("stack_address")] = QString::fromStdString(agentHex(frame.addr));
                output[QStringLiteral("call_address")] = QString::fromStdString(agentHex(frame.from));
                output[QStringLiteral("return_address")] = QString::fromStdString(agentHex(frame.to));
                output[QStringLiteral("stack_window_address")] = QString::fromStdString(agentHex(stackAddress));
                output[QStringLiteral("stack_before")] = stackBefore;
                output[QStringLiteral("stack_after")] = stackAfter;
                output[QStringLiteral("data_hex")] = QString::fromStdString(agentBytes(bytes));
                output[QStringLiteral("source")] = QJsonDocument::fromJson(QByteArray::fromStdString(agentSourceLocationJson(frame.to))).object();
                SYMBOLINFOCPP symbol;
                if(DbgGetSymbolInfoAt(frame.to, &symbol))
                {
                    const auto name = symbol.undecoratedSymbol != nullptr ? symbol.undecoratedSymbol : symbol.decoratedSymbol;
                    if(name != nullptr)
                        output[QStringLiteral("symbol")] = QString::fromUtf8(name);
                }
                BridgeFree(callstack.entries);
                if(stackThread)
                    CloseHandle(stackThread);
                result = QJsonDocument(output).toJson(QJsonDocument::Compact).toStdString();
                return true;
            }
            if(method == "threads.context")
            {
                if(cliLifecycle.state() != CliState::Paused)
                {
                    error = "thread context is available only while the debuggee is paused";
                    return false;
                }
                const auto value = params.value(QStringLiteral("thread_id"));
                bool ok = false;
                qint64 threadId = 0;
                if(value.isDouble())
                {
                    threadId = value.toVariant().toLongLong();
                    ok = true;
                }
                else if(value.isString())
                    threadId = value.toString().toLongLong(&ok);
                if(!ok || threadId < 1 || threadId > (std::numeric_limits<DWORD>::max)())
                {
                    error = "thread_id must be a positive integer";
                    return false;
                }
                THREADCONTEXT context{};
                if(!DbgGetThreadContext(static_cast<DWORD>(threadId), &context))
                {
                    error = "thread context is unavailable for the specified thread";
                    return false;
                }
                result = std::string("{\"thread_id\":") + std::to_string(threadId)
                    + ",\"stop_id\":" + std::to_string(agentStopSequence.load())
                    + ",\"registers\":" + agentThreadContextJson(context) + "}";
                return true;
            }
            if(method == "threads.list")
            {
                THREADLIST threads{};
                DbgGetThreadList(&threads);
                std::ostringstream json;
                json << "{\"current_thread\":" << threads.CurrentThread << ",\"threads\":[";
                for(int i = 0; i < threads.count; ++i)
                {
                    if(i)
                        json << ',';
                    const auto& thread = threads.list[i];
                    json << "{\"id\":" << thread.BasicInfo.ThreadId
                         << ",\"name\":\"" << agentJsonEscape(thread.BasicInfo.threadName)
                         << "\",\"start\":\"" << agentHex(thread.BasicInfo.ThreadStartAddress)
                         << "\",\"teb\":\"" << agentHex(thread.BasicInfo.ThreadLocalBase)
                         << "\",\"cip\":\"" << agentHex(thread.ThreadCip)
                         << "\",\"suspend_count\":" << thread.SuspendCount
                         << ",\"priority\":" << static_cast<int>(thread.Priority)
                         << ",\"wait_reason\":" << static_cast<int>(thread.WaitReason)
                         << ",\"last_error\":" << thread.LastError
                         << ",\"source\":" << agentSourceLocationJson(thread.ThreadCip) << "}";
                }
                json << "]}";
                if(threads.list)
                    BridgeFree(threads.list);
                result = json.str();
                return true;
            }
            if(method == "debug.trace_records")
            {
                char* serialized = nullptr;
                if(!DbgGetTraceRecords(&serialized) || serialized == nullptr)
                {
                    error = "trace records serialization failed";
                    return false;
                }
                const auto document = QJsonDocument::fromJson(QByteArray(serialized));
                BridgeFree(serialized);
                if(!document.isObject())
                {
                    error = "trace records returned invalid JSON";
                    return false;
                }
                const auto records = document.object().value(QStringLiteral("tracerecord"));
                if(!records.isArray())
                {
                    result = "{\"total\":0,\"offset\":0,\"limit\":0,\"records\":[],\"next_offset\":null}";
                    return true;
                }
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 256, offset, limit, error))
                    return false;
                const auto array = records.toArray();
                const auto end = array.size() < offset + limit ? array.size() : offset + limit;
                QJsonArray page;
                for(int i = offset; i < end; ++i)
                    page.append(array[i]);
                QJsonObject output;
                output[QStringLiteral("total")] = array.size();
                output[QStringLiteral("offset")] = offset;
                output[QStringLiteral("limit")] = limit;
                output[QStringLiteral("records")] = page;
                output[QStringLiteral("next_offset")] = end < array.size() ? QJsonValue(end) : QJsonValue(QJsonValue::Null);
                result = QJsonDocument(output).toJson(QJsonDocument::Compact).toStdString();
                return true;
            }
            if(method == "debug.coverage.get")
            {
                if(!DbgIsDebugging())
                {
                    error = "coverage is unavailable until a debuggee is active";
                    return false;
                }
                char* records = nullptr;
                if(!DbgGetTraceRecords(&records) || records == nullptr)
                {
                    error = "coverage serialization failed";
                    return false;
                }
                result.assign(records);
                BridgeFree(records);
                return true;
            }
            if(method == "debug.coverage.summary")
            {
                if(!DbgIsDebugging())
                {
                    error = "coverage is unavailable until a debuggee is active";
                    return false;
                }
                char* serialized = nullptr;
                if(!DbgGetTraceRecords(&serialized) || serialized == nullptr)
                {
                    error = "coverage serialization failed";
                    return false;
                }
                const auto document = QJsonDocument::fromJson(QByteArray(serialized));
                BridgeFree(serialized);
                if(!document.isObject())
                {
                    error = "coverage serialization returned invalid JSON";
                    return false;
                }
                const auto recordValue = document.object().value(QStringLiteral("tracerecord"));
                const auto records = recordValue.isArray() ? recordValue.toArray() : QJsonArray();
                struct ModuleSummary
                {
                    int pages = 0;
                    qint64 executedBytes = 0;
                    qint64 hitCount = 0;
                };
                QJsonArray pages;
                QHash<QString, ModuleSummary> moduleSummaries;
                qint64 totalExecutedBytes = 0;
                qint64 totalHitCount = 0;
                for(const auto& value : records)
                {
                    if(!value.isObject())
                    {
                        error = "coverage record is not an object";
                        return false;
                    }
                    const auto record = value.toObject();
                    const auto dataText = record.value(QStringLiteral("data"));
                    if(!dataText.isString())
                    {
                        error = "coverage record has no compressed data";
                        return false;
                    }
                    std::vector<unsigned char> data;
                    if(!agentDecodeCompressedHex(dataText.toString(), data))
                    {
                        error = "coverage record compressed data is invalid";
                        return false;
                    }
                    bool typeOk = false;
                    const auto typeText = record.value(QStringLiteral("type")).toString();
                    const auto type = typeText.toULongLong(&typeOk, 0);
                    size_t expectedSize = 0;
                    if(type == 1)
                        expectedSize = 4096 / 8;
                    else if(type == 2)
                        expectedSize = 4096;
                    else if(type == 3)
                        expectedSize = 4096 * 2;
                    else
                    {
                        error = "coverage record has an unsupported type";
                        return false;
                    }
                    if(!typeOk || data.size() != expectedSize)
                    {
                        error = "coverage record data size does not match its type";
                        return false;
                    }
                    qint64 executedBytes = 0;
                    qint64 hitCount = 0;
                    if(type == 1)
                    {
                        for(const auto byte : data)
                        {
                            executedBytes += static_cast<qint64>((byte & 1) != 0)
                                + static_cast<qint64>((byte & 2) != 0)
                                + static_cast<qint64>((byte & 4) != 0)
                                + static_cast<qint64>((byte & 8) != 0)
                                + static_cast<qint64>((byte & 16) != 0)
                                + static_cast<qint64>((byte & 32) != 0)
                                + static_cast<qint64>((byte & 64) != 0)
                                + static_cast<qint64>((byte & 128) != 0);
                        }
                        hitCount = executedBytes;
                    }
                    else if(type == 2)
                    {
                        for(const auto byte : data)
                        {
                            const auto hits = static_cast<qint64>(byte & 0x3F);
                            if(hits > 0)
                                ++executedBytes;
                            hitCount += hits;
                        }
                    }
                    else
                    {
                        for(size_t index = 0; index < data.size(); index += 2)
                        {
                            const auto word = static_cast<unsigned int>(data[index])
                                | (static_cast<unsigned int>(data[index + 1]) << 8);
                            const auto hits = static_cast<qint64>(word & 0x3FFF);
                            if(hits > 0)
                                ++executedBytes;
                            hitCount += hits;
                        }
                    }
                    auto page = record;
                    page[QStringLiteral("executed_bytes")] = executedBytes;
                    page[QStringLiteral("hit_count")] = hitCount;
                    page[QStringLiteral("data_size")] = static_cast<qint64>(data.size());
                    pages.append(page);
                    const auto module = record.value(QStringLiteral("module")).toString();
                    auto& moduleSummary = moduleSummaries[module];
                    ++moduleSummary.pages;
                    moduleSummary.executedBytes += executedBytes;
                    moduleSummary.hitCount += hitCount;
                    totalExecutedBytes += executedBytes;
                    totalHitCount += hitCount;
                }
                int offset = 0;
                int limit = 0;
                if(!agentPagination(params, 256, 256, offset, limit, error))
                    return false;
                const auto end = pages.size() < offset + limit ? pages.size() : offset + limit;
                QJsonArray pageResults;
                for(int index = offset; index < end; ++index)
                    pageResults.append(pages[index]);
                QStringList moduleNames = moduleSummaries.keys();
                std::sort(moduleNames.begin(), moduleNames.end());
                QJsonArray moduleResults;
                for(const auto& module : std::as_const(moduleNames))
                {
                    const auto summary = moduleSummaries.value(module);
                    QJsonObject moduleResult;
                    moduleResult[QStringLiteral("module")] = module;
                    moduleResult[QStringLiteral("pages")] = summary.pages;
                    moduleResult[QStringLiteral("executed_bytes")] = summary.executedBytes;
                    moduleResult[QStringLiteral("hit_count")] = summary.hitCount;
                    moduleResults.append(moduleResult);
                }
                QJsonObject output;
                output[QStringLiteral("schema")] = 1;
                output[QStringLiteral("total_pages")] = pages.size();
                output[QStringLiteral("offset")] = offset;
                output[QStringLiteral("limit")] = limit;
                output[QStringLiteral("pages")] = pageResults;
                output[QStringLiteral("modules")] = moduleResults;
                output[QStringLiteral("executed_bytes")] = totalExecutedBytes;
                output[QStringLiteral("hit_count")] = totalHitCount;
                output[QStringLiteral("next_offset")] = end < pages.size() ? QJsonValue(end) : QJsonValue(QJsonValue::Null);
                result = QJsonDocument(output).toJson(QJsonDocument::Compact).toStdString();
                return true;
            }
            if(method == "evaluate_many")
            {
                const auto expressions = params.value(QStringLiteral("expressions"));
                const auto strict = params.value(QStringLiteral("strict")).toBool(false);
                if(!expressions.isArray() || expressions.toArray().isEmpty() || expressions.toArray().size() > 256)
                {
                    error = "expressions must contain 1 to 256 items";
                    return false;
                }
                std::ostringstream json;
                json << "{\"results\":[";
                const auto values = expressions.toArray();
                for(int i = 0; i < values.size(); ++i)
                {
                    if(i)
                        json << ',';
                    const auto expression = values[i].toString().toStdString();
                    if(expression.empty() || !DbgIsValidExpression(expression.c_str()))
                    {
                        if(strict)
                        {
                            error = "invalid expression at index " + std::to_string(i);
                            return false;
                        }
                        json << "{\"index\":" << i << ",\"expression\":\""
                             << agentJsonEscape(expression) << "\",\"valid\":false}";
                        continue;
                    }
                    json << "{\"index\":" << i << ",\"expression\":\""
                         << agentJsonEscape(expression) << "\",\"valid\":true,\"value\":\""
                         << agentHex(DbgValFromString(expression.c_str())) << "\"}";
                }
                json << "]}";
                result = json.str();
                return true;
            }
            if(method == "evaluate")
            {
                const auto expression = params.value(QStringLiteral("expression")).toString().toStdString();
                if(expression.empty() || !DbgIsValidExpression(expression.c_str()))
                {
                    error = "invalid expression";
                    return false;
                }
                result = std::string("{\"expression\":\"") + agentJsonEscape(expression) + "\",\"value\":\"" + agentHex(DbgValFromString(expression.c_str())) + "\"}";
                return true;
            }
            error = "unsupported inspection method";
            return false;
        });
        agentServer->setShutdownHandler([]()
        {
            requestShutdown();
            if(auto handle = commandThreadHandle.load())
                CancelSynchronousIo(handle);
        });
        agentServer->setCancellationHandler([](qint64 operationId, std::string& error)
        {
            if(agentRunToOperation.load() != static_cast<unsigned long long>(operationId))
            {
                error = "operation is not cancellable or has already completed";
                return false;
            }
            agentRunToOperation = 0;
            agentRunToAddress = 0;
            queue.enqueue([]()
            {
                if(DbgIsDebugging())
                    DbgCmdExecDirect("pause");
                return true;
            });
            if(activeAgentServer)
                activeAgentServer->sendEvent("event.command_cancelled", std::string("{\"operation_id\":") + std::to_string(operationId) + ",\"reason\":\"cancelled_by_client\"}");
            return true;
        });
        agentServer->setSessionPolicyHandler([](const std::string& policy)
        {
            if(policy == "detach")
                agentExitPolicyOverride = static_cast<int>(CliExitPolicy::DetachOnExit);
            else if(policy == "terminate")
                agentExitPolicyOverride = static_cast<int>(CliExitPolicy::KillOnExit);
            else if(policy == "keep")
                agentExitPolicyOverride = static_cast<int>(CliExitPolicy::DetachOnExit);
        });
        agentServer->setLaunchEnvironmentHandler([](const QJsonObject& environment)
        {
            std::lock_guard<std::mutex> lock(agentLaunchEnvironmentMutex);
            agentLaunchEnvironment = environment;
        });
        const auto handleAgentCommand = [&](QWebSocket* socket, AgentServer::RequestId id, const std::string& command, const std::string& resultFields)
        {
            if(command.rfind("init ", 0) == 0 || command.rfind("attach ", 0) == 0)
            {
                agentInitialBreakSent = false;
                agentDetachPending = false;
            }
            const auto operationId = ++agentOperationSequence;
            queue.enqueue([&, socket, id, command, resultFields, operationId]()
            {
                const auto isDetach = command == "detach";
                if(isDetach)
                    agentDetachPending = true;
                if(command == "pause")
                {
                    const auto canceledOperation = agentRunToOperation.exchange(0);
                    agentRunToAddress = 0;
                    if(canceledOperation != 0 && activeAgentServer)
                        activeAgentServer->sendEvent("event.command_cancelled", std::string("{\"operation_id\":") + std::to_string(canceledOperation) + ",\"reason\":\"paused_by_client\"}");
                }
                bool success = false;
                const auto runToExpression = agentRunToExpression(command);
                if(!runToExpression.empty())
                {
                    const auto separator = command.size() - strlen("; run");
                    const auto breakpointCommand = command.substr(0, separator);
                    success = DbgCmdExecDirect(breakpointCommand.c_str());
                    if(success)
                    {
                        const auto address = DbgValFromString(runToExpression.c_str());
                        if(address == 0)
                            success = false;
                        else
                        {
                            agentRunToAddress = address;
                            agentRunToOperation = operationId;
                        }
                    }
                    if(success)
                        success = DbgCmdExecDirect("run");
                    if(!success)
                    {
                        agentRunToAddress = 0;
                        agentRunToOperation = 0;
                    }
                }
                else
                {
                    QJsonObject launchEnvironment;
                    if(command.rfind("init ", 0) == 0)
                    {
                        std::lock_guard<std::mutex> lock(agentLaunchEnvironmentMutex);
                        launchEnvironment = agentLaunchEnvironment;
                    }
                    std::vector<AgentEnvironmentBackup> environmentBackups;
                    if(!launchEnvironment.isEmpty()
                        && !agentApplyLaunchEnvironment(launchEnvironment, environmentBackups))
                        success = false;
                    else
                    {
                        success = DbgCmdExecDirect(command.c_str());
                        agentRestoreEnvironment(environmentBackups);
                    }
                }
                if(!success && isDetach)
                    agentDetachPending = false;
                if(agentServer)
                    agentServer->sendResult(socket, id, std::string("{\"accepted\":true,\"operation_id\":") + std::to_string(operationId) + ",\"success\":" + (success ? "true" : "false") + resultFields + "}");
                if(agentServer)
                    agentServer->sendEvent("event.command_completed", std::string("{\"operation_id\":") + std::to_string(operationId) + ",\"command\":\"" + agentJsonEscape(command) + "\",\"success\":" + (success ? "true" : "false") + resultFields + "}");
                if(!success && agentServer)
                    agentServer->sendEvent("event.debugger_error", std::string("{\"operation_id\":") + std::to_string(operationId) + ",\"command\":\"" + agentJsonEscape(command) + "\",\"kind\":\"command\"" + resultFields + "}");
                if(!success)
                    setCliExitCode(command.rfind("init ", 0) == 0 || command.rfind("attach ", 0) == 0
                        ? CliExitCode::TargetFailure
                        : CliExitCode::CommandFailure);
                return true;
            });
        };
        agentServer->setCommandHandler([&](QWebSocket* socket, AgentServer::RequestId id, const std::string& command)
        {
            handleAgentCommand(socket, id, command, {});
        });
        agentServer->setMetadataCommandHandler([&](QWebSocket* socket, AgentServer::RequestId id, const std::string& command, const std::string& resultFields)
        {
            handleAgentCommand(socket, id, command, resultFields);
        });
        if(!agentServer->start(options.serverListen, options.serverPort, options.serverToken, options.serverReadonlyToken, options.serverCertificate, options.serverKey))
        {
            output.error("failed to start WebSocket agent server on " + options.serverListen + ":" + std::to_string(options.serverPort));
            setCliExitCode(CliExitCode::InternalError);
            output.exit(cliExitCode.load());
            cliOutput = nullptr;
            return cliExitCode.load();
        }
        output.log((std::string("Agent server listening on ") + (options.serverCertificate.empty() ? "ws://" : "wss://") + options.serverListen + ":" + std::to_string(options.serverPort) + "/ws" + (options.serverToken.empty() && options.serverReadonlyToken.empty() ? "" : " (token authentication enabled)") + "\n").c_str());
    }
    const auto serverMode = options.server;
    const auto batchCommands = options.batchCommands;
    const auto batchTimeoutMs = options.batchTimeoutMs;
    const auto batchWaitFor = options.waitForState;
    std::atomic<bool> batchFinished{ batchCommands.empty() };
    std::atomic<bool> batchTimedOut{ false };
    std::thread batchWatchdog;
    if(!batchCommands.empty() && batchTimeoutMs > 0)
    {
        batchWatchdog = std::thread([batchTimeoutMs, &batchFinished, &batchTimedOut]()
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(batchTimeoutMs);
            while(!batchFinished.load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if(!batchFinished.load())
            {
                batchTimedOut = true;
                setCliExitCode(CliExitCode::Timeout);
                if(auto handle = commandThreadHandle.load())
                    CancelSynchronousIo(handle);
                requestShutdown();
            }
        });
    }
    std::thread commandThread([serverMode, batchCommands, batchTimeoutMs, batchWaitFor, &batchFinished, &batchTimedOut]()
    {
        if(!batchCommands.empty())
        {
            if(!batchWaitFor.empty())
            {
                CliState expected = CliState::Initialized;
                if(batchWaitFor == "running") expected = CliState::Running;
                else if(batchWaitFor == "paused") expected = CliState::Paused;
                else if(batchWaitFor == "stopped") expected = CliState::Stopped;
                else if(batchWaitFor == "detached") expected = CliState::Detached;
                const auto waited = cliLifecycle.waitFor(expected, batchTimeoutMs == 0 ? INFINITE : batchTimeoutMs);
                if(!waited)
                {
                    batchFinished = true;
                    batchTimedOut = true;
                    setCliExitCode(CliExitCode::Timeout);
                    requestShutdown();
                    return;
                }
            }
            queue.enqueue([batchCommands, &batchFinished, &batchTimedOut]()
            {
                auto allSucceeded = true;
                for(const auto& command : batchCommands)
                {
                    if(batchTimedOut.load())
                    {
                        allSucceeded = false;
                        break;
                    }
                    const auto success = DbgCmdExecDirect(command.c_str());
                    if(cliOutput)
                        cliOutput->commandResult(command, success);
                    if(!success)
                    {
                        allSucceeded = false;
                        setCliExitCode(command.rfind("init ", 0) == 0 || command.rfind("attach ", 0) == 0
                            ? CliExitCode::TargetFailure
                            : CliExitCode::CommandFailure);
                        break;
                    }
                }
                batchFinished = true;
                if(allSucceeded && cliOutput && cliOutput->isJsonl())
                    cliOutput->log("batch completed\n");
                requestShutdown();
                return true;
            });
            return;
        }
        while(!shutdownRequested.load())
        {
            std::string command;
            if(!std::getline(std::cin, command))
            {
                if(!serverMode && !DbgIsTesting())
                    requestShutdown();
                break;
            }
            if(command == "exit")
            {
                requestShutdown();
                break;
            }
            else if(command == "langs")
            {
                std::vector<std::string> languages;
                {
                    std::lock_guard<std::mutex> lock(scriptInfoMutex);
                    for(const auto& info : scriptInfo)
                    {
                        if(info.name[0] != '\0' && info.execute != nullptr)
                            languages.push_back(std::to_string(info.id) + ":" + info.name + "\n");
                    }
                }
                for(const auto& text : languages)
                {
                    if(cliOutput)
                        cliOutput->log(text.c_str());
                }
            }
            else if(command == "state")
            {
                queue.enqueue([]()
                {
                    if(!cliOutput)
                        return true;
                    cliOutput->state(CliLifecycle::toString(cliLifecycle.state()));
                    if(cliOutput->isJsonl())
                        return true;
                    std::ostringstream state;
                    state << "disasm: " << static_cast<void*>(reinterpret_cast<void*>(guistate.disasm)) << "\n"
                        << "   cip: " << static_cast<void*>(reinterpret_cast<void*>(guistate.cip)) << "\n"
                        << "  dump: " << static_cast<void*>(reinterpret_cast<void*>(guistate.dump)) << "\n"
                        << " stack: " << static_cast<void*>(reinterpret_cast<void*>(guistate.stack)) << "\n"
                        << "   csp: " << static_cast<void*>(reinterpret_cast<void*>(guistate.csp)) << "\n";
                    if(guistate.graph)
                        state << "  graph: " << static_cast<void*>(reinterpret_cast<void*>(guistate.graph)) << "\n";
                    if(guistate.memmap)
                        state << " memmap: " << static_cast<void*>(reinterpret_cast<void*>(guistate.memmap)) << "\n";
                    if(guistate.symmod)
                        state << "symmod: " << static_cast<void*>(reinterpret_cast<void*>(guistate.symmod)) << "\n";
                    cliOutput->log(state.str().c_str());
                    return true;
                });
            }
            else
            {
                int scriptId = 0;
                if(command.size() > 2 && isdigit(command[0]) && command[1] == '>')
                {
                    scriptId = command[0] - '0';
                    command = command.substr(2);
                }
                bool scriptExists = false;
                {
                    std::lock_guard<std::mutex> lock(scriptInfoMutex);
                    scriptExists = scriptId >= 0 && scriptId < static_cast<int>(scriptInfo.size())
                        && scriptInfo[scriptId].execute != nullptr;
                }
                if(!scriptExists)
                {
                    if(cliOutput)
                        cliOutput->error("no script id registered " + std::to_string(scriptId));
                    setCliExitCode(CliExitCode::CommandFailure);
                    continue;
                }
                queue.enqueue([scriptId, command]()
                {
                    bool success = false;
                    if(scriptId == 0)
                        success = DbgCmdExecDirect(command.c_str());
                    else
                    {
                        GUISCRIPTEXECUTE execute = nullptr;
                        {
                            std::lock_guard<std::mutex> lock(scriptInfoMutex);
                            if(scriptId >= 0 && scriptId < static_cast<int>(scriptInfo.size()))
                                execute = scriptInfo[scriptId].execute;
                        }
                        if(execute != nullptr)
                            success = execute(command.c_str());
                    }
                    if(cliOutput)
                        cliOutput->commandResult(command, success);
                if(!success)
                    setCliExitCode(command.rfind("init ", 0) == 0 || command.rfind("attach ", 0) == 0
                        ? CliExitCode::TargetFailure
                        : CliExitCode::CommandFailure);
                    return true;
                });
            }
        }
    });
    commandThreadHandle = (HANDLE)commandThread.native_handle();
    while(true)
    {
        if(qtApplication)
            qtApplication->processEvents(QEventLoop::AllEvents, 10);
        std::function<bool()> job;
        if(!queue.wait_dequeue_timed(job, 50))
            continue;
        if(!job())
        {
            if(const auto reason = shutdownCtrlTypeToString(shutdownCtrlType.load()))
            {
                if(cliOutput)
                    cliOutput->log((std::string("shutdown requested by ") + reason + "\n").c_str());
            }
            cliLifecycle.set(CliState::ShuttingDown);
            const auto policyOverride = agentExitPolicyOverride.load();
            if(policyOverride >= 0)
                cliExitPolicy = static_cast<CliExitPolicy>(policyOverride);
            if(cliExitPolicy == CliExitPolicy::DetachOnExit && DbgIsDebugging())
                DbgCmdExecDirect("detach");
            else if(cliExitPolicy == CliExitPolicy::KillOnExit && DbgIsDebugging())
                DbgCmdExecDirect("stop");
            DbgExit();
            dbgStopped = true;
            if(consoleCloseRequested.load())
            {
                if(auto handle = commandThreadHandle.load())
                    CancelSynchronousIo(handle);
            }
            break;
        }
    }
    if(commandThread.joinable())
        commandThread.join();
    if(batchWatchdog.joinable())
        batchWatchdog.join();
    commandThreadHandle = nullptr;
    if(agentServer)
        agentServer->stop();
    activeAgentServer = nullptr;
    stopRedirectLog();
    SetConsoleCtrlHandler(consoleCtrlHandler, FALSE);
    cliLifecycle.set(CliState::Stopped);
    output.exit(cliExitCode.load());
    output.flush();
    cliOutput = nullptr;
    return cliExitCode.load();
}

#include "tostring.h"

extern "C" __declspec(dllexport) void* _gui_sendmessage(GUIMSG type, void* param1, void* param2)
{
    if(dbgStopped) //there can be no more messages if the debugger stopped = IGNORE
    {
        if(cliOutput)
            cliOutput->error(std::string("ignored GUI message: ") + guimsg2str(type));
        return nullptr;
    }

    switch(type)
    {
    case GUI_AUTOCOMPLETE_ADDCMD:
    case GUI_UPDATE_TIME_WASTED_COUNTER:
    case GUI_FLUSH_LOG:
    case GUI_INVALIDATE_SYMBOL_SOURCE:
    case GUI_UPDATE_ARGUMENT_VIEW:
    case GUI_UPDATE_CALLSTACK:
    case GUI_UPDATE_DISASSEMBLY_VIEW:
    case GUI_UPDATE_DUMP_VIEW:
    case GUI_UPDATE_GRAPH_VIEW:
    case GUI_UPDATE_MEMORY_VIEW:
    case GUI_UPDATE_PATCHES:
    case GUI_UPDATE_REGISTER_VIEW:
    case GUI_UPDATE_SEHCHAIN:
    case GUI_UPDATE_SIDEBAR:
    case GUI_UPDATE_TRACE_BROWSER:
    case GUI_UPDATE_TYPE_WIDGET:
    case GUI_UPDATE_WATCH_VIEW:
    case GUI_FOCUS_VIEW:
    case GUI_REPAINT_TABLE_VIEW:
    case GUI_ADD_RECENT_FILE:
    case GUI_SCRIPT_SETIP:
    case GUI_SHOW_CPU:
        break;

    case GUI_UPDATE_THREAD_VIEW:
        if(activeAgentServer && DbgIsDebugging())
        {
            THREADLIST threads{};
            DbgGetThreadList(&threads);
            std::set<DWORD> currentThreads;
            for(int i = 0; threads.list != nullptr && i < threads.count; ++i)
                currentThreads.insert(threads.list[i].BasicInfo.ThreadId);
            for(const auto threadId : currentThreads)
            {
                if(agentKnownThreads.find(threadId) == agentKnownThreads.end())
                    activeAgentServer->sendEvent("event.thread_created", std::string("{\"id\":") + std::to_string(threadId) + "}");
            }
            for(const auto threadId : agentKnownThreads)
            {
                if(currentThreads.find(threadId) == currentThreads.end())
                    activeAgentServer->sendEvent("event.thread_exited", std::string("{\"id\":") + std::to_string(threadId) + "}");
            }
            agentKnownThreads = currentThreads;
            if(threads.list)
                BridgeFree(threads.list);
            activeAgentServer->sendEvent("event.thread_changed", "{}");
        }
        else if(activeAgentServer)
            activeAgentServer->sendEvent("event.thread_changed", "{}");
        break;

    case GUI_UPDATE_BREAKPOINTS_VIEW:
        if(activeAgentServer)
            activeAgentServer->sendEvent("event.breakpoints_changed", "{}");
        break;

    case GUI_SET_LAST_EXCEPTION:
        if(activeAgentServer)
        {
            std::ostringstream exception;
            exception << "{\"code\":" << static_cast<unsigned int>(reinterpret_cast<duint>(param1));
            if(DbgIsDebugging())
            {
                exception << ",\"thread_id\":" << DbgGetThreadId();
                EXCEPTION_DEBUG_INFO exceptionInfo{};
                if(DbgGetLastException(&exceptionInfo))
                {
                    const auto& record = exceptionInfo.ExceptionRecord;
                    exception << ",\"first_chance\":" << (exceptionInfo.dwFirstChance != 0 ? "true" : "false")
                              << ",\"flags\":\"" << agentHex(record.ExceptionFlags) << "\""
                              << ",\"exception_address\":\"" << agentHex(reinterpret_cast<duint>(record.ExceptionAddress)) << "\""
                              << ",\"information\":[";
                    const auto informationCount = record.NumberParameters < EXCEPTION_MAXIMUM_PARAMETERS
                        ? record.NumberParameters : EXCEPTION_MAXIMUM_PARAMETERS;
                    for(DWORD index = 0; index < informationCount; ++index)
                    {
                        if(index)
                            exception << ',';
                        exception << "\"" << agentHex(static_cast<duint>(record.ExceptionInformation[index])) << "\"";
                    }
                    exception << "]";
                }
                REGDUMP_AVX512 registers{};
                if(DbgGetRegDumpEx(&registers, sizeof(registers)))
                {
                    exception << ",\"address\":\"" << agentHex(registers.regcontext.cip) << "\""
                              << ",\"source\":" << agentSourceLocationJson(registers.regcontext.cip)
                              << ",\"instruction\":" << agentInstructionJson(registers.regcontext.cip)
                              << ",\"registers\":" << agentRegisterSnapshotJson(registers);
                }
            }
            exception << "}";
            activeAgentServer->sendEvent("event.exception", exception.str());
        }
        break;

    case GUI_SYMBOL_UPDATE_MODULE_LIST:
    {
        const auto count = static_cast<int>(reinterpret_cast<duint>(param1));
        const auto modules = static_cast<const SYMBOLMODULEINFO*>(param2);
        std::map<std::string, duint> currentModules;
        std::ostringstream json;
        json << "{\"modules\":[";
        for(int i = 0; modules != nullptr && i < count && i < 4096; ++i)
        {
            if(i)
                json << ',';
            currentModules[modules[i].name] = modules[i].base;
            json << "{\"base\":\"" << agentHex(modules[i].base)
                 << "\",\"name\":\"" << agentJsonEscape(modules[i].name) << "\"}";
        }
        json << "]}";
        if(activeAgentServer)
        {
            for(const auto& module : currentModules)
            {
                if(agentKnownModules.find(module.first) == agentKnownModules.end())
                    activeAgentServer->sendEvent("event.module_loaded", std::string("{\"base\":\"") + agentHex(module.second) + "\",\"name\":\"" + agentJsonEscape(module.first) + "\"}");
            }
            for(const auto& module : agentKnownModules)
            {
                if(currentModules.find(module.first) == currentModules.end())
                    activeAgentServer->sendEvent("event.module_unloaded", std::string("{\"base\":\"") + agentHex(module.second) + "\",\"name\":\"" + agentJsonEscape(module.first) + "\"}");
            }
            agentKnownModules = currentModules;
            activeAgentServer->sendEvent("event.modules_changed", json.str());
        }
    }
    break;

    case GUI_UPDATE_WINDOW_TITLE:
        SetConsoleTitleW(Utf8ToUtf16((const char*)param1).c_str());
        break;

    case GUI_GET_WINDOW_HANDLE:
        return GetConsoleWindow();

    case GUI_CLOSE_APPLICATION:
        requestShutdown();
        if(auto handle = commandThreadHandle.load())
            CancelSynchronousIo(handle);
        break;

    case GUI_SYMBOL_LOG_ADD:
    {
        const auto text = std::string("[SYMBOL] ") + ((const char*)param1 ? (const char*)param1 : "");
        if(cliOutput)
            cliOutput->log(text.c_str());
        if(activeAgentServer)
            activeAgentServer->sendEvent("event.output", std::string("{\"text\":\"") + agentJsonEscape(text) + "\",\"format\":\"text\",\"source\":\"symbol\"}");
        if(param1)
        {
            std::string line = std::string("[SYMBOL] ") + (const char*)param1;
            appendRedirectedLog(line.c_str());
        }
    }
        break;

    case GUI_ADD_MSG_TO_LOG_HTML:
    case GUI_ADD_MSG_TO_LOG:
    {
        const auto text = param1 ? std::string((const char*)param1) : std::string();
        const auto isHtml = type == GUI_ADD_MSG_TO_LOG_HTML;
        if(cliOutput)
            cliOutput->log(text.c_str(), isHtml);
        if(activeAgentServer)
            activeAgentServer->sendEvent("event.output", std::string("{\"text\":\"") + agentJsonEscape(text) + "\",\"format\":\"" + (isHtml ? "html" : "text") + "\",\"source\":\"debugger\"}");
        appendRedirectedLog(text.c_str());
    }
        break;

    case GUI_REDIRECT_LOG:
        startRedirectLog((const char*)param1);
        break;

    case GUI_STOP_REDIRECT_LOG:
        stopRedirectLog();
        break;

    case GUI_SET_DEBUG_STATE:
    {
        auto s = DBGSTATE(duint(param1));
        if((s == paused || s == stopped) && cliLifecycle.state() == CliState::Detached)
            return nullptr;
        const auto detached = s == stopped && agentDetachPending.exchange(false);
        if(detached)
            cliLifecycle.set(CliState::Detached);
        else
            cliLifecycle.onDebuggerState(s);
        if(cliOutput)
            cliOutput->state(CliLifecycle::toString(cliLifecycle.state()));
        if(activeAgentServer)
            activeAgentServer->sendEvent("event.session_state", std::string("{\"state\":\"") + CliLifecycle::toString(cliLifecycle.state()) + "\"}");
        if(activeAgentServer && s == initialized)
        {
            agentKnownModules.clear();
            agentKnownThreads.clear();
            const auto pid = DbgGetProcessId();
            if(pid != 0)
            {
                agentProcessId.store(pid);
                agentProcessIdentity = agentProcessIdentityForPid(pid);
                const auto tid = DbgGetThreadId();
                activeAgentServer->sendEvent("event.process_started", std::string("{\"pid\":") + std::to_string(pid)
                    + ",\"thread_id\":" + std::to_string(tid)
                    + ",\"identity\":\"" + agentJsonEscape(agentProcessIdentity) + "\""
                    + ",\"architecture\":\"" + (sizeof(void*) == 8 ? "x64" : "x86") + "\"}");
            }
        }
        if(activeAgentServer && s == stopped)
        {
            agentRunToAddress = 0;
            agentRunToOperation = 0;
            agentKnownModules.clear();
            agentKnownThreads.clear();
            const auto pid = agentProcessId.load() != 0 ? agentProcessId.load() : DbgGetProcessId();
            if(detached)
                activeAgentServer->sendEvent("event.process_detached", std::string("{\"state\":\"detached\",\"pid\":")
                    + std::to_string(pid) + ",\"identity\":\"" + agentJsonEscape(agentProcessIdentity)
                    + "\",\"architecture\":\"" + (sizeof(void*) == 8 ? "x64" : "x86") + "\"}");
            else
            {
                activeAgentServer->sendEvent("event.process_exit", std::string("{\"state\":\"stopped\",\"pid\":")
                    + std::to_string(pid) + ",\"exit_code\":" + std::to_string(DbgGetLastProcessExitCode())
                    + ",\"identity\":\"" + agentJsonEscape(agentProcessIdentity) + "\""
                    + ",\"architecture\":\"" + (sizeof(void*) == 8 ? "x64" : "x86") + "\"}");
            }
        }
        if(s == paused && cliNoInitialBreak.load() && !cliInitialBreakAutoContinued.exchange(true))
        {
            queue.enqueue([]()
            {
                if(DbgIsDebugging())
                    DbgCmdExecDirect("run");
                return true;
            });
        }
        if(activeAgentServer && s == paused)
        {
            REGDUMP_AVX512 pausedRegisters{};
            const auto hasPausedRegisters = DbgGetRegDumpEx(&pausedRegisters, sizeof(pausedRegisters));
            const auto pausedCip = hasPausedRegisters ? pausedRegisters.regcontext.cip : 0;
            const auto pausedThreadId = hasPausedRegisters ? DbgGetThreadId() : 0;
            const auto pausedBreakpointType = hasPausedRegisters ? DbgGetBpxTypeAt(pausedCip) : bp_none;
            const auto hardwareBreakpointContext = hasPausedRegisters
                ? agentHardwareBreakpointContextJson(pausedRegisters, pausedCip) : std::string("{}");
            const auto hardwareBreakpointHit = hardwareBreakpointContext != "{}";
            const auto memoryBreakpointContext = hasPausedRegisters
                ? agentMemoryBreakpointContextJson() : std::string("{}");
            const auto memoryBreakpointHit = memoryBreakpointContext != "{}";
            const auto stopId = ++agentStopSequence;
            const auto registerSnapshot = hasPausedRegisters ? agentRegisterSnapshotJson(pausedRegisters) : std::string("{}");
            queue.enqueue([hasPausedRegisters, pausedCip, pausedThreadId, pausedBreakpointType, hardwareBreakpointContext, hardwareBreakpointHit, memoryBreakpointContext, memoryBreakpointHit, stopId, registerSnapshot]()
            {
                if(activeAgentServer && DbgIsDebugging() && hasPausedRegisters)
                {
                    const auto sourceLocation = agentSourceLocationJson(pausedCip);
                    if(!agentInitialBreakSent)
                    {
                        agentInitialBreakSent = true;
                        activeAgentServer->sendEvent("event.initial_break", std::string("{\"address\":\"") + agentHex(pausedCip) + "\",\"thread_id\":" + std::to_string(pausedThreadId) + ",\"stop_id\":" + std::to_string(stopId) + ",\"reason\":\"initial_break\",\"source\":" + sourceLocation + ",\"instruction\":" + agentInstructionJson(pausedCip) + ",\"registers\":" + registerSnapshot + "}");
                    }
                    else
                    {
                        const auto runToAddress = agentRunToAddress.load();
                        if(runToAddress != 0 && runToAddress == pausedCip)
                        {
                            const auto runToOperation = agentRunToOperation.exchange(0);
                            agentRunToAddress = 0;
                            activeAgentServer->sendEvent("event.breakpoint_hit", std::string("{\"address\":\"") + agentHex(pausedCip) + "\",\"target\":\"" + agentHex(runToAddress) + "\",\"kind\":\"run_to\",\"reason\":\"run_until\",\"operation_id\":" + std::to_string(runToOperation) + ",\"thread_id\":" + std::to_string(pausedThreadId) + ",\"stop_id\":" + std::to_string(stopId) + ",\"source\":" + sourceLocation + ",\"instruction\":" + agentInstructionJson(pausedCip) + ",\"registers\":" + registerSnapshot + "}");
                        }
                        else if(runToAddress != 0)
                        {
                            // x64dbg may stop at the entry breakpoint before
                            // reaching the requested target. Keep the
                            // run_to operation alive and continue automatically.
                            DbgCmdExecDirect("run");
                        }
                        else if(memoryBreakpointHit)
                            activeAgentServer->sendEvent("event.breakpoint_hit", std::string("{\"address\":\"") + agentHex(pausedCip) + "\",\"type\":" + std::to_string(static_cast<int>(bp_memory)) + ",\"reason\":\"memory_breakpoint\",\"thread_id\":" + std::to_string(pausedThreadId) + ",\"stop_id\":" + std::to_string(stopId) + ",\"source\":" + sourceLocation + ",\"instruction\":" + agentInstructionJson(pausedCip) + ",\"breakpoint_hit_detail\":" + memoryBreakpointContext + ",\"registers\":" + registerSnapshot + "}");
                        else if(hardwareBreakpointHit)
                            activeAgentServer->sendEvent("event.breakpoint_hit", std::string("{\"address\":\"") + agentHex(pausedCip) + "\",\"type\":" + std::to_string(static_cast<int>(bp_hardware)) + ",\"reason\":\"hardware_breakpoint\",\"thread_id\":" + std::to_string(pausedThreadId) + ",\"stop_id\":" + std::to_string(stopId) + ",\"source\":" + sourceLocation + ",\"instruction\":" + agentInstructionJson(pausedCip) + ",\"breakpoint_hit_detail\":" + hardwareBreakpointContext + ",\"registers\":" + registerSnapshot + "}");
                        else if(pausedBreakpointType != bp_none
                            && agentEntryBreakpointAddress.load() != 0
                            && agentEntryBreakpointAddress.load() == pausedCip)
                        {
                            // x64dbg can leave the temporary entry breakpoint
                            // armed in headless mode. It is an implementation
                            // detail of initial_break, not a user breakpoint.
                            DbgCmdExecDirect("run");
                        }
                        else if(pausedBreakpointType != bp_none)
                        {
                            // With initial_break=entry, x64dbg first reports
                            // the entry breakpoint as a normal stop. Remember
                            // it so a later explicit continue can consume the
                            // still-armed temporary breakpoint.
                            if(agentEntryBreakpointAddress.load() == 0)
                                agentEntryBreakpointAddress = pausedCip;
                            activeAgentServer->sendEvent("event.breakpoint_hit", std::string("{\"address\":\"") + agentHex(pausedCip) + "\",\"type\":" + std::to_string(static_cast<int>(pausedBreakpointType)) + ",\"reason\":\"breakpoint\",\"thread_id\":" + std::to_string(pausedThreadId) + ",\"stop_id\":" + std::to_string(stopId) + ",\"source\":" + sourceLocation + ",\"instruction\":" + agentInstructionJson(pausedCip) + ",\"registers\":" + registerSnapshot + "}");
                        }
                        else
                            activeAgentServer->sendEvent("event.debug_stopped", std::string("{\"address\":\"") + agentHex(pausedCip) + "\",\"reason\":\"paused\",\"thread_id\":" + std::to_string(pausedThreadId) + ",\"stop_id\":" + std::to_string(stopId) + ",\"source\":" + sourceLocation + ",\"instruction\":" + agentInstructionJson(pausedCip) + ",\"registers\":" + registerSnapshot + "}");
                    }
                }
                return true;
            });
        }
    }
    break;

    case GUI_REGISTER_SCRIPT_LANG:
    {
        SCRIPTTYPEINFO* info = (SCRIPTTYPEINFO*)param1;
        if(info != nullptr)
        {
            std::lock_guard<std::mutex> lock(scriptInfoMutex);
            info->id = (int)scriptInfo.size();
            scriptInfo.push_back(*info);
        }
    }
    break;

    case GUI_UNREGISTER_SCRIPT_LANG:
    {
        int id = (int)(duint)param1;
        std::lock_guard<std::mutex> lock(scriptInfoMutex);
        if(id >= 0 && id < static_cast<int>(scriptInfo.size()))
        {
            scriptInfo[id].execute = nullptr;
            scriptInfo[id].completeCommand = nullptr;
            scriptInfo[id].name[0] = '\0';
        }
        else if(cliOutput)
        {
            cliOutput->error("unknown script language id " + std::to_string(id));
        }
    }
    break;

    case GUI_DUMP_AT:
        guistate.dump = (duint)param1;
        break;

    case GUI_DISASSEMBLE_AT:
        guistate.disasm = (duint)param1;
        guistate.cip = (duint)param2;
        break;

    case GUI_STACK_DUMP_AT:
        guistate.stack = (duint)param1;
        guistate.csp = (duint)param2;
        break;

    case GUI_SET_GLOBAL_NOTES:
    {
        if(param1)
            guistate.globalNotes = (const char*)param1;
    }
    break;

    case GUI_SET_DEBUGGEE_NOTES:
    {
        if(param1)
            guistate.debuggeeNotes = (const char*)param1;
    }
    break;

    case GUI_GET_GLOBAL_NOTES:
    {
        char* result = nullptr;
        if(!guistate.globalNotes.empty())
        {
            result = (char*)BridgeAlloc(guistate.globalNotes.size() + 1);
            strcpy_s(result, guistate.globalNotes.size() + 1, guistate.globalNotes.c_str());
        }
        *(char**)param1 = result;
    }
    break;

    case GUI_GET_DEBUGGEE_NOTES:
    {
        char* result = nullptr;
        if(!guistate.debuggeeNotes.empty())
        {
            result = (char*)BridgeAlloc(guistate.debuggeeNotes.size() + 1);
            strcpy_s(result, guistate.debuggeeNotes.size() + 1, guistate.debuggeeNotes.c_str());
        }
        *(char**)param1 = result;
    }
    break;

    case GUI_SELECTION_GET:
    {
        int hWindow = (int)(duint)param1;
        SELECTIONDATA* selection = (SELECTIONDATA*)param2;
        if(!DbgIsDebugging())
            return (void*)false;
        duint p = 0;
        switch(hWindow)
        {
        case GUI_DISASSEMBLY:
            p = guistate.disasm;
            break;
        case GUI_DUMP:
            p = guistate.dump;
            break;
        case GUI_STACK:
            p = guistate.stack;
            break;
        case GUI_GRAPH:
            p = guistate.graph;
            break;
        case GUI_MEMMAP:
            p = guistate.memmap;
            break;
        case GUI_SYMMOD:
            p = guistate.symmod;
            break;
        default:
            return (void*)false;
        }
        selection->start = selection->end = p;
        return (void*)true;
    }
    break;

    case GUI_SELECTION_SET:
    {
        int hWindow = (int)(duint)param1;
        const SELECTIONDATA* selection = (const SELECTIONDATA*)param2;
        if(!DbgIsDebugging())
            return (void*)false;
        duint p = 0;
        switch(hWindow)
        {
        case GUI_DISASSEMBLY:
            guistate.disasm = selection->start;
            break;
        case GUI_DUMP:
            guistate.dump = selection->start;
            break;
        case GUI_STACK:
            guistate.stack = selection->start;
            break;
        case GUI_GRAPH:
            guistate.graph = selection->start;
            break;
        case GUI_MEMMAP:
            guistate.memmap = selection->start;
            break;
        case GUI_SYMMOD:
            guistate.symmod = selection->start;
            break;
        default:
            return (void*)false;
        }
        return (void*)true;
    }
    break;

    case GUI_EXECUTE_ON_GUI_THREAD:
    {
        if(GetCurrentThreadId() == dwGuiThreadId)
            ((GUICALLBACKEX)param1)(param2);
        else
        {
            queue.enqueue([param1, param2]()
            {
                ((GUICALLBACKEX)param1)(param2);
                return true;
            });
        }
    }
    break;

    default:
    {
        if(cliOutput)
            cliOutput->error(std::string("headless GUI capability not implemented: ") + guimsg2str(type));
        break;
    }
    }
    return nullptr;
}

extern "C" __declspec(dllexport) const char* _gui_translate_text(const char* source)
{
    return source;
}

int main(int argc, char* argv[])
{
    // GitHub Actions and other Node-based parents can set
    // SEM_NOGPFAULTERRORBOX. Clear it so WER LocalDumps can capture an
    // unhandled headless crash without showing legacy hard-error dialogs.
    SetErrorMode(SEM_FAILCRITICALERRORS);

    dwGuiThreadId = GetCurrentThreadId();

    // Construct user directory from executable name
    auto hMainModule = GetModuleHandleW(nullptr);
    const auto startupOptions = ParseHostStartupOptions();

    std::wstring userDirectory;
    if(!startupOptions.userDirectory.empty())
    {
        userDirectory = startupOptions.userDirectory;
    }
    else
    {
        wchar_t szUserDirectory[MAX_PATH] = L"";
        GetModuleFileNameW(hMainModule, szUserDirectory, _countof(szUserDirectory));
        auto period = wcsrchr(szUserDirectory, L'.');
        if(period == nullptr)
        {
            puts("Error getting module directory!");
            return EXIT_FAILURE;
        }
        *period = L'\0';
        CreateDirectoryW(szUserDirectory, nullptr);
        userDirectory = szUserDirectory;
    }

    // Initialize the bridge
    BRIDGE_CONFIG config = {};
    config.hGuiModule = hMainModule;
    config.szUserDirectory = userDirectory.c_str();
    const wchar_t* errormsg = BridgeInit(&config);
    if(errormsg != nullptr)
    {
        wprintf(L"BridgeInit failed: %s\n", errormsg);
        return EXIT_FAILURE;
    }

    // Start the debugger
    errormsg = BridgeStart();
    if(errormsg != nullptr)
    {
        wprintf(L"BridgeStart failed: %s\n", errormsg);
        return EXIT_FAILURE;
    }
    return BridgeGetGuiInitResult();
}
