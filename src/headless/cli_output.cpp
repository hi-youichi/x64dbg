#include "cli_output.h"
#include "stringutils.h"

#include <cstdio>

CliOutput::CliOutput(CliOutputFormat format, const std::string& jsonlFile)
    : format(format)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    if(!jsonlFile.empty())
    {
        if(_wfopen_s(&jsonFile, Utf8ToUtf16(jsonlFile).c_str(), L"wb") != 0 || jsonFile == nullptr)
            ready = false;
    }
}

CliOutput::~CliOutput()
{
    if(jsonFile != nullptr)
        fclose(jsonFile);
}

bool CliOutput::isJsonl() const
{
    return format == CliOutputFormat::Jsonl;
}

bool CliOutput::isReady() const
{
    return ready;
}

std::string CliOutput::jsonEscape(const std::string & text)
{
    std::string result;
    result.reserve(text.size() + 8);
    for(const auto ch : text)
    {
        switch(ch)
        {
        case '\\': result += "\\\\"; break;
        case '"': result += "\\\""; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if(static_cast<unsigned char>(ch) < 0x20)
                result += ' ';
            else
                result += ch;
        }
    }
    return result;
}

void CliOutput::writeText(const std::string & text, bool stderrOutput)
{
    std::lock_guard<std::mutex> lock(mutex);
    FILE* stream = stderrOutput ? stderr : stdout;
    fwrite(text.data(), 1, text.size(), stream);
    fflush(stream);
}

void CliOutput::writeJson(const std::string & type, const std::string & fields)
{
    std::lock_guard<std::mutex> lock(mutex);
    const auto seq = ++sequence;
    FILE* stream = jsonFile != nullptr ? jsonFile : stdout;
    fprintf(stream, "{\"seq\":%llu,\"type\":\"%s\"%s}\n",
            static_cast<unsigned long long>(seq), type.c_str(), fields.c_str());
    fflush(stream);
}

void CliOutput::error(const std::string & message)
{
    if(format == CliOutputFormat::Jsonl)
        writeJson("error", ",\"message\":\"" + jsonEscape(message) + "\"");
    else
        writeText("[ERROR] " + message + "\n", true);
}

void CliOutput::log(const char* message, bool html)
{
    const std::string text = message ? message : "";
    if(format == CliOutputFormat::Jsonl)
    {
        auto fields = ",\"message\":\"" + jsonEscape(text) + "\"";
        if(html)
            fields += ",\"format\":\"html\"";
        writeJson("log", fields);
    }
    else
        writeText(text);
}

void CliOutput::state(const char* stateText)
{
    const std::string text = stateText ? stateText : "unknown";
    if(format == CliOutputFormat::Jsonl)
        writeJson("state", ",\"state\":\"" + jsonEscape(text) + "\"");
    else
        writeText("[STATE] " + text + "\n");
}

void CliOutput::commandResult(const std::string & command, bool success)
{
    if(format == CliOutputFormat::Jsonl)
        writeJson("result", ",\"command\":\"" + jsonEscape(command) + "\",\"success\":" + (success ? "true" : "false"));
    else if(!success)
        writeText("[FAIL] command failed: " + command + "\n", true);
}

void CliOutput::exit(int code)
{
    if(format == CliOutputFormat::Jsonl)
        writeJson("exit", ",\"code\":" + std::to_string(code));
    else
        writeText("[EXIT] " + std::to_string(code) + "\n");
}

void CliOutput::flush()
{
    std::lock_guard<std::mutex> lock(mutex);
    fflush(stdout);
    fflush(stderr);
    if(jsonFile != nullptr)
        fflush(jsonFile);
}
