#include "agent_server.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QRegularExpression>
#include <QDateTime>
#include <QHostAddress>
#include <QTimer>
#include <QUuid>
#include <QWebSocket>
#include <QWebSocketServer>
#include <QFile>
#include <QFileInfo>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>

#include <utility>
#include <algorithm>
#include <limits>

static std::string agentCommandQuote(const QString& value)
{
    std::string quoted = "\"";
    const auto text = value.toStdString();
    for(const auto ch : text)
    {
        if(ch == '"')
            quoted += '\\';
        quoted += ch;
    }
    quoted += '"';
    return quoted;
}

static QString agentRequestKey(QWebSocket* socket, const AgentServer::RequestId& id)
{
    return QString::number(reinterpret_cast<quintptr>(socket)) + QStringLiteral(":") + id.toVariant().toString();
}

static bool agentStateAllowsLaunch(const AgentServer::StateProvider& provider)
{
    if(!provider)
        return true;
    const auto state = provider();
    return state != "running" && state != "paused";
}

static bool agentNormalizeCondition(const QJsonValue& value, QString& normalized, QString& error)
{
    if(value.isString())
    {
        normalized = value.toString();
        return true;
    }
    if(!value.isObject())
    {
        error = QStringLiteral("condition must be a string or an object with all/any");
        return false;
    }
    const auto object = value.toObject();
    const auto hasAll = object.contains(QStringLiteral("all"));
    const auto hasAny = object.contains(QStringLiteral("any"));
    if(hasAll == hasAny)
    {
        error = QStringLiteral("condition must contain exactly one of all or any");
        return false;
    }
    const auto clausesValue = hasAll ? object.value(QStringLiteral("all")) : object.value(QStringLiteral("any"));
    if(!clausesValue.isArray() || clausesValue.toArray().isEmpty() || clausesValue.toArray().size() > 16)
    {
        error = QStringLiteral("condition clauses must contain 1 to 16 strings");
        return false;
    }
    QStringList clauses;
    for(const auto& clauseValue : clausesValue.toArray())
    {
        if(!clauseValue.isString() || clauseValue.toString().trimmed().isEmpty())
        {
            error = QStringLiteral("condition clauses must contain non-empty strings");
            return false;
        }
        clauses.append(QStringLiteral("(") + clauseValue.toString() + QStringLiteral(")"));
    }
    normalized = clauses.join(hasAll ? QStringLiteral(" && ") : QStringLiteral(" || "));
    return true;
}

struct AgentBreakpointBuild
{
    QString kind;
    QString location;
    QJsonObject properties;
    std::string createCommand;
    std::string deleteCommand;
    std::string enableCommand;
    std::string disableCommand;
};

static bool agentBuildBreakpoint(const QJsonObject& params, AgentBreakpointBuild& result, QString& error)
{
    result.kind = params.value(QStringLiteral("kind")).toString().toLower();
    result.location = params.value(QStringLiteral("location")).toString();
    if(result.location.isEmpty())
    {
        error = QStringLiteral("location is required");
        return false;
    }
    if(result.kind != QStringLiteral("software") && result.kind != QStringLiteral("hardware")
        && result.kind != QStringLiteral("memory") && result.kind != QStringLiteral("dll")
        && result.kind != QStringLiteral("exception"))
    {
        error = QStringLiteral("kind must be software, hardware, memory, dll, or exception");
        return false;
    }

    const auto quotedLocation = agentCommandQuote(result.location);
    if(result.kind == QStringLiteral("software"))
    {
        result.createCommand = "bp " + quotedLocation;
        result.enableCommand = "bpe " + quotedLocation;
        result.disableCommand = "bpd " + quotedLocation;
        result.deleteCommand = "bc " + quotedLocation;
    }
    else if(result.kind == QStringLiteral("hardware"))
    {
        auto access = params.value(QStringLiteral("access")).toString().toLower();
        if(access.isEmpty())
            access = QStringLiteral("x");
        auto size = 1;
        if(params.contains(QStringLiteral("size")))
        {
            const auto sizeValue = params.value(QStringLiteral("size"));
            bool ok = sizeValue.isDouble();
            if(ok)
                size = sizeValue.toInt();
            else if(sizeValue.isString())
                size = sizeValue.toString().toInt(&ok);
            if(!ok)
            {
                error = QStringLiteral("hardware size must be an integer");
                return false;
            }
        }
        if(access != QStringLiteral("x") && access != QStringLiteral("r") && access != QStringLiteral("w"))
        {
            error = QStringLiteral("hardware access must be x, r, or w");
            return false;
        }
        if(size != 1 && size != 2 && size != 4 && size != 8)
        {
            error = QStringLiteral("hardware size must be 1, 2, 4, or 8");
            return false;
        }
        result.createCommand = "bph " + quotedLocation + ", " + access.toStdString() + ", " + std::to_string(size);
        result.enableCommand = "bphe " + quotedLocation;
        result.disableCommand = "bphd " + quotedLocation;
        result.deleteCommand = "bphc " + quotedLocation;
    }
    else if(result.kind == QStringLiteral("memory"))
    {
        auto access = params.value(QStringLiteral("access")).toString().toLower();
        if(access.isEmpty())
            access = QStringLiteral("a");
        if(access != QStringLiteral("a") && access != QStringLiteral("r")
            && access != QStringLiteral("w") && access != QStringLiteral("x"))
        {
            error = QStringLiteral("memory access must be a, r, w, or x");
            return false;
        }
        const auto restore = !params.contains(QStringLiteral("restore")) || params.value(QStringLiteral("restore")).toBool();
        result.createCommand = "bpm " + quotedLocation + ", " + (restore ? "1" : "0") + ", " + access.toStdString();
        result.enableCommand = "bpme " + quotedLocation;
        result.disableCommand = "bpmd " + quotedLocation;
        result.deleteCommand = "bpmc " + quotedLocation;
    }
    else if(result.kind == QStringLiteral("dll"))
    {
        auto mode = params.value(QStringLiteral("mode")).toString().toLower();
        if(mode.isEmpty())
            mode = QStringLiteral("a");
        if(mode != QStringLiteral("a") && mode != QStringLiteral("l") && mode != QStringLiteral("u"))
        {
            error = QStringLiteral("dll mode must be a, l, or u");
            return false;
        }
        result.createCommand = "bpdll " + quotedLocation + ", " + mode.toStdString();
        result.enableCommand = "bpedll " + quotedLocation;
        result.disableCommand = "bpddll " + quotedLocation;
        result.deleteCommand = "bcdll " + quotedLocation;
    }
    else
    {
        auto chance = params.value(QStringLiteral("chance")).toString().toLower();
        if(chance.isEmpty())
            chance = QStringLiteral("first");
        if(chance != QStringLiteral("first") && chance != QStringLiteral("second") && chance != QStringLiteral("all"))
        {
            error = QStringLiteral("exception chance must be first, second, or all");
            return false;
        }
        result.createCommand = "SetExceptionBPX " + quotedLocation + ", " + chance.toStdString();
        result.enableCommand = "EnableExceptionBPX " + quotedLocation;
        result.disableCommand = "DisableExceptionBPX " + quotedLocation;
        result.deleteCommand = "DeleteExceptionBPX " + quotedLocation;
    }

    for(const auto& property : { QStringLiteral("name"), QStringLiteral("condition"),
                                 QStringLiteral("log_message"), QStringLiteral("log_condition"),
                                 QStringLiteral("command"), QStringLiteral("command_condition") })
    {
        if(!params.contains(property))
            continue;
        if(property == QStringLiteral("condition"))
        {
            QString normalized;
            if(!agentNormalizeCondition(params.value(property), normalized, error))
                return false;
            result.properties[property] = normalized;
            continue;
        }
        if(!params.value(property).isString())
        {
            error = property + QStringLiteral(" must be a string");
            return false;
        }
        result.properties[property] = params.value(property);
    }
    for(const auto& property : { QStringLiteral("fast_resume"), QStringLiteral("single_shot"), QStringLiteral("silent") })
    {
        if(!params.contains(property))
            continue;
        if(!params.value(property).isBool())
        {
            error = property + QStringLiteral(" must be boolean");
            return false;
        }
        result.properties[property] = params.value(property);
    }
    auto propertyPrefix = [&](const QString& property)
    {
        if(result.kind == QStringLiteral("software"))
            return property == QStringLiteral("name") ? QStringLiteral("SetBreakpointName ")
                : property == QStringLiteral("condition") ? QStringLiteral("SetBreakpointCondition ")
                : property == QStringLiteral("log_message") ? QStringLiteral("SetBreakpointLog ")
                : property == QStringLiteral("log_condition") ? QStringLiteral("SetBreakpointLogCondition ")
                : property == QStringLiteral("command") ? QStringLiteral("SetBreakpointCommand ")
                : property == QStringLiteral("command_condition") ? QStringLiteral("SetBreakpointCommandCondition ")
                : property == QStringLiteral("fast_resume") ? QStringLiteral("SetBreakpointFastResume ")
                : property == QStringLiteral("single_shot") ? QStringLiteral("SetBreakpointSingleshoot ")
                : QStringLiteral("SetBreakpointSilent ");
        if(result.kind == QStringLiteral("hardware"))
            return property == QStringLiteral("name") ? QStringLiteral("SetHardwareBreakpointName ")
                : property == QStringLiteral("condition") ? QStringLiteral("SetHardwareBreakpointCondition ")
                : property == QStringLiteral("log_message") ? QStringLiteral("SetHardwareBreakpointLog ")
                : property == QStringLiteral("log_condition") ? QStringLiteral("SetHardwareBreakpointLogCondition ")
                : property == QStringLiteral("command") ? QStringLiteral("SetHardwareBreakpointCommand ")
                : property == QStringLiteral("command_condition") ? QStringLiteral("SetHardwareBreakpointCommandCondition ")
                : property == QStringLiteral("fast_resume") ? QStringLiteral("SetHardwareBreakpointFastResume ")
                : property == QStringLiteral("single_shot") ? QStringLiteral("SetHardwareBreakpointSingleshoot ")
                : QStringLiteral("SetHardwareBreakpointSilent ");
        if(result.kind == QStringLiteral("memory"))
            return property == QStringLiteral("name") ? QStringLiteral("SetMemoryBreakpointName ")
                : property == QStringLiteral("condition") ? QStringLiteral("SetMemoryBreakpointCondition ")
                : property == QStringLiteral("log_message") ? QStringLiteral("SetMemoryBreakpointLog ")
                : property == QStringLiteral("log_condition") ? QStringLiteral("SetMemoryBreakpointLogCondition ")
                : property == QStringLiteral("command") ? QStringLiteral("SetMemoryBreakpointCommand ")
                : property == QStringLiteral("command_condition") ? QStringLiteral("SetMemoryBreakpointCommandCondition ")
                : property == QStringLiteral("fast_resume") ? QStringLiteral("SetMemoryBreakpointFastResume ")
                : property == QStringLiteral("single_shot") ? QStringLiteral("SetMemoryBreakpointSingleshoot ")
                : QStringLiteral("SetMemoryBreakpointSilent ");
        if(result.kind == QStringLiteral("dll"))
            return property == QStringLiteral("name") ? QStringLiteral("SetLibrarianBreakpointName ")
                : property == QStringLiteral("condition") ? QStringLiteral("SetLibrarianBreakpointCondition ")
                : property == QStringLiteral("log_message") ? QStringLiteral("SetLibrarianBreakpointLog ")
                : property == QStringLiteral("log_condition") ? QStringLiteral("SetLibrarianBreakpointLogCondition ")
                : property == QStringLiteral("command") ? QStringLiteral("SetLibrarianBreakpointCommand ")
                : property == QStringLiteral("command_condition") ? QStringLiteral("SetLibrarianBreakpointCommandCondition ")
                : property == QStringLiteral("fast_resume") ? QStringLiteral("SetLibrarianBreakpointFastResume ")
                : property == QStringLiteral("single_shot") ? QStringLiteral("SetLibrarianBreakpointSingleshoot ")
                : QStringLiteral("SetLibrarianBreakpointSilent ");
        return property == QStringLiteral("name") ? QStringLiteral("SetExceptionBreakpointName ")
            : property == QStringLiteral("condition") ? QStringLiteral("SetExceptionBreakpointCondition ")
            : property == QStringLiteral("log_message") ? QStringLiteral("SetExceptionBreakpointLog ")
            : property == QStringLiteral("log_condition") ? QStringLiteral("SetExceptionBreakpointLogCondition ")
            : property == QStringLiteral("command") ? QStringLiteral("SetExceptionBreakpointCommand ")
            : property == QStringLiteral("command_condition") ? QStringLiteral("SetExceptionBreakpointCommandCondition ")
            : property == QStringLiteral("fast_resume") ? QStringLiteral("SetExceptionBreakpointFastResume ")
            : property == QStringLiteral("single_shot") ? QStringLiteral("SetExceptionBreakpointSingleshoot ")
            : QStringLiteral("SetExceptionBreakpointSilent ");
    };
    for(auto it = result.properties.constBegin(); it != result.properties.constEnd(); ++it)
    {
        const auto value = it.value().isBool() ? (it.value().toBool() ? std::string("1") : std::string("0"))
                                               : agentCommandQuote(it.value().toString());
        result.createCommand += "; " + propertyPrefix(it.key()).toStdString() + quotedLocation + ", " + value;
    }
    return true;
}

static bool agentMethodRequiresControl(const QString& method)
{
    return method == QStringLiteral("session.launch")
        || method == QStringLiteral("session.attach")
        || method == QStringLiteral("session.close")
        || method == QStringLiteral("process.terminate")
        || method == QStringLiteral("process.detach")
        || method == QStringLiteral("memory.write")
        || method == QStringLiteral("memory.write_many")
        || method == QStringLiteral("memory.protect")
        || method == QStringLiteral("registers.write")
        || method == QStringLiteral("threads.select")
        || method == QStringLiteral("threads.suspend")
        || method == QStringLiteral("threads.resume")
        || method == QStringLiteral("threads.suspend_all")
        || method == QStringLiteral("threads.resume_all")
        || method == QStringLiteral("threads.set_name")
        || method == QStringLiteral("threads.set_priority")
        || method == QStringLiteral("watch.create")
        || method == QStringLiteral("watch.update")
        || method == QStringLiteral("watch.delete")
        || method == QStringLiteral("code.assemble")
        || method == QStringLiteral("symbols.load")
        || method == QStringLiteral("symbols.download")
        || method == QStringLiteral("symbols.unload")
        || method == QStringLiteral("plugin.command_execute")
        || method == QStringLiteral("annotations.set")
        || method == QStringLiteral("patch.apply")
        || method == QStringLiteral("patch.restore")
        || method == QStringLiteral("database.save")
        || method == QStringLiteral("database.load")
        || method == QStringLiteral("database.clear")
        || method == QStringLiteral("debug.execute_command")
        || method == QStringLiteral("debug.continue")
        || method == QStringLiteral("debug.continue_until_any")
        || method == QStringLiteral("debug.pause")
        || method == QStringLiteral("debug.step_into")
        || method == QStringLiteral("debug.step_over")
        || method == QStringLiteral("debug.step_out")
        || method == QStringLiteral("debug.run_to")
        || method == QStringLiteral("debug.run_until")
        || method == QStringLiteral("debug.minidump")
        || method == QStringLiteral("debug.exception_dump_policy")
        || method == QStringLiteral("debug.control_acquire")
        || method == QStringLiteral("debug.control_renew")
        || method == QStringLiteral("debug.control_release")
        || method == QStringLiteral("debug.restart")
        || method == QStringLiteral("debug.continue_pass_exception")
        || method == QStringLiteral("debug.continue_swallow_exception")
        || method == QStringLiteral("debug.step_into_pass_exception")
        || method == QStringLiteral("debug.step_over_pass_exception")
        || method == QStringLiteral("debug.step_out_pass_exception")
        || method == QStringLiteral("debug.run_to_user_code")
        || method == QStringLiteral("debug.skip_instruction")
        || method == QStringLiteral("debug.trace_start")
        || method == QStringLiteral("debug.trace_stop")
        || method == QStringLiteral("debug.trace_until")
        || method == QStringLiteral("debug.operation_claim")
        || method == QStringLiteral("script.load")
        || method == QStringLiteral("script.execute")
        || method == QStringLiteral("script.run")
        || method == QStringLiteral("script.abort")
        || method == QStringLiteral("script.cancel")
        || method == QStringLiteral("script.pause")
        || method == QStringLiteral("script.resume")
        || method == QStringLiteral("breakpoint.set")
        || method == QStringLiteral("breakpoint.remove")
        || method == QStringLiteral("breakpoint.create")
        || method == QStringLiteral("breakpoint.batch")
        || method == QStringLiteral("breakpoint.enable")
        || method == QStringLiteral("breakpoint.disable")
        || method == QStringLiteral("breakpoint.delete")
        || method == QStringLiteral("breakpoint.update")
        || method == QStringLiteral("breakpoint.hit_count_reset");
}

static bool agentIsExecutionCommand(const std::string& command)
{
    auto text = QString::fromStdString(command).trimmed().toLower();
    if(text.endsWith(QStringLiteral("; run")))
        return true;
    return text == QStringLiteral("run") || text == QStringLiteral("erun") || text == QStringLiteral("serun")
        || text == QStringLiteral("pause") || text == QStringLiteral("stepinto")
        || text == QStringLiteral("stepover") || text == QStringLiteral("stepout")
        || text == QStringLiteral("estepinto") || text == QStringLiteral("estepover")
        || text == QStringLiteral("estepout") || text == QStringLiteral("runtousercode")
        || text.startsWith(QStringLiteral("skip "));
}

static constexpr int agentMaxMessageBytes = 4 * 1024 * 1024;

static const char* agentArchitecture()
{
#ifdef _WIN64
    return "x64";
#else
    return "x86";
#endif
}

AgentServer::AgentServer(bool secureMode, QObject* parent)
    : QObject(parent)
    , server(new QWebSocketServer(QStringLiteral("x64dbg Agent Server"), secureMode ? QWebSocketServer::SecureMode : QWebSocketServer::NonSecureMode, this))
    , secure(secureMode)
    , sessionId(QUuid::createUuid().toString(QUuid::WithoutBraces))
{
    connect(server, &QWebSocketServer::newConnection, this, &AgentServer::onNewConnection);
    waitTimer.setInterval(25);
    connect(&waitTimer, &QTimer::timeout, this, &AgentServer::serviceWaiters);
    controlLeaseTimer.setInterval(100);
    connect(&controlLeaseTimer, &QTimer::timeout, this, &AgentServer::serviceControlLease);
}

AgentServer::~AgentServer()
{
    stop();
}

bool AgentServer::start(const std::string& address, uint16_t port, const std::string& token, const std::string& readonlyTokenValue, const std::string& certificatePath, const std::string& keyPath)
{
    authToken = QString::fromStdString(token);
    readonlyToken = QString::fromStdString(readonlyTokenValue);
    if(secure)
    {
        QFile certificateFile(QString::fromStdString(certificatePath));
        QFile keyFile(QString::fromStdString(keyPath));
        if(!certificateFile.open(QIODevice::ReadOnly) || !keyFile.open(QIODevice::ReadOnly))
            return false;
        const auto certificates = QSslCertificate::fromData(certificateFile.readAll(), QSsl::Pem);
        const QSslKey privateKey(keyFile.readAll(), QSsl::Rsa, QSsl::Pem);
        if(certificates.isEmpty() || privateKey.isNull())
            return false;
        auto configuration = QSslConfiguration::defaultConfiguration();
        configuration.setLocalCertificate(certificates.first());
        configuration.setPrivateKey(privateKey);
        server->setSslConfiguration(configuration);
    }
    if(!auditFilePath.empty())
    {
        QFile auditFile(QString::fromStdString(auditFilePath));
        if(!auditFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
            return false;
        auditFile.close();
    }
    return server->listen(QHostAddress(QString::fromStdString(address)), port);
}

void AgentServer::stop()
{
    for(auto* client : std::as_const(clients))
        client->close();
    clients.clear();
    connectionIds.clear();
    eventSubscriptions.clear();
    eventSubscriptionThreadIds.clear();
    eventSubscriptionOperationIds.clear();
    eventSubscriptionAddresses.clear();
    eventSubscriptionKinds.clear();
    eventAcknowledgements.clear();
    authenticatedClients.clear();
    privilegedClients.clear();
    controlOwner = nullptr;
    executionBusy = false;
    executionOperationId = 0;
    executionRequestKey.clear();
    executionCommand.clear();
    controlLeaseDeadlineMs = 0;
    controlLeaseDurationMs = 0;
    controlLeaseTimer.stop();
    requestWindowStartMs.clear();
    requestWindowCount.clear();
    pendingWaits.clear();
    pendingLaunches.clear();
    pendingRunUntilIgnoreCounts.clear();
    runUntilIgnoreCounts.clear();
    typedBreakpoints.clear();
    watchExpressions.clear();
    waitTimer.stop();
    if(server->isListening())
        server->close();
}

void AgentServer::setCommandHandler(CommandHandler handler)
{
    commandHandler = std::move(handler);
}

void AgentServer::setMetadataCommandHandler(MetadataCommandHandler handler)
{
    metadataCommandHandler = std::move(handler);
}

void AgentServer::setSessionPolicyHandler(SessionPolicyHandler handler)
{
    sessionPolicyHandler = std::move(handler);
}

void AgentServer::setLaunchEnvironmentHandler(LaunchEnvironmentHandler handler)
{
    launchEnvironmentHandler = std::move(handler);
}

void AgentServer::setCancellationHandler(CancellationHandler handler)
{
    cancellationHandler = std::move(handler);
}

void AgentServer::dispatchCommand(QWebSocket* socket, const RequestId& id, const std::string& command, const std::string& resultFields)
{
    if(socket != nullptr && agentIsExecutionCommand(command))
    {
        const auto normalizedCommand = QString::fromStdString(command).trimmed().toLower();
        if(normalizedCommand != QStringLiteral("pause"))
        {
            const auto requestKey = agentRequestKey(socket, id);
            if(executionBusy && executionRequestKey != requestKey)
            {
                QJsonObject details;
                details[QStringLiteral("active_command")] = executionCommand;
                if(executionOperationId > 0)
                    details[QStringLiteral("active_operation_id")] = executionOperationId;
                const auto detailsJson = QJsonDocument(details).toJson(QJsonDocument::Compact).toStdString();
                sendError(socket, id, -32014, "another execution operation is active: " + detailsJson);
                return;
            }
            executionBusy = true;
            executionRequestKey = requestKey;
            executionOperationId = 0;
            executionCommand = QString::fromStdString(command);
        }
    }
    if(!resultFields.empty() && metadataCommandHandler)
        metadataCommandHandler(socket, id, command, resultFields);
    else if(commandHandler)
        commandHandler(socket, id, command);
    else
        sendError(socket, id, -32008, "command handler is unavailable");
}

void AgentServer::setShutdownHandler(ShutdownHandler handler)
{
    shutdownHandler = std::move(handler);
}

void AgentServer::setStateProvider(StateProvider provider)
{
    stateProvider = std::move(provider);
}

void AgentServer::setInspectionHandler(InspectionHandler handler)
{
    inspectionHandler = std::move(handler);
}

void AgentServer::setPluginCommandValidator(PluginCommandValidator handler)
{
    pluginCommandValidator = std::move(handler);
}

void AgentServer::setResourceLimits(uint32_t clientLimit, uint32_t queuedBytesLimit)
{
    maxClients = clientLimit;
    maxQueuedBytes = queuedBytesLimit;
}

void AgentServer::setRequestRateLimit(uint32_t requestLimit)
{
    maxRequestsPerSecond = requestLimit;
}

void AgentServer::setAuditFile(const std::string& path)
{
    auditFilePath = path;
}

void AgentServer::setAuditMaxBytes(uint64_t maxBytes)
{
    auditMaxBytes = maxBytes;
}

bool AgentServer::allowRequest(QWebSocket* socket)
{
    if(maxRequestsPerSecond == 0 || socket == nullptr)
        return true;
    const auto now = QDateTime::currentMSecsSinceEpoch();
    auto windowStart = requestWindowStartMs.value(socket, 0);
    auto count = requestWindowCount.value(socket, 0U);
    if(windowStart == 0 || now - windowStart >= 1000)
    {
        windowStart = now;
        count = 0;
    }
    if(count >= maxRequestsPerSecond)
    {
        requestWindowStartMs.insert(socket, windowStart);
        requestWindowCount.insert(socket, count);
        return false;
    }
    requestWindowStartMs.insert(socket, windowStart);
    requestWindowCount.insert(socket, count + 1);
    return true;
}

void AgentServer::auditRequest(QWebSocket* socket, const QString& method, const RequestId& id, const QString& outcome)
{
    if(auditFilePath.empty())
        return;
    const QString path = QString::fromStdString(auditFilePath);
    if(auditMaxBytes > 0 && QFileInfo(path).size() >= static_cast<qint64>(auditMaxBytes))
    {
        const auto rotated = path + QStringLiteral(".1");
        QFile::remove(rotated);
        QFile::rename(path, rotated);
    }
    QJsonObject record;
    record[QStringLiteral("timestamp")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    record[QStringLiteral("connection_id")] = connectionIds.value(socket);
    record[QStringLiteral("method")] = method;
    if(id.isString() || id.isDouble() || id.isNull())
        record[QStringLiteral("request_id")] = id;
    record[QStringLiteral("access")] = privilegedClients.contains(socket) ? QStringLiteral("control") : QStringLiteral("read_only");
    record[QStringLiteral("outcome")] = outcome;
    QFile auditFile(path);
    if(auditFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
    {
        auditFile.write(QJsonDocument(record).toJson(QJsonDocument::Compact));
        auditFile.write("\n");
        auditFile.close();
    }
}

void AgentServer::onNewConnection()
{
    auto* socket = server->nextPendingConnection();
    if(socket == nullptr)
        return;
    if(clients.size() >= static_cast<int>(maxClients))
    {
        socket->close(QWebSocketProtocol::CloseCodeBadOperation, QStringLiteral("maximum clients reached"));
        socket->deleteLater();
        return;
    }
    clients.append(socket);
    connectionIds.insert(socket, QUuid::createUuid().toString(QUuid::WithoutBraces));
    eventSubscriptions.insert(socket, {});
    eventSubscriptionThreadIds.insert(socket, -1);
    eventSubscriptionOperationIds.insert(socket, -1);
    eventSubscriptionAddresses.insert(socket, {});
    eventSubscriptionKinds.insert(socket, {});
    eventAcknowledgements.insert(socket, 0);
    if(authToken.isEmpty() && readonlyToken.isEmpty())
    {
        authenticatedClients.insert(socket);
        privilegedClients.insert(socket);
    }
    connect(socket, &QWebSocket::textMessageReceived, this, [this, socket](const QString& message)
    {
        onTextMessage(socket, message);
    });
    connect(socket, &QWebSocket::disconnected, this, [this, socket]()
    {
        const auto connectionId = connectionIds.take(socket);
        const auto releasedControl = controlOwner == socket;
        if(!connectionId.isEmpty())
        {
            for(auto operationIt = operationStates.begin(); operationIt != operationStates.end(); ++operationIt)
            {
                if(operationIt.value().value(QStringLiteral("owner_connection_id")).toString() != connectionId)
                    continue;
                const auto status = operationIt.value().value(QStringLiteral("status")).toString();
                if(status != QStringLiteral("completed") && status != QStringLiteral("failed")
                    && status != QStringLiteral("cancelled"))
                    operationIt.value()[QStringLiteral("owner_lost")] = true;
            }
        }
        if(releasedControl)
        {
            controlOwner = nullptr;
            controlLeaseDeadlineMs = 0;
            controlLeaseDurationMs = 0;
            controlLeaseTimer.stop();
        }
        clients.removeAll(socket);
        eventSubscriptions.remove(socket);
        eventSubscriptionThreadIds.remove(socket);
        eventSubscriptionOperationIds.remove(socket);
        eventSubscriptionAddresses.remove(socket);
        eventSubscriptionKinds.remove(socket);
        eventAcknowledgements.remove(socket);
        authenticatedClients.remove(socket);
        privilegedClients.remove(socket);
        requestWindowStartMs.remove(socket);
        requestWindowCount.remove(socket);
        const auto requestPrefix = QString::number(reinterpret_cast<quintptr>(socket)) + QStringLiteral(":");
        for(auto it = pendingRunUntilIgnoreCounts.begin(); it != pendingRunUntilIgnoreCounts.end();)
        {
            if(it.key().startsWith(requestPrefix))
                it = pendingRunUntilIgnoreCounts.erase(it);
            else
                ++it;
        }
        for(auto it = pendingWaits.begin(); it != pendingWaits.end();)
        {
            if(it->socket == socket)
            {
                if(it->ownsExecution && it->pauseOnDisconnect)
                    dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "pause");
                if(it->ownsExecution && executionBusy && executionRequestKey == agentRequestKey(socket, it->id))
                {
                    executionBusy = false;
                    executionOperationId = 0;
                    executionRequestKey.clear();
                    executionCommand.clear();
                }
                it = pendingWaits.erase(it);
            }
            else
                ++it;
        }
        for(auto it = pendingLaunches.begin(); it != pendingLaunches.end();)
        {
            if(it->socket == socket)
                it = pendingLaunches.erase(it);
            else
                ++it;
        }
        if(!connectionId.isEmpty())
        {
            if(releasedControl)
                sendEvent("event.control_owner_changed", "{\"owner_connection_id\":null,\"reason\":\"connection_lost\"}");
            sendEvent("event.connection_lost", std::string("{\"connection_id\":\"") + connectionId.toStdString() + "\",\"remaining_connections\":" + std::to_string(clients.size()) + "}");
        }
        socket->deleteLater();
    });
}

void AgentServer::onTextMessage(QWebSocket* socket, const QString& message)
{
    const auto payload = message.toUtf8();
    if(payload.size() > agentMaxMessageBytes)
    {
        sendError(socket, QJsonValue(QJsonValue::Null), -32600, "JSON-RPC message exceeds 4 MiB limit");
        socket->close(QWebSocketProtocol::CloseCodeTooMuchData, QStringLiteral("message too large"));
        return;
    }
    QJsonParseError parseError{};
    const auto document = QJsonDocument::fromJson(payload, &parseError);
    if(parseError.error != QJsonParseError::NoError || !document.isObject())
    {
        sendError(socket, QJsonValue(QJsonValue::Undefined), -32600, "Invalid Request");
        return;
    }

    const auto request = document.object();
    const auto id = request.value(QStringLiteral("id"));
    const auto hasId = request.contains(QStringLiteral("id"));
    if(hasId && (!id.isString() && !id.isDouble() && !id.isNull()))
    {
        sendError(socket, QJsonValue(QJsonValue::Undefined), -32600, "id must be a string, number, or null");
        return;
    }
    if(request.value(QStringLiteral("jsonrpc")).toString() != QStringLiteral("2.0"))
    {
        if(hasId)
            sendError(socket, id, -32600, "Invalid Request");
        return;
    }

    const auto method = request.value(QStringLiteral("method")).toString();
    if(request.contains(QStringLiteral("params")) && !request.value(QStringLiteral("params")).isObject())
    {
        if(hasId)
            sendError(socket, id, -32602, "params must be an object");
        return;
    }
    const auto params = request.value(QStringLiteral("params")).toObject();
    if(method.isEmpty())
    {
        if(hasId)
            sendError(socket, id, -32600, "method is required");
        return;
    }

    // A JSON-RPC notification is executed, but never receives a response.
    // The handlers use an Undefined id to suppress the response.
    const auto requestId = hasId ? id : QJsonValue(QJsonValue::Undefined);

    if(!allowRequest(socket))
    {
        auditRequest(socket, method, requestId, QStringLiteral("rate_limited"));
        sendError(socket, requestId, -32010, "request rate limit exceeded");
        return;
    }

    if(method == QStringLiteral("session.authenticate"))
    {
        const auto token = params.value(QStringLiteral("token")).toString();
        const auto fullAccess = (authToken.isEmpty() && readonlyToken.isEmpty()) || (!authToken.isEmpty() && token == authToken);
        const auto readAccess = !readonlyToken.isEmpty() && token == readonlyToken;
        if(fullAccess || readAccess)
        {
            authenticatedClients.insert(socket);
            if(fullAccess)
                privilegedClients.insert(socket);
            else
                privilegedClients.remove(socket);
            QJsonObject result;
            result[QStringLiteral("authenticated")] = true;
            result[QStringLiteral("access")] = fullAccess ? QStringLiteral("control") : QStringLiteral("read_only");
            result[QStringLiteral("session_id")] = sessionId;
            result[QStringLiteral("connection_id")] = connectionIds.value(socket);
            auditRequest(socket, method, requestId, QStringLiteral("authenticated"));
            sendResultValue(socket, requestId, result);
        }
        else
        {
            auditRequest(socket, method, requestId, QStringLiteral("authentication_failed"));
            sendError(socket, requestId, -32003, "authentication failed");
        }
        return;
    }

    if((!authToken.isEmpty() || !readonlyToken.isEmpty()) && !authenticatedClients.contains(socket) && method != QStringLiteral("session.get"))
    {
        auditRequest(socket, method, requestId, QStringLiteral("authentication_required"));
        sendError(socket, requestId, -32003, "authentication required; call session.authenticate first");
        return;
    }

    if(agentMethodRequiresControl(method) && !privilegedClients.contains(socket))
    {
        auditRequest(socket, method, requestId, QStringLiteral("capability_denied"));
        sendError(socket, requestId, -32004, "control capability is required for this method");
        return;
    }

    if(method == QStringLiteral("debug.control_acquire"))
    {
        if(controlOwner != nullptr && controlOwner != socket)
        {
            sendError(socket, requestId, -32012, "debug control is owned by another client");
            return;
        }
        auto leaseDuration = qint64(0);
        if(params.contains(QStringLiteral("lease_ms")))
        {
            const auto value = params.value(QStringLiteral("lease_ms"));
            bool ok = value.isDouble();
            if(ok)
                leaseDuration = value.toVariant().toLongLong();
            else if(value.isString())
                leaseDuration = value.toString().toLongLong(&ok);
            if(!ok || leaseDuration < 1000 || leaseDuration > 600000)
            {
                sendError(socket, requestId, -32602, "lease_ms must be between 1000 and 600000");
                return;
            }
        }
        controlOwner = socket;
        if(params.contains(QStringLiteral("lease_ms")))
        {
            controlLeaseDurationMs = leaseDuration;
            controlLeaseDeadlineMs = QDateTime::currentMSecsSinceEpoch() + leaseDuration;
            controlLeaseTimer.start();
        }
        sendEvent("event.control_owner_changed", std::string("{\"owner_connection_id\":\"") + connectionIds.value(socket).toStdString() + "\",\"reason\":\"acquired\"}");
        QJsonObject result;
        result[QStringLiteral("acquired")] = true;
        result[QStringLiteral("owner_connection_id")] = connectionIds.value(socket);
        result[QStringLiteral("lease_ms")] = controlLeaseDurationMs;
        if(controlLeaseDeadlineMs > 0)
            result[QStringLiteral("lease_deadline_ms")] = controlLeaseDeadlineMs;
        else
            result[QStringLiteral("lease_deadline_ms")] = QJsonValue(QJsonValue::Null);
        sendResultValue(socket, requestId, result);
        return;
    }
    if(method == QStringLiteral("debug.control_renew"))
    {
        if(controlOwner != socket)
        {
            sendError(socket, requestId, -32013, "this client does not own debug control");
            return;
        }
        const auto value = params.value(QStringLiteral("lease_ms"));
        bool ok = value.isDouble();
        auto leaseDuration = ok ? value.toVariant().toLongLong() : qint64(0);
        if(!ok && value.isString())
            leaseDuration = value.toString().toLongLong(&ok);
        if(!ok || leaseDuration < 1000 || leaseDuration > 600000)
        {
            sendError(socket, requestId, -32602, "lease_ms must be between 1000 and 600000");
            return;
        }
        controlLeaseDurationMs = leaseDuration;
        controlLeaseDeadlineMs = QDateTime::currentMSecsSinceEpoch() + leaseDuration;
        controlLeaseTimer.start();
        QJsonObject result;
        result[QStringLiteral("renewed")] = true;
        result[QStringLiteral("owner_connection_id")] = connectionIds.value(socket);
        result[QStringLiteral("lease_ms")] = leaseDuration;
        result[QStringLiteral("lease_deadline_ms")] = controlLeaseDeadlineMs;
        sendResultValue(socket, requestId, result);
        return;
    }
    if(method == QStringLiteral("debug.control_release"))
    {
        if(controlOwner != socket)
        {
            sendError(socket, requestId, -32013, "this client does not own debug control");
            return;
        }
        controlOwner = nullptr;
        controlLeaseDeadlineMs = 0;
        controlLeaseDurationMs = 0;
        controlLeaseTimer.stop();
        sendEvent("event.control_owner_changed", "{\"owner_connection_id\":null,\"reason\":\"released\"}");
        QJsonObject result;
        result[QStringLiteral("released")] = true;
        sendResultValue(socket, requestId, result);
        return;
    }
    if(agentMethodRequiresControl(method))
    {
        if(controlOwner != nullptr && controlOwner != socket)
        {
            auditRequest(socket, method, requestId, QStringLiteral("control_busy"));
            sendError(socket, requestId, -32012, "debug control is owned by another client");
            return;
        }
        if(controlOwner == nullptr)
        {
            controlOwner = socket;
            sendEvent("event.control_owner_changed", std::string("{\"owner_connection_id\":\"") + connectionIds.value(socket).toStdString() + "\",\"reason\":\"auto_acquired\"}");
        }
    }

    const auto isExecutionControl = method == QStringLiteral("debug.continue")
        || method == QStringLiteral("debug.continue_until_any")
        || method == QStringLiteral("debug.continue_pass_exception")
        || method == QStringLiteral("debug.continue_swallow_exception")
        || method == QStringLiteral("debug.pause")
        || method == QStringLiteral("debug.step_into")
        || method == QStringLiteral("debug.step_over")
        || method == QStringLiteral("debug.step_out")
        || method == QStringLiteral("debug.step_into_pass_exception")
        || method == QStringLiteral("debug.step_over_pass_exception")
        || method == QStringLiteral("debug.step_out_pass_exception")
        || method == QStringLiteral("debug.run_to")
        || method == QStringLiteral("debug.run_until")
        || method == QStringLiteral("debug.run_to_user_code")
        || method == QStringLiteral("debug.skip_instruction");
    const auto isStopSensitive = isExecutionControl || method == QStringLiteral("registers.write")
        || method == QStringLiteral("code.assemble") || method == QStringLiteral("memory.write")
        || method == QStringLiteral("memory.write_many") || method == QStringLiteral("patch.apply")
        || method == QStringLiteral("patch.restore") || method == QStringLiteral("memory.protect");
    if(isStopSensitive && params.contains(QStringLiteral("stop_id")))
    {
        bool validStopId = false;
        qint64 requestedStopId = 0;
        const auto stopValue = params.value(QStringLiteral("stop_id"));
        if(stopValue.isDouble())
        {
            requestedStopId = stopValue.toVariant().toLongLong();
            validStopId = requestedStopId > 0;
        }
        else if(stopValue.isString())
            requestedStopId = stopValue.toString().toLongLong(&validStopId);
        if(!validStopId || requestedStopId < 1)
        {
            sendError(socket, requestId, -32602, "stop_id must be a positive integer");
            return;
        }
        if(currentStopId < 1 || requestedStopId != currentStopId)
        {
            sendError(socket, requestId, -32011, "stop_id is stale; refresh debug.context before controlling execution");
            return;
        }
    }

    auditRequest(socket, method, requestId, QStringLiteral("accepted"));

    if(method == QStringLiteral("debug.control_status"))
    {
        QJsonObject result;
        result[QStringLiteral("owned_by_client")] = controlOwner == socket;
        result[QStringLiteral("owner_connection_id")] = controlOwner == nullptr
            ? QJsonValue(QJsonValue::Null) : QJsonValue(connectionIds.value(controlOwner));
        result[QStringLiteral("available")] = controlOwner == nullptr || controlOwner == socket;
        result[QStringLiteral("lease_ms")] = controlLeaseDurationMs;
        if(controlLeaseDeadlineMs > 0)
        {
            result[QStringLiteral("lease_deadline_ms")] = controlLeaseDeadlineMs;
            result[QStringLiteral("lease_remaining_ms")] = std::max<qint64>(0, controlLeaseDeadlineMs - QDateTime::currentMSecsSinceEpoch());
        }
        else
        {
            result[QStringLiteral("lease_deadline_ms")] = QJsonValue(QJsonValue::Null);
            result[QStringLiteral("lease_remaining_ms")] = QJsonValue(QJsonValue::Null);
        }
        result[QStringLiteral("execution_busy")] = executionBusy;
        result[QStringLiteral("execution_command")] = executionBusy ? QJsonValue(executionCommand) : QJsonValue(QJsonValue::Null);
        result[QStringLiteral("execution_operation_id")] = executionBusy && executionOperationId > 0
            ? QJsonValue(executionOperationId) : QJsonValue(QJsonValue::Null);
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("session.get") || method == QStringLiteral("session.reconnect"))
    {
        if(method == QStringLiteral("session.reconnect") && params.contains(QStringLiteral("session_id")) && params.value(QStringLiteral("session_id")).toString() != sessionId)
        {
            sendError(socket, requestId, -32001, "session_id does not match this debug session");
            return;
        }
        if(params.contains(QStringLiteral("ack_event_seq")))
        {
            const auto value = params.value(QStringLiteral("ack_event_seq"));
            bool ok = value.isDouble();
            qint64 acknowledgement = ok ? value.toVariant().toLongLong() : 0;
            if(!ok && value.isString())
                acknowledgement = value.toString().toLongLong(&ok);
            if(!ok || acknowledgement < 0 || acknowledgement > eventSequence)
            {
                sendError(socket, requestId, -32602, "ack_event_seq must be between 0 and the current event_seq");
                return;
            }
            if(acknowledgement < eventAcknowledgements.value(socket, 0))
            {
                sendError(socket, requestId, -32602, "ack_event_seq cannot move backwards");
                return;
            }
            eventAcknowledgements[socket] = acknowledgement;
        }
        qint64 sinceOperationId = 0;
        if(params.contains(QStringLiteral("since_operation_id")))
        {
            const auto value = params.value(QStringLiteral("since_operation_id"));
            bool ok = value.isDouble();
            if(ok)
                sinceOperationId = value.toVariant().toLongLong();
            else if(value.isString())
                sinceOperationId = value.toString().toLongLong(&ok);
            if(!ok || sinceOperationId < 0)
            {
                sendError(socket, requestId, -32602, "since_operation_id must be a non-negative integer");
                return;
            }
        }
        QJsonObject result;
        result[QStringLiteral("session_id")] = sessionId;
        result[QStringLiteral("connection_id")] = connectionIds.value(socket);
        result[QStringLiteral("reconnected")] = method == QStringLiteral("session.reconnect");
        result[QStringLiteral("state")] = QString::fromStdString(stateProvider ? stateProvider() : "unknown");
        result[QStringLiteral("architecture")] = QString::fromUtf8(agentArchitecture());
        result[QStringLiteral("protocol_version")] = QStringLiteral("1.0");
        result[QStringLiteral("event_seq")] = eventSequence;
        const auto acknowledgedEventSeq = eventAcknowledgements.value(socket, 0);
        result[QStringLiteral("acknowledged_event_seq")] = acknowledgedEventSeq;
        result[QStringLiteral("unacked_event_count")] = eventSequence - acknowledgedEventSeq;
        QList<QJsonObject> recoverableOperations;
        qint64 operationFloor = 0;
        qint64 latestOperationId = 0;
        for(auto it = operationStates.constBegin(); it != operationStates.constEnd(); ++it)
        {
            const auto operationId = it.value().value(QStringLiteral("operation_id")).toVariant().toLongLong();
            if(operationId < 1)
                continue;
            latestOperationId = std::max(latestOperationId, operationId);
            if(operationFloor == 0 || operationId < operationFloor)
                operationFloor = operationId;
            const auto status = it.value().value(QStringLiteral("status")).toString();
            if(operationId > sinceOperationId && status != QStringLiteral("completed")
                && status != QStringLiteral("failed") && status != QStringLiteral("cancelled"))
                recoverableOperations.append(it.value());
        }
        std::sort(recoverableOperations.begin(), recoverableOperations.end(), [](const QJsonObject& left, const QJsonObject& right)
        {
            return left.value(QStringLiteral("operation_id")).toVariant().toLongLong()
                < right.value(QStringLiteral("operation_id")).toVariant().toLongLong();
        });
        QJsonArray recoverable;
        for(const auto& operation : std::as_const(recoverableOperations))
            recoverable.append(operation);
        result[QStringLiteral("since_operation_id")] = sinceOperationId;
        // Reconnect clients receive the in-memory operation checkpoint in the same response.
        result[QStringLiteral("recoverable_operations")] = recoverable;
        result[QStringLiteral("operation_floor")] = operationFloor > 0 ? QJsonValue(operationFloor) : QJsonValue(QJsonValue::Null);
        result[QStringLiteral("latest_operation_id")] = latestOperationId > 0 ? QJsonValue(latestOperationId) : QJsonValue(QJsonValue::Null);
        result[QStringLiteral("stop_id")] = currentStopId;
        result[QStringLiteral("control_owner_connection_id")] = controlOwner == nullptr
            ? QJsonValue(QJsonValue::Null) : QJsonValue(connectionIds.value(controlOwner));
        result[QStringLiteral("control_lease_ms")] = controlLeaseDurationMs;
        result[QStringLiteral("control_lease_deadline_ms")] = controlLeaseDeadlineMs > 0
            ? QJsonValue(controlLeaseDeadlineMs) : QJsonValue(QJsonValue::Null);
        result[QStringLiteral("execution_busy")] = executionBusy;
        result[QStringLiteral("execution_command")] = executionBusy ? QJsonValue(executionCommand) : QJsonValue(QJsonValue::Null);
        result[QStringLiteral("execution_operation_id")] = executionBusy && executionOperationId > 0
            ? QJsonValue(executionOperationId) : QJsonValue(QJsonValue::Null);
        result[QStringLiteral("access")] = privilegedClients.contains(socket) ? QStringLiteral("control") : QStringLiteral("read_only");
        QJsonArray clientCapabilities{ QStringLiteral("read") };
        if(privilegedClients.contains(socket))
            clientCapabilities.append(QStringLiteral("control"));
        result[QStringLiteral("client_capabilities")] = clientCapabilities;
        const QJsonArray serverCapabilities{
            QStringLiteral("session.get"),
            QStringLiteral("session.authenticate"),
            QStringLiteral("session.launch"),
            QStringLiteral("session.attach"),
            QStringLiteral("session.reconnect"),
            QStringLiteral("debug.control_acquire"),
            QStringLiteral("debug.control_renew"),
            QStringLiteral("debug.control_release"),
            QStringLiteral("debug.control_status"),
            QStringLiteral("session.events_since"),
            QStringLiteral("session.event_summary"),
            QStringLiteral("events.ack"),
            QStringLiteral("events.subscribe"),
            QStringLiteral("events.unsubscribe"),
            QStringLiteral("process.info"),
            QStringLiteral("process.children"),
            QStringLiteral("debug.snapshot"),
            QStringLiteral("debug.auto_triage"),
            QStringLiteral("process.terminate"),
            QStringLiteral("process.detach"),
            QStringLiteral("registers.read"),
            QStringLiteral("registers.write"),
            QStringLiteral("code.assemble"),
            QStringLiteral("memory.read"),
            QStringLiteral("memory.read_many"),
            QStringLiteral("memory.hash"),
            QStringLiteral("memory.write_many"),
            QStringLiteral("memory.search"),
            QStringLiteral("memory.search_string"),
            QStringLiteral("search.references"),
            QStringLiteral("code.analyze"),
            QStringLiteral("function.list"),
            QStringLiteral("database.save"),
            QStringLiteral("database.load"),
            QStringLiteral("database.clear"),
            QStringLiteral("memory.write"),
            QStringLiteral("memory.protect"),
            QStringLiteral("memory.map"),
            QStringLiteral("memory.pointer_chain"),
            QStringLiteral("memory.find_pointers"),
            QStringLiteral("modules.list"),
            QStringLiteral("debug.module_snapshot"),
            QStringLiteral("modules.sections"),
            QStringLiteral("modules.imports"),
            QStringLiteral("modules.exports"),
            QStringLiteral("handles.list"),
            QStringLiteral("patch.list"),
            QStringLiteral("patch.apply"),
            QStringLiteral("patch.restore"),
            QStringLiteral("annotations.get"),
            QStringLiteral("annotations.set"),
            QStringLiteral("annotations.list"),
            QStringLiteral("connections.list"),
            QStringLiteral("seh.list"),
            QStringLiteral("modules.pe"),
            QStringLiteral("windows.list"),
            QStringLiteral("heaps.list"),
            QStringLiteral("plugin.list"),
            QStringLiteral("plugin.capabilities"),
            QStringLiteral("plugin.command_execute"),
            QStringLiteral("breakpoint.list"),
            QStringLiteral("breakpoint.remove"),
            QStringLiteral("breakpoint.create"),
            QStringLiteral("breakpoint.batch"),
            QStringLiteral("breakpoint.enable"),
            QStringLiteral("breakpoint.disable"),
            QStringLiteral("breakpoint.delete"),
            QStringLiteral("breakpoint.update"),
            QStringLiteral("breakpoint.hit_count_reset"),
            QStringLiteral("symbols.lookup"),
            QStringLiteral("symbols.source_lookup"),
            QStringLiteral("symbols.source_lookup_many"),
            QStringLiteral("symbols.source_address"),
            QStringLiteral("symbols.load"),
            QStringLiteral("symbols.download"),
            QStringLiteral("symbols.unload"),
            QStringLiteral("disassemble"),
            QStringLiteral("stack.read"),
            QStringLiteral("debug.stack_trace"),
            QStringLiteral("debug.stack_frame"),
            QStringLiteral("debug.control_flow"),
            QStringLiteral("threads.list"),
            QStringLiteral("threads.context"),
            QStringLiteral("threads.select"),
            QStringLiteral("threads.suspend"),
            QStringLiteral("threads.resume"),
            QStringLiteral("threads.suspend_all"),
            QStringLiteral("threads.resume_all"),
            QStringLiteral("threads.set_name"),
            QStringLiteral("threads.set_priority"),
            QStringLiteral("debug.context"),
            QStringLiteral("evaluate"),
            QStringLiteral("evaluate_many"),
            QStringLiteral("watch.create"),
            QStringLiteral("watch.update"),
            QStringLiteral("watch.delete"),
            QStringLiteral("watch.list"),
            QStringLiteral("watch.evaluate"),
            QStringLiteral("debug.execute_command"),
            QStringLiteral("debug.continue"),
            QStringLiteral("debug.pause"),
            QStringLiteral("debug.step_into"),
            QStringLiteral("debug.step_over"),
            QStringLiteral("debug.step_out"),
            QStringLiteral("debug.run_to"),
            QStringLiteral("debug.run_until"),
            QStringLiteral("debug.minidump"),
            QStringLiteral("debug.exception_dump_policy"),
            QStringLiteral("debug.last_exception"),
            QStringLiteral("debug.stop_history"),
            QStringLiteral("debug.stop_diff"),
            QStringLiteral("debug.restart"),
            QStringLiteral("debug.continue_pass_exception"),
            QStringLiteral("debug.continue_swallow_exception"),
            QStringLiteral("debug.step_into_pass_exception"),
            QStringLiteral("debug.step_over_pass_exception"),
            QStringLiteral("debug.step_out_pass_exception"),
            QStringLiteral("debug.run_to_user_code"),
            QStringLiteral("debug.skip_instruction"),
            QStringLiteral("debug.trace_start"),
            QStringLiteral("debug.trace_stop"),
            QStringLiteral("debug.trace_until"),
            QStringLiteral("debug.coverage.get"),
            QStringLiteral("debug.coverage.summary"),
            QStringLiteral("debug.trace_records"),
            QStringLiteral("debug.operation_status"),
            QStringLiteral("debug.operation_history"),
            QStringLiteral("debug.operation_claim"),
            QStringLiteral("debug.cancel"),
            QStringLiteral("script.load"),
            QStringLiteral("script.execute"),
            QStringLiteral("script.run"),
            QStringLiteral("script.abort"),
            QStringLiteral("script.cancel"),
            QStringLiteral("script.pause"),
            QStringLiteral("script.resume"),
            QStringLiteral("script.status"),
            QStringLiteral("debug.wait_for"),
            QStringLiteral("debug.wait_for_any"),
            QStringLiteral("debug.continue_until_any"),
            QStringLiteral("debug.wait_cancel"),
            QStringLiteral("breakpoint.set"),
            QStringLiteral("session.close")
        };
        QJsonObject serverCapabilityVersions;
        for(const auto& capability : serverCapabilities)
            serverCapabilityVersions[capability.toString()] = 1;
        result[QStringLiteral("server_capabilities")] = serverCapabilities;
        result[QStringLiteral("server_capability_versions")] = serverCapabilityVersions;
        result[QStringLiteral("capability_schema_version")] = 1;
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("events.ack"))
    {
        const auto value = params.value(QStringLiteral("event_seq"));
        bool ok = value.isDouble();
        qint64 acknowledgement = ok ? value.toVariant().toLongLong() : 0;
        if(!ok && value.isString())
            acknowledgement = value.toString().toLongLong(&ok);
        if(!ok || acknowledgement < 0 || acknowledgement > eventSequence)
        {
            sendError(socket, requestId, -32602, "event_seq must be between 0 and the current event_seq");
            return;
        }
        if(acknowledgement < eventAcknowledgements.value(socket, 0))
        {
            sendError(socket, requestId, -32602, "event_seq cannot move backwards");
            return;
        }
        eventAcknowledgements[socket] = acknowledgement;
        qint64 oldestEventSeq = eventSequence + 1;
        if(!eventHistory.isEmpty())
            oldestEventSeq = eventHistory.first().value(QStringLiteral("params")).toObject()
                .value(QStringLiteral("event_seq")).toVariant().toLongLong();
        QJsonObject result;
        result[QStringLiteral("acknowledged_event_seq")] = acknowledgement;
        result[QStringLiteral("event_seq")] = eventSequence;
        result[QStringLiteral("unacked_event_count")] = eventSequence - acknowledgement;
        result[QStringLiteral("oldest_event_seq")] = oldestEventSeq;
        result[QStringLiteral("history_truncated")] = !eventHistory.isEmpty() && acknowledgement + 1 < oldestEventSeq;
        result[QStringLiteral("replay_from_event_seq")] = std::max<qint64>(acknowledgement, oldestEventSeq - 1);
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("session.events_since"))
    {
        const auto since = params.value(QStringLiteral("event_seq")).toVariant().toLongLong();
        if(since < 0)
        {
            sendError(socket, requestId, -32602, "event_seq must be non-negative");
            return;
        }
        QJsonArray events;
        auto historyTruncated = false;
        if(!eventHistory.isEmpty())
        {
            const auto oldest = eventHistory.first().value(QStringLiteral("params")).toObject().value(QStringLiteral("event_seq")).toVariant().toLongLong();
            historyTruncated = since + 1 < oldest;
        }
        for(const auto& event : eventHistory)
        {
            if(event.value(QStringLiteral("params")).toObject().value(QStringLiteral("event_seq")).toVariant().toLongLong() > since)
                events.append(event);
        }
        QJsonObject result;
        result[QStringLiteral("from_event_seq")] = since;
        result[QStringLiteral("to_event_seq")] = eventSequence;
        result[QStringLiteral("history_truncated")] = historyTruncated;
        result[QStringLiteral("events")] = events;
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("session.event_summary"))
    {
        const auto since = params.value(QStringLiteral("event_seq")).toVariant().toLongLong();
        const auto until = params.contains(QStringLiteral("until_event_seq"))
            ? params.value(QStringLiteral("until_event_seq")).toVariant().toLongLong() : eventSequence;
        if(since < 0 || until < since)
        {
            sendError(socket, requestId, -32602, "event_seq range is invalid");
            return;
        }
        QSet<QString> filter;
        if(params.value(QStringLiteral("methods")).isArray())
        {
            for(const auto& methodValue : params.value(QStringLiteral("methods")).toArray())
            {
                if(methodValue.isString() && !methodValue.toString().isEmpty())
                    filter.insert(methodValue.toString());
            }
        }
        QHash<QString, int> counts;
        qint64 first = 0;
        qint64 last = 0;
        int total = 0;
        auto historyTruncated = false;
        if(!eventHistory.isEmpty())
        {
            const auto oldest = eventHistory.first().value(QStringLiteral("params")).toObject()
                .value(QStringLiteral("event_seq")).toVariant().toLongLong();
            historyTruncated = since + 1 < oldest;
        }
        for(const auto& event : std::as_const(eventHistory))
        {
            const auto eventParams = event.value(QStringLiteral("params")).toObject();
            const auto sequence = eventParams.value(QStringLiteral("event_seq")).toVariant().toLongLong();
            const auto methodName = event.value(QStringLiteral("method")).toString();
            if(sequence <= since || sequence > until || (!filter.isEmpty() && !filter.contains(methodName)))
                continue;
            if(first == 0)
                first = sequence;
            last = sequence;
            ++total;
            counts[methodName] = counts.value(methodName, 0) + 1;
        }
        QJsonObject countObject;
        for(auto it = counts.constBegin(); it != counts.constEnd(); ++it)
            countObject[it.key()] = it.value();
        QJsonObject result;
        result[QStringLiteral("from_event_seq")] = since;
        result[QStringLiteral("to_event_seq")] = until;
        result[QStringLiteral("history_truncated")] = historyTruncated;
        result[QStringLiteral("event_count")] = total;
        result[QStringLiteral("first_event_seq")] = first == 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(first);
        result[QStringLiteral("last_event_seq")] = last == 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(last);
        result[QStringLiteral("counts")] = countObject;
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("debug.last_exception"))
    {
        QJsonObject result;
        result[QStringLiteral("found")] = false;
        for(auto eventIt = eventHistory.crbegin(); eventIt != eventHistory.crend(); ++eventIt)
        {
            if(eventIt->value(QStringLiteral("method")).toString() != QStringLiteral("event.exception"))
                continue;
            result[QStringLiteral("found")] = true;
            result[QStringLiteral("event")] = *eventIt;
            const auto exceptionSequence = eventIt->value(QStringLiteral("params")).toObject()
                .value(QStringLiteral("event_seq")).toVariant().toLongLong();
            for(auto dumpIt = eventHistory.crbegin(); dumpIt != eventHistory.crend(); ++dumpIt)
            {
                if(dumpIt->value(QStringLiteral("method")).toString() != QStringLiteral("event.exception_dump_scheduled"))
                    continue;
                const auto dumpSequence = dumpIt->value(QStringLiteral("params")).toObject()
                    .value(QStringLiteral("event_seq")).toVariant().toLongLong();
                if(dumpSequence > exceptionSequence)
                {
                    result[QStringLiteral("dump_event")] = *dumpIt;
                    break;
                }
            }
            break;
        }
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("debug.stop_history"))
    {
        auto limit = params.contains(QStringLiteral("limit"))
            ? params.value(QStringLiteral("limit")).toInt()
            : 16;
        if(limit < 1 || limit > 64)
        {
            sendError(socket, requestId, -32602, "limit must be between 1 and 64");
            return;
        }
        const auto afterStopId = params.value(QStringLiteral("after_stop_id")).toVariant().toLongLong();
        if(afterStopId < 0)
        {
            sendError(socket, requestId, -32602, "after_stop_id must be non-negative");
            return;
        }
        QJsonArray stops;
        for(auto it = eventHistory.crbegin(); it != eventHistory.crend() && stops.size() < limit; ++it)
        {
            const auto methodName = it->value(QStringLiteral("method")).toString();
            if(methodName != QStringLiteral("event.initial_break")
                && methodName != QStringLiteral("event.breakpoint_hit")
                && methodName != QStringLiteral("event.debug_stopped")
                && methodName != QStringLiteral("event.exception"))
                continue;
            const auto stopId = it->value(QStringLiteral("params")).toObject()
                .value(QStringLiteral("stop_id")).toVariant().toLongLong();
            if(stopId <= afterStopId)
                continue;
            stops.prepend(*it);
        }
        QJsonObject result;
        result[QStringLiteral("stops")] = stops;
        result[QStringLiteral("count")] = stops.size();
        result[QStringLiteral("after_stop_id")] = afterStopId;
        result[QStringLiteral("latest_stop_id")] = currentStopId;
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("debug.stop_diff"))
    {
        const auto readStopId = [&](const QString& name, qint64 defaultValue, qint64& value)
        {
            if(!params.contains(name))
            {
                value = defaultValue;
                return true;
            }
            const auto input = params.value(name);
            bool ok = false;
            if(input.isDouble())
            {
                value = input.toVariant().toLongLong();
                ok = true;
            }
            else if(input.isString())
                value = input.toString().toLongLong(&ok);
            return ok && value > 0;
        };

        QList<QJsonObject> stopEvents;
        QSet<qint64> seenStopIds;
        for(const auto& event : std::as_const(eventHistory))
        {
            const auto methodName = event.value(QStringLiteral("method")).toString();
            if(methodName != QStringLiteral("event.initial_break")
                && methodName != QStringLiteral("event.breakpoint_hit")
                && methodName != QStringLiteral("event.debug_stopped")
                && methodName != QStringLiteral("event.exception"))
                continue;
            const auto eventParams = event.value(QStringLiteral("params")).toObject();
            const auto stopId = eventParams.value(QStringLiteral("stop_id")).toVariant().toLongLong();
            if(stopId < 1 || !eventParams.value(QStringLiteral("registers")).isObject())
                continue;
            if(seenStopIds.contains(stopId))
            {
                for(auto it = stopEvents.begin(); it != stopEvents.end(); ++it)
                {
                    if(it->value(QStringLiteral("params")).toObject().value(QStringLiteral("stop_id")).toVariant().toLongLong() == stopId)
                    {
                        *it = event;
                        break;
                    }
                }
            }
            else
            {
                seenStopIds.insert(stopId);
                stopEvents.append(event);
            }
        }

        qint64 toStopId = 0;
        qint64 fromStopId = 0;
        if(!readStopId(QStringLiteral("to_stop_id"), stopEvents.isEmpty() ? 0
                       : stopEvents.last().value(QStringLiteral("params")).toObject().value(QStringLiteral("stop_id")).toVariant().toLongLong(), toStopId)
            || !readStopId(QStringLiteral("from_stop_id"), 0, fromStopId))
        {
            sendError(socket, requestId, -32602, "stop ids must be positive integers");
            return;
        }
        int toIndex = -1;
        for(int i = 0; i < stopEvents.size(); ++i)
        {
            const auto id = stopEvents[i].value(QStringLiteral("params")).toObject().value(QStringLiteral("stop_id")).toVariant().toLongLong();
            if(id == toStopId)
                toIndex = i;
        }
        if(toIndex < 0)
        {
            sendError(socket, requestId, -32012, "to_stop_id was not found in event history");
            return;
        }
        if(fromStopId == 0)
        {
            if(toIndex == 0)
            {
                sendError(socket, requestId, -32012, "a previous stop is not available");
                return;
            }
            fromStopId = stopEvents[toIndex - 1].value(QStringLiteral("params")).toObject()
                .value(QStringLiteral("stop_id")).toVariant().toLongLong();
        }
        int fromIndex = -1;
        for(int i = 0; i < stopEvents.size(); ++i)
        {
            const auto id = stopEvents[i].value(QStringLiteral("params")).toObject().value(QStringLiteral("stop_id")).toVariant().toLongLong();
            if(id == fromStopId)
                fromIndex = i;
        }
        if(fromIndex < 0 || fromIndex >= toIndex)
        {
            sendError(socket, requestId, -32602, "from_stop_id must identify an earlier stop");
            return;
        }
        const auto fromParams = stopEvents[fromIndex].value(QStringLiteral("params")).toObject();
        const auto toParams = stopEvents[toIndex].value(QStringLiteral("params")).toObject();
        const auto fromRegisters = fromParams.value(QStringLiteral("registers")).toObject();
        const auto toRegisters = toParams.value(QStringLiteral("registers")).toObject();
        QSet<QString> registerNames;
        for(auto it = fromRegisters.constBegin(); it != fromRegisters.constEnd(); ++it)
            registerNames.insert(it.key());
        for(auto it = toRegisters.constBegin(); it != toRegisters.constEnd(); ++it)
            registerNames.insert(it.key());
        QJsonObject changed;
        for(const auto& name : std::as_const(registerNames))
        {
            const auto before = fromRegisters.value(name);
            const auto after = toRegisters.value(name);
            if(before == after)
                continue;
            QJsonObject values;
            values[QStringLiteral("from")] = before;
            values[QStringLiteral("to")] = after;
            changed[name] = values;
        }
        QJsonObject result;
        result[QStringLiteral("from_stop_id")] = fromStopId;
        result[QStringLiteral("to_stop_id")] = toStopId;
        result[QStringLiteral("changed")] = changed;
        result[QStringLiteral("changed_count")] = changed.size();
        result[QStringLiteral("from_event")] = stopEvents[fromIndex];
        result[QStringLiteral("to_event")] = stopEvents[toIndex];
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("events.subscribe") || method == QStringLiteral("events.unsubscribe"))
    {
        if(method == QStringLiteral("events.subscribe") && !params.value(QStringLiteral("events")).isArray())
        {
            sendError(socket, requestId, -32602, "events must be an array of event names");
            return;
        }
        if(params.contains(QStringLiteral("events")) && !params.value(QStringLiteral("events")).isArray())
        {
            sendError(socket, requestId, -32602, "events must be an array of event names");
            return;
        }
        qint64 threadFilter = eventSubscriptionThreadIds.value(socket, -1);
        if(params.contains(QStringLiteral("thread_id")))
        {
            const auto value = params.value(QStringLiteral("thread_id"));
            bool ok = false;
            if(value.isNull())
                threadFilter = -1;
            else if(value.isDouble())
            {
                threadFilter = value.toVariant().toLongLong();
                ok = true;
            }
            else if(value.isString())
                threadFilter = value.toString().toLongLong(&ok);
            if(!value.isNull() && (!ok || threadFilter < 1))
            {
                sendError(socket, requestId, -32602, "thread_id must be a positive integer or null");
                return;
            }
        }
        qint64 operationFilter = eventSubscriptionOperationIds.value(socket, -1);
        if(params.contains(QStringLiteral("operation_id")))
        {
            const auto value = params.value(QStringLiteral("operation_id"));
            bool ok = false;
            if(value.isNull())
                operationFilter = -1;
            else if(value.isDouble())
            {
                operationFilter = value.toVariant().toLongLong();
                ok = true;
            }
            else if(value.isString())
                operationFilter = value.toString().toLongLong(&ok);
            if(!value.isNull() && (!ok || operationFilter < 1))
            {
                sendError(socket, requestId, -32602, "operation_id must be a positive integer or null");
                return;
            }
        }
        auto addressFilter = eventSubscriptionAddresses.value(socket);
        if(params.contains(QStringLiteral("address")))
        {
            const auto value = params.value(QStringLiteral("address"));
            if(value.isNull())
                addressFilter.clear();
            else if(value.isString())
                addressFilter = value.toString();
            else
            {
                sendError(socket, requestId, -32602, "address must be a string or null");
                return;
            }
        }
        auto kindFilter = eventSubscriptionKinds.value(socket);
        if(params.contains(QStringLiteral("kind")))
        {
            const auto value = params.value(QStringLiteral("kind"));
            if(value.isNull())
                kindFilter.clear();
            else if(value.isString())
                kindFilter = value.toString();
            else
            {
                sendError(socket, requestId, -32602, "kind must be a string or null");
                return;
            }
        }
        auto& subscriptions = eventSubscriptions[socket];
        if(method == QStringLiteral("events.subscribe"))
        {
            const auto events = params.value(QStringLiteral("events")).toArray();
            if(events.size() > 64)
            {
                sendError(socket, requestId, -32602, "at most 64 event names may be subscribed");
                return;
            }
            for(const auto& event : events)
            {
                if(!event.isString() || event.toString().isEmpty())
                {
                    sendError(socket, requestId, -32602, "events must contain non-empty strings");
                    return;
                }
            }
            subscriptions.clear();
            for(const auto& event : events)
                subscriptions.insert(event.toString());
            eventSubscriptionThreadIds[socket] = threadFilter;
            eventSubscriptionOperationIds[socket] = operationFilter;
            eventSubscriptionAddresses[socket] = addressFilter;
            eventSubscriptionKinds[socket] = kindFilter;
        }
        else if(!params.contains(QStringLiteral("events")))
        {
            subscriptions.clear();
            eventSubscriptionThreadIds[socket] = -1;
            eventSubscriptionOperationIds[socket] = -1;
            eventSubscriptionAddresses[socket].clear();
            eventSubscriptionKinds[socket].clear();
        }
        else
        {
            const auto events = params.value(QStringLiteral("events")).toArray();
            for(const auto& event : events)
            {
                if(!event.isString() || event.toString().isEmpty())
                {
                    sendError(socket, requestId, -32602, "events must contain non-empty strings");
                    return;
                }
                subscriptions.remove(event.toString());
            }
        }
        QJsonArray subscribed;
        for(const auto& event : subscriptions)
            subscribed.append(event);
        QJsonObject result;
        result[QStringLiteral("subscribed")] = subscribed;
        result[QStringLiteral("all_events")] = subscriptions.isEmpty() || subscriptions.contains(QStringLiteral("*"));
        const auto activeThreadFilter = eventSubscriptionThreadIds.value(socket, -1);
        result[QStringLiteral("thread_id")] = activeThreadFilter < 1
            ? QJsonValue(QJsonValue::Null) : QJsonValue(activeThreadFilter);
        const auto activeOperationFilter = eventSubscriptionOperationIds.value(socket, -1);
        result[QStringLiteral("operation_id")] = activeOperationFilter < 0
            ? QJsonValue(QJsonValue::Null) : QJsonValue(activeOperationFilter);
        const auto activeAddressFilter = eventSubscriptionAddresses.value(socket);
        result[QStringLiteral("address")] = activeAddressFilter.isEmpty()
            ? QJsonValue(QJsonValue::Null) : QJsonValue(activeAddressFilter);
        const auto activeKindFilter = eventSubscriptionKinds.value(socket);
        result[QStringLiteral("kind")] = activeKindFilter.isEmpty()
            ? QJsonValue(QJsonValue::Null) : QJsonValue(activeKindFilter);
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("debug.module_snapshot"))
    {
        if(!inspectionHandler)
        {
            sendError(socket, requestId, -32008, "inspection handler is unavailable");
            return;
        }
        const auto module = params.value(QStringLiteral("module")).toString();
        if(module.isEmpty())
        {
            sendError(socket, requestId, -32602, "module is required");
            return;
        }
        const auto strict = params.value(QStringLiteral("strict")).toBool(false);
        QJsonObject snapshot;
        snapshot[QStringLiteral("module")] = module;
        const QStringList parts{QStringLiteral("sections"), QStringLiteral("imports"), QStringLiteral("exports"), QStringLiteral("pe")};
        for(const auto& part : parts)
        {
            auto partParams = params;
            partParams[QStringLiteral("module")] = module;
            std::string captured;
            std::string captureError;
            if(!inspectionHandler((QStringLiteral("modules.") + part).toStdString(), partParams, captured, captureError))
            {
                if(strict)
                {
                    sendError(socket, requestId, -32004, captureError.empty() ? "module snapshot failed" : captureError);
                    return;
                }
                QJsonObject unavailable;
                unavailable[QStringLiteral("available")] = false;
                unavailable[QStringLiteral("error")] = QString::fromStdString(captureError);
                snapshot[part] = unavailable;
                continue;
            }
            const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(captured));
            if(!document.isObject())
            {
                sendError(socket, requestId, -32004, "module inspection returned invalid JSON");
                return;
            }
            snapshot[part] = document.object();
        }
        snapshot[QStringLiteral("captured_at")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        sendResultValue(socket, requestId, snapshot);
    }
    else if(method == QStringLiteral("debug.auto_triage"))
    {
        if(!inspectionHandler)
        {
            sendError(socket, requestId, -32008, "inspection handler is unavailable");
            return;
        }
        auto recentLimit = params.value(QStringLiteral("recent_events")).toInt(16);
        if(recentLimit < 0 || recentLimit > 64)
        {
            sendError(socket, requestId, -32602, "recent_events must be between 0 and 64");
            return;
        }
        const auto recentOperationLimit = params.contains(QStringLiteral("recent_operations"))
            ? params.value(QStringLiteral("recent_operations")).toInt()
            : 8;
        if(recentOperationLimit < 0 || recentOperationLimit > 64)
        {
            sendError(socket, requestId, -32602, "recent_operations must be between 0 and 64");
            return;
        }
        const auto strict = params.value(QStringLiteral("strict")).toBool(false);
        QJsonObject triage;
        triage[QStringLiteral("schema")] = 1;
        auto capture = [&](const QString& name, const QString& inspectionMethod, const QJsonObject& inspectionParams, bool required)
        {
            std::string captured;
            std::string captureError;
            if(!inspectionHandler(inspectionMethod.toStdString(), inspectionParams, captured, captureError))
            {
                if(required || strict)
                {
                    sendError(socket, requestId, -32004, captureError.empty() ? "triage inspection failed" : captureError);
                    return false;
                }
                QJsonObject unavailable;
                unavailable[QStringLiteral("available")] = false;
                unavailable[QStringLiteral("error")] = QString::fromStdString(captureError);
                triage[name] = unavailable;
                return true;
            }
            const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(captured));
            if(!document.isObject())
            {
                sendError(socket, requestId, -32004, "triage inspection returned invalid JSON");
                return false;
            }
            triage[name] = document.object();
            return true;
        };
        if(!capture(QStringLiteral("context"), QStringLiteral("debug.context"), params, true)
            || !capture(QStringLiteral("stack_trace"), QStringLiteral("debug.stack_trace"), params, false)
            || !capture(QStringLiteral("threads"), QStringLiteral("threads.list"), params, false)
            || !capture(QStringLiteral("modules"), QStringLiteral("modules.list"), params, false))
            return;
        auto instructionParams = params;
        const auto instructionCount = params.value(QStringLiteral("instruction_count")).toInt(8);
        if(instructionCount < 1 || instructionCount > 64)
        {
            sendError(socket, requestId, -32602, "instruction_count must be between 1 and 64");
            return;
        }
        const auto contextObject = triage.value(QStringLiteral("context")).toObject();
        const auto contextRegisters = contextObject.value(QStringLiteral("registers")).toObject();
        const auto cip = contextRegisters.value(QStringLiteral("cip"));
        if(cip.isString())
        {
            instructionParams[QStringLiteral("address")] = cip;
            instructionParams[QStringLiteral("count")] = instructionCount;
            if(!capture(QStringLiteral("instruction"), QStringLiteral("disassemble"), instructionParams, false))
                return;
            QJsonObject sourceParams;
            sourceParams[QStringLiteral("address")] = cip;
            if(!capture(QStringLiteral("source"), QStringLiteral("symbols.source_lookup"), sourceParams, false))
                return;
            QJsonObject annotationParams;
            annotationParams[QStringLiteral("address")] = cip;
            if(!capture(QStringLiteral("annotations"), QStringLiteral("annotations.get"), annotationParams, false))
                return;
        }
        auto stackParams = params;
        stackParams[QStringLiteral("size")] = params.value(QStringLiteral("stack_size")).toInt(256);
        if(!capture(QStringLiteral("stack"), QStringLiteral("stack.read"), stackParams, false))
            return;
        QJsonArray recent;
        QHash<QString, int> counts;
        const auto begin = eventHistory.size() > recentLimit ? eventHistory.size() - recentLimit : 0;
        for(int i = begin; i < eventHistory.size(); ++i)
        {
            recent.append(eventHistory[i]);
            const auto name = eventHistory[i].value(QStringLiteral("method")).toString();
            counts[name] = counts.value(name, 0) + 1;
        }
        QJsonObject countObject;
        for(auto it = counts.constBegin(); it != counts.constEnd(); ++it)
            countObject[it.key()] = it.value();
        triage[QStringLiteral("recent_events")] = recent;
        triage[QStringLiteral("recent_event_counts")] = countObject;
        for(auto it = eventHistory.crbegin(); it != eventHistory.crend(); ++it)
        {
            const auto eventName = it->value(QStringLiteral("method")).toString();
            if(eventName != QStringLiteral("event.initial_break")
                && eventName != QStringLiteral("event.breakpoint_hit")
                && eventName != QStringLiteral("event.debug_stopped")
                && eventName != QStringLiteral("event.exception"))
                continue;
            const auto eventParams = it->value(QStringLiteral("params")).toObject();
            const auto reason = eventParams.value(QStringLiteral("reason"));
            triage[QStringLiteral("stop_reason")] = reason.isString() && !reason.toString().isEmpty()
                ? reason : eventName;
            triage[QStringLiteral("stop_event")] = *it;
            break;
        }
        QJsonObject exceptionObject;
        for(auto it = eventHistory.crbegin(); it != eventHistory.crend(); ++it)
        {
            if(it->value(QStringLiteral("method")).toString() != QStringLiteral("event.exception"))
                continue;
            const auto exceptionParams = it->value(QStringLiteral("params")).toObject();
            exceptionObject = exceptionParams;
            triage[QStringLiteral("exception")] = exceptionParams;
            for(const auto& field : { QStringLiteral("code"), QStringLiteral("address"),
                                      QStringLiteral("thread_id"), QStringLiteral("event_seq") })
            {
                if(exceptionParams.contains(field))
                    triage[QStringLiteral("exception_") + field] = exceptionParams.value(field);
            }
            break;
        }
        const auto exceptionAddress = exceptionObject.value(QStringLiteral("address"));
        if(exceptionAddress.isString())
        {
            QJsonObject sourceParams;
            sourceParams[QStringLiteral("address")] = exceptionAddress;
            if(!capture(QStringLiteral("exception_source"), QStringLiteral("symbols.source_lookup"), sourceParams, false))
                return;
        }
        QList<QJsonObject> recentOperations;
        for(auto it = operationStates.constBegin(); it != operationStates.constEnd(); ++it)
            recentOperations.append(it.value());
        std::sort(recentOperations.begin(), recentOperations.end(), [](const QJsonObject& left, const QJsonObject& right)
        {
            return left.value(QStringLiteral("operation_id")).toVariant().toLongLong()
                < right.value(QStringLiteral("operation_id")).toVariant().toLongLong();
        });
        if(recentOperations.size() > recentOperationLimit)
            recentOperations = recentOperations.mid(recentOperations.size() - recentOperationLimit);
        QJsonArray recentOperationArray;
        for(const auto& operation : std::as_const(recentOperations))
            recentOperationArray.append(operation);
        triage[QStringLiteral("recent_operations")] = recentOperationArray;
        if(triage.value(QStringLiteral("context")).isObject())
            triage[QStringLiteral("stop_id")] = triage.value(QStringLiteral("context")).toObject().value(QStringLiteral("stop_id"));
        triage[QStringLiteral("captured_at")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        sendResultValue(socket, requestId, triage);
    }
    else if(method == QStringLiteral("debug.snapshot"))
    {
        if(!inspectionHandler)
        {
            sendError(socket, requestId, -32008, "inspection handler is unavailable");
            return;
        }
        const auto strict = params.value(QStringLiteral("strict")).toBool(false);
        QSet<QString> requested;
        if(params.value(QStringLiteral("include")).isArray())
        {
            for(const auto& value : params.value(QStringLiteral("include")).toArray())
            {
                if(value.isString())
                    requested.insert(value.toString());
            }
        }
        if(requested.isEmpty())
            requested = {QStringLiteral("context"), QStringLiteral("registers"), QStringLiteral("threads"), QStringLiteral("modules"), QStringLiteral("stack"), QStringLiteral("stack_trace"), QStringLiteral("source")};
        QJsonObject snapshot;
        snapshot[QStringLiteral("schema")] = 1;
        auto capture = [&](const QString& name, const QString& inspectionMethod, const QJsonObject& inspectionParams, bool required)
        {
            if(!requested.contains(name))
                return true;
            std::string captured;
            std::string captureError;
            if(!inspectionHandler(inspectionMethod.toStdString(), inspectionParams, captured, captureError))
            {
                if(required || strict)
                {
                    sendError(socket, requestId, -32004, captureError.empty() ? "snapshot inspection failed" : captureError);
                    return false;
                }
                QJsonObject unavailable;
                unavailable[QStringLiteral("available")] = false;
                unavailable[QStringLiteral("error")] = QString::fromStdString(captureError);
                snapshot[name] = unavailable;
                return true;
            }
            const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(captured));
            if(!document.isObject())
            {
                sendError(socket, requestId, -32004, "snapshot inspection returned invalid JSON");
                return false;
            }
            snapshot[name] = document.object();
            return true;
        };
        if(!capture(QStringLiteral("context"), QStringLiteral("debug.context"), params, true)
            || !capture(QStringLiteral("registers"), QStringLiteral("registers.read"), params, true)
            || !capture(QStringLiteral("threads"), QStringLiteral("threads.list"), params, false)
            || !capture(QStringLiteral("modules"), QStringLiteral("modules.list"), params, false)
            || !capture(QStringLiteral("breakpoints"), QStringLiteral("breakpoint.list"), params, false))
            return;
        if(requested.contains(QStringLiteral("instruction")))
        {
            const auto instructionCount = params.value(QStringLiteral("instruction_count")).toInt(8);
            if(instructionCount < 1 || instructionCount > 64)
            {
                sendError(socket, requestId, -32602, "instruction_count must be between 1 and 64");
                return;
            }
            const auto contextObject = snapshot.value(QStringLiteral("context")).toObject();
            const auto cip = contextObject.value(QStringLiteral("registers")).toObject().value(QStringLiteral("cip"));
            if(cip.isString())
            {
                QJsonObject instructionParams = params;
                instructionParams[QStringLiteral("address")] = cip;
                instructionParams[QStringLiteral("count")] = instructionCount;
                if(!capture(QStringLiteral("instruction"), QStringLiteral("disassemble"), instructionParams, false))
                    return;
            }
        }
        if(requested.contains(QStringLiteral("source")))
        {
            const auto contextObject = snapshot.value(QStringLiteral("context")).toObject();
            const auto cip = contextObject.value(QStringLiteral("registers")).toObject().value(QStringLiteral("cip"));
            if(cip.isString())
            {
                QJsonObject sourceParams;
                sourceParams[QStringLiteral("address")] = cip;
                if(!capture(QStringLiteral("source"), QStringLiteral("symbols.source_lookup"), sourceParams, false))
                    return;
            }
        }
        if(requested.contains(QStringLiteral("annotations")))
        {
            auto annotationAddress = params.value(QStringLiteral("address")).toString();
            if(annotationAddress.isEmpty())
            {
                const auto contextObject = snapshot.value(QStringLiteral("context")).toObject();
                annotationAddress = contextObject.value(QStringLiteral("registers")).toObject()
                    .value(QStringLiteral("cip")).toString();
            }
            if(annotationAddress.isEmpty())
            {
                if(strict)
                {
                    sendError(socket, requestId, -32004, "snapshot annotations require a paused context or address");
                    return;
                }
                QJsonObject unavailable;
                unavailable[QStringLiteral("available")] = false;
                unavailable[QStringLiteral("error")] = QStringLiteral("snapshot annotations require a paused context or address");
                snapshot[QStringLiteral("annotations")] = unavailable;
            }
            else
            {
                QJsonObject annotationParams;
                annotationParams[QStringLiteral("address")] = annotationAddress;
                if(!capture(QStringLiteral("annotations"), QStringLiteral("annotations.get"), annotationParams, false))
                    return;
            }
        }
        if(requested.contains(QStringLiteral("stack")))
        {
            auto stackParams = params;
            const auto stackSize = params.value(QStringLiteral("stack_size")).toInt(256);
            if(stackSize < 1 || stackSize > 4096)
            {
                sendError(socket, requestId, -32602, "stack_size must be between 1 and 4096");
                return;
            }
            stackParams[QStringLiteral("size")] = stackSize;
            if(!capture(QStringLiteral("stack"), QStringLiteral("stack.read"), stackParams, false))
                return;
        }
        if(!capture(QStringLiteral("stack_trace"), QStringLiteral("debug.stack_trace"), params, false))
            return;
        if(requested.contains(QStringLiteral("thread_contexts")))
        {
            QJsonObject threadsResult;
            auto threadContextsUnavailable = false;
            if(snapshot.value(QStringLiteral("threads")).isObject())
                threadsResult = snapshot.value(QStringLiteral("threads")).toObject();
            else
            {
                std::string captured;
                std::string captureError;
                if(!inspectionHandler("threads.list", params, captured, captureError))
                {
                    if(strict)
                    {
                        sendError(socket, requestId, -32004, captureError.empty() ? "thread list inspection failed" : captureError);
                        return;
                    }
                    QJsonObject unavailable;
                    unavailable[QStringLiteral("available")] = false;
                    unavailable[QStringLiteral("error")] = QString::fromStdString(captureError);
                    snapshot[QStringLiteral("thread_contexts")] = unavailable;
                    threadContextsUnavailable = true;
                }
                if(!threadContextsUnavailable)
                {
                    const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(captured));
                    if(!document.isObject())
                    {
                        sendError(socket, requestId, -32004, "thread list inspection returned invalid JSON");
                        return;
                    }
                    threadsResult = document.object();
                }
            }
            if(!threadContextsUnavailable)
            {
                const auto threadValues = threadsResult.value(QStringLiteral("threads"));
                if(!threadValues.isArray())
                {
                    if(strict)
                    {
                        sendError(socket, requestId, -32004, "thread list inspection returned no threads array");
                        return;
                    }
                    QJsonObject unavailable;
                    unavailable[QStringLiteral("available")] = false;
                    unavailable[QStringLiteral("error")] = QStringLiteral("thread list inspection returned no threads array");
                    snapshot[QStringLiteral("thread_contexts")] = unavailable;
                    threadContextsUnavailable = true;
                }
                if(!threadContextsUnavailable)
                {
                    const auto threadArray = threadValues.toArray();
                    if(threadArray.size() > 256)
                    {
                        sendError(socket, requestId, -32602, "thread_contexts supports at most 256 threads");
                        return;
                    }
                    QJsonArray contexts;
                    for(const auto& threadValue : threadArray)
                    {
                if(!threadValue.isObject() || !threadValue.toObject().value(QStringLiteral("id")).isDouble())
                {
                    if(strict)
                    {
                        sendError(socket, requestId, -32004, "thread list contains an invalid thread id");
                        return;
                    }
                    QJsonObject invalid;
                    invalid[QStringLiteral("valid")] = false;
                    invalid[QStringLiteral("error")] = QStringLiteral("thread list contains an invalid thread id");
                    contexts.append(invalid);
                    continue;
                }
                const auto threadId = threadValue.toObject().value(QStringLiteral("id")).toVariant().toLongLong();
                QJsonObject contextParams;
                contextParams[QStringLiteral("thread_id")] = threadValue.toObject().value(QStringLiteral("id"));
                std::string captured;
                std::string captureError;
                QJsonObject contextEntry;
                contextEntry[QStringLiteral("thread_id")] = threadValue.toObject().value(QStringLiteral("id"));
                if(!inspectionHandler("threads.context", contextParams, captured, captureError))
                {
                    if(strict)
                    {
                        sendError(socket, requestId, -32004, captureError.empty() ? "thread context inspection failed" : captureError);
                        return;
                    }
                    contextEntry[QStringLiteral("valid")] = false;
                    contextEntry[QStringLiteral("error")] = QString::fromStdString(captureError);
                    contexts.append(contextEntry);
                    continue;
                }
                const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(captured));
                if(!document.isObject())
                {
                    if(strict)
                    {
                        sendError(socket, requestId, -32004, "thread context inspection returned invalid JSON");
                        return;
                    }
                    contextEntry[QStringLiteral("valid")] = false;
                    contextEntry[QStringLiteral("error")] = QStringLiteral("thread context inspection returned invalid JSON");
                }
                else
                {
                    contextEntry[QStringLiteral("valid")] = true;
                    contextEntry[QStringLiteral("context")] = document.object();
                }
                        contexts.append(contextEntry);
                    }
                    QJsonObject threadContexts;
                    threadContexts[QStringLiteral("count")] = contexts.size();
                    threadContexts[QStringLiteral("contexts")] = contexts;
                    snapshot[QStringLiteral("thread_contexts")] = threadContexts;
                }
            }
        }
        if(snapshot.value(QStringLiteral("context")).isObject())
            snapshot[QStringLiteral("stop_id")] = snapshot.value(QStringLiteral("context")).toObject().value(QStringLiteral("stop_id"));
        snapshot[QStringLiteral("captured_at")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        sendResultValue(socket, requestId, snapshot);
    }
    else if(method == QStringLiteral("memory.write_many"))
    {
        if(!params.value(QStringLiteral("confirm")).isBool() || !params.value(QStringLiteral("confirm")).toBool())
        {
            sendError(socket, requestId, -32602, "memory.write_many requires confirm=true");
            return;
        }
        if(!inspectionHandler)
        {
            sendError(socket, requestId, -32008, "inspection handler is unavailable");
            return;
        }
        const auto writes = params.value(QStringLiteral("writes"));
        if(!writes.isArray() || writes.toArray().isEmpty() || writes.toArray().size() > 64)
        {
            sendError(socket, requestId, -32602, "writes must contain 1 to 64 items");
            return;
        }
        const auto strict = params.value(QStringLiteral("strict")).toBool(false);
        const auto atomic = params.value(QStringLiteral("atomic")).toBool(false);
        QJsonArray backups;
        if(atomic)
        {
            for(const auto& value : writes.toArray())
            {
                if(!value.isObject())
                {
                    sendError(socket, requestId, -32602, "atomic writes must contain only objects");
                    return;
                }
                const auto writeParams = value.toObject();
                const auto address = writeParams.value(QStringLiteral("address"));
                const auto data = writeParams.value(QStringLiteral("data_hex"));
                if(!address.isString() || !data.isString() || data.toString().isEmpty()
                    || data.toString().size() % 2 != 0)
                {
                    sendError(socket, requestId, -32602, "atomic writes require address and even-length data_hex");
                    return;
                }
                QJsonObject readParams;
                readParams[QStringLiteral("address")] = address;
                readParams[QStringLiteral("size")] = data.toString().size() / 2;
                std::string readResult;
                std::string readError;
                if(!inspectionHandler("memory.read", readParams, readResult, readError))
                {
                    sendError(socket, requestId, -32004, readError.empty() ? "atomic write preflight read failed" : readError);
                    return;
                }
                const auto readDocument = QJsonDocument::fromJson(QByteArray::fromStdString(readResult));
                if(!readDocument.isObject() || !readDocument.object().value(QStringLiteral("data_hex")).isString())
                {
                    sendError(socket, requestId, -32004, "atomic write preflight returned invalid memory data");
                    return;
                }
                QJsonObject backup;
                backup[QStringLiteral("address")] = address;
                backup[QStringLiteral("data_hex")] = readDocument.object().value(QStringLiteral("data_hex"));
                backups.append(backup);
            }
        }
        QJsonArray results;
        int index = 0;
        auto atomicFailed = false;
        auto atomicRolledBack = false;
        auto atomicFailureIndex = -1;
        for(const auto& value : writes.toArray())
        {
            QJsonObject item;
            item[QStringLiteral("index")] = index++;
            if(!value.isObject())
            {
                if(strict)
                {
                    sendError(socket, requestId, -32602, "each write must be an object");
                    return;
                }
                item[QStringLiteral("valid")] = false;
                item[QStringLiteral("error")] = QStringLiteral("each write must be an object");
                results.append(item);
                continue;
            }
            auto writeParams = value.toObject();
            writeParams[QStringLiteral("confirm")] = true;
            std::string result;
            std::string error;
            if(!inspectionHandler("memory.write", writeParams, result, error))
            {
                if(atomic)
                {
                    atomicFailed = true;
                    atomicFailureIndex = index - 1;
                    break;
                }
                if(strict)
                {
                    sendError(socket, requestId, -32004, error.empty() ? "memory write failed" : error);
                    return;
                }
                item[QStringLiteral("valid")] = false;
                item[QStringLiteral("error")] = QString::fromStdString(error.empty() ? "memory write failed" : error);
            }
            else
            {
                const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(result));
                if(!document.isObject())
                {
                    if(atomic)
                    {
                        atomicFailed = true;
                        atomicFailureIndex = index - 1;
                        break;
                    }
                    if(strict)
                    {
                        sendError(socket, requestId, -32004, "memory write returned invalid result");
                        return;
                    }
                    item[QStringLiteral("valid")] = false;
                    item[QStringLiteral("error")] = QStringLiteral("memory write returned invalid result");
                }
                else
                {
                    item[QStringLiteral("valid")] = true;
                    item[QStringLiteral("result")] = document.object();
                }
            }
            results.append(item);
        }
        if(atomic && atomicFailed)
        {
            atomicRolledBack = true;
            for(int rollbackIndex = (std::min)(atomicFailureIndex, static_cast<int>(backups.size()) - 1); rollbackIndex >= 0; --rollbackIndex)
            {
                std::string rollbackResult;
                std::string rollbackError;
                auto rollbackParams = backups.at(rollbackIndex).toObject();
                rollbackParams[QStringLiteral("confirm")] = true;
                if(!inspectionHandler("memory.write", rollbackParams, rollbackResult, rollbackError))
                {
                    atomicRolledBack = false;
                    break;
                }
            }
            QJsonObject output;
            output[QStringLiteral("writes")] = results;
            output[QStringLiteral("count")] = results.size();
            output[QStringLiteral("strict")] = strict;
            output[QStringLiteral("atomic")] = true;
            output[QStringLiteral("committed")] = false;
            output[QStringLiteral("rolled_back")] = atomicRolledBack;
            output[QStringLiteral("failed_index")] = atomicFailureIndex;
            sendResultValue(socket, requestId, output);
            return;
        }
        QJsonObject output;
        output[QStringLiteral("writes")] = results;
        output[QStringLiteral("count")] = results.size();
        output[QStringLiteral("strict")] = strict;
        output[QStringLiteral("atomic")] = atomic;
        if(atomic)
        {
            output[QStringLiteral("committed")] = true;
            output[QStringLiteral("rolled_back")] = false;
        }
        sendResultValue(socket, requestId, output);
    }
    else if(method == QStringLiteral("memory.read_many"))
    {
        if(!inspectionHandler)
        {
            sendError(socket, requestId, -32008, "inspection handler is unavailable");
            return;
        }
        const auto reads = params.value(QStringLiteral("reads"));
        if(!reads.isArray() || reads.toArray().isEmpty() || reads.toArray().size() > 128)
        {
            sendError(socket, requestId, -32602, "reads must contain 1 to 128 items");
            return;
        }
        const auto strict = params.value(QStringLiteral("strict")).toBool(false);
        QJsonArray results;
        int index = 0;
        for(const auto& value : reads.toArray())
        {
            QJsonObject item;
            item[QStringLiteral("index")] = index++;
            if(!value.isObject())
            {
                if(strict)
                {
                    sendError(socket, requestId, -32602, "each read must be an object");
                    return;
                }
                item[QStringLiteral("valid")] = false;
                item[QStringLiteral("error")] = QStringLiteral("each read must be an object");
                results.append(item);
                continue;
            }
            const auto readParams = value.toObject();
            std::string result;
            std::string error;
            if(!inspectionHandler("memory.read", readParams, result, error))
            {
                if(strict)
                {
                    sendError(socket, requestId, -32004, error.empty() ? "memory read failed" : error);
                    return;
                }
                item[QStringLiteral("valid")] = false;
                item[QStringLiteral("error")] = QString::fromStdString(error.empty() ? "memory read failed" : error);
            }
            else
            {
                const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(result));
                if(!document.isObject())
                {
                    if(strict)
                    {
                        sendError(socket, requestId, -32004, "memory read returned invalid result");
                        return;
                    }
                    item[QStringLiteral("valid")] = false;
                    item[QStringLiteral("error")] = QStringLiteral("memory read returned invalid result");
                }
                else
                {
                    item[QStringLiteral("valid")] = true;
                    item[QStringLiteral("result")] = document.object();
                }
            }
            results.append(item);
        }
        QJsonObject output;
        output[QStringLiteral("reads")] = results;
        output[QStringLiteral("count")] = results.size();
        output[QStringLiteral("strict")] = strict;
        sendResultValue(socket, requestId, output);
    }
    else if(method == QStringLiteral("memory.search_string"))
    {
        if(!inspectionHandler)
        {
            sendError(socket, requestId, -32008, "inspection handler is unavailable");
            return;
        }
        const auto text = params.value(QStringLiteral("text")).toString();
        auto encoding = params.value(QStringLiteral("encoding")).toString().toLower();
        if(text.isEmpty())
        {
            sendError(socket, requestId, -32602, "text is required");
            return;
        }
        if(encoding.isEmpty())
            encoding = QStringLiteral("utf8");
        QByteArray bytes;
        if(encoding == QStringLiteral("ascii"))
        {
            for(const auto character : text)
            {
                if(character.unicode() > 0x7F)
                {
                    sendError(socket, requestId, -32602, "ascii text must contain only 7-bit characters");
                    return;
                }
            }
            bytes = text.toLatin1();
        }
        else if(encoding == QStringLiteral("utf8"))
            bytes = text.toUtf8();
        else if(encoding == QStringLiteral("utf16le"))
            bytes = QByteArray(reinterpret_cast<const char*>(text.utf16()), text.size() * 2);
        else
        {
            sendError(socket, requestId, -32602, "encoding must be ascii, utf8, or utf16le");
            return;
        }
        auto searchParams = params;
        searchParams[QStringLiteral("pattern")] = QString::fromLatin1(bytes.toHex());
        std::string result;
        std::string error;
        if(!inspectionHandler("memory.search", searchParams, result, error))
        {
            sendError(socket, requestId, -32004, error.empty() ? "string search failed" : error);
            return;
        }
        const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(result));
        if(!document.isObject())
        {
            sendError(socket, requestId, -32004, "string search returned invalid result");
            return;
        }
        auto output = document.object();
        output[QStringLiteral("query")] = text;
        output[QStringLiteral("encoding")] = encoding;
        sendResultValue(socket, requestId, output);
    }
    else if(method == QStringLiteral("watch.create") || method == QStringLiteral("watch.update")
            || method == QStringLiteral("watch.delete") || method == QStringLiteral("watch.list")
            || method == QStringLiteral("watch.evaluate"))
    {
        auto serializeWatch = [&](const QString& watchId, WatchExpression& watch, bool includeValue)
        {
            QJsonObject item;
            item[QStringLiteral("watch_id")] = watchId;
            item[QStringLiteral("expression")] = watch.expression;
            item[QStringLiteral("name")] = watch.name;
            item[QStringLiteral("enabled")] = watch.enabled;
            if(!includeValue || !watch.enabled)
                return item;
            QJsonObject value;
            value[QStringLiteral("valid")] = false;
            const auto hadPrevious = watch.hasLastValue;
            const auto previousValid = watch.lastValid;
            const auto previousValue = watch.lastValue;
            if(inspectionHandler)
            {
                QJsonObject evaluateParams;
                evaluateParams[QStringLiteral("expression")] = watch.expression;
                std::string captured;
                std::string captureError;
                if(inspectionHandler("evaluate", evaluateParams, captured, captureError))
                {
                    const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(captured));
                    if(document.isObject())
                    {
                        const auto evaluated = document.object();
                        value[QStringLiteral("valid")] = true;
                        value[QStringLiteral("value")] = evaluated.value(QStringLiteral("value"));
                        watch.lastValid = true;
                        watch.lastValue = evaluated.value(QStringLiteral("value")).toString();
                        watch.lastError.clear();
                    }
                    else
                        watch.lastError = QStringLiteral("evaluate returned invalid JSON");
                }
                else
                    watch.lastError = QString::fromStdString(captureError);
            }
            if(!value.value(QStringLiteral("valid")).toBool())
            {
                watch.lastValid = false;
                if(!watch.lastError.isEmpty())
                    value[QStringLiteral("error")] = watch.lastError;
            }
            value[QStringLiteral("changed")] = hadPrevious
                && (previousValid != watch.lastValid
                    || (watch.lastValid && previousValue != watch.lastValue));
            watch.hasLastValue = true;
            item[QStringLiteral("current")] = value;
            return item;
        };

        if(method == QStringLiteral("watch.create"))
        {
            const auto expression = params.value(QStringLiteral("expression")).toString().trimmed();
            if(expression.isEmpty() || expression.size() > 4096)
            {
                sendError(socket, requestId, -32602, "expression must be between 1 and 4096 characters");
                return;
            }
            const auto name = params.value(QStringLiteral("name")).toString();
            if(name.size() > 256)
            {
                sendError(socket, requestId, -32602, "name must be at most 256 characters");
                return;
            }
            if(params.contains(QStringLiteral("enabled")) && !params.value(QStringLiteral("enabled")).isBool())
            {
                sendError(socket, requestId, -32602, "enabled must be boolean");
                return;
            }
            const auto watchId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            WatchExpression watch;
            watch.expression = expression;
            watch.name = name;
            watch.enabled = params.value(QStringLiteral("enabled")).toBool(true);
            watchExpressions.insert(watchId, watch);
            auto created = serializeWatch(watchId, watchExpressions[watchId], true);
            created[QStringLiteral("created")] = true;
            sendResultValue(socket, requestId, created);
        }
        else if(method == QStringLiteral("watch.update"))
        {
            const auto watchId = params.value(QStringLiteral("watch_id")).toString();
            if(watchId.isEmpty() || !watchExpressions.contains(watchId))
            {
                sendError(socket, requestId, -32009, "unknown watch_id");
                return;
            }
            auto& watch = watchExpressions[watchId];
            if(params.contains(QStringLiteral("expression")))
            {
                const auto expression = params.value(QStringLiteral("expression")).toString().trimmed();
                if(expression.isEmpty() || expression.size() > 4096)
                {
                    sendError(socket, requestId, -32602, "expression must be between 1 and 4096 characters");
                    return;
                }
                watch.expression = expression;
                watch.hasLastValue = false;
            }
            if(params.contains(QStringLiteral("name")))
            {
                if(!params.value(QStringLiteral("name")).isString() || params.value(QStringLiteral("name")).toString().size() > 256)
                {
                    sendError(socket, requestId, -32602, "name must be a string of at most 256 characters");
                    return;
                }
                watch.name = params.value(QStringLiteral("name")).toString();
            }
            if(params.contains(QStringLiteral("enabled")))
            {
                if(!params.value(QStringLiteral("enabled")).isBool())
                {
                    sendError(socket, requestId, -32602, "enabled must be boolean");
                    return;
                }
                watch.enabled = params.value(QStringLiteral("enabled")).toBool();
            }
            sendResultValue(socket, requestId, serializeWatch(watchId, watch, true));
        }
        else if(method == QStringLiteral("watch.delete"))
        {
            const auto watchId = params.value(QStringLiteral("watch_id")).toString();
            if(watchId.isEmpty() || !watchExpressions.contains(watchId))
            {
                sendError(socket, requestId, -32009, "unknown watch_id");
                return;
            }
            watchExpressions.remove(watchId);
            QJsonObject deleted;
            deleted[QStringLiteral("deleted")] = true;
            deleted[QStringLiteral("watch_id")] = watchId;
            sendResultValue(socket, requestId, deleted);
        }
        else
        {
            int offset = 0;
            int limit = 256;
            if(params.contains(QStringLiteral("offset")))
                offset = params.value(QStringLiteral("offset")).toInt(-1);
            if(params.contains(QStringLiteral("limit")))
                limit = params.value(QStringLiteral("limit")).toInt(-1);
            if(offset < 0 || limit < 1 || limit > 256)
            {
                sendError(socket, requestId, -32602, "offset must be non-negative and limit must be between 1 and 256");
                return;
            }
            QStringList selected;
            if(method == QStringLiteral("watch.evaluate") && params.contains(QStringLiteral("watch_id")))
            {
                const auto requestedWatchId = params.value(QStringLiteral("watch_id")).toString();
                if(requestedWatchId.isEmpty() || !watchExpressions.contains(requestedWatchId))
                {
                    sendError(socket, requestId, -32009, "unknown watch_id");
                    return;
                }
                selected.append(requestedWatchId);
            }
            else
                selected = watchExpressions.keys();
            std::sort(selected.begin(), selected.end());
            QJsonArray values;
            const auto includeValue = params.value(QStringLiteral("include_values")).toBool(true);
            const auto end = std::min(selected.size(), offset + limit);
            for(int index = offset; index < end; ++index)
            {
                const auto watchId = selected.at(index);
                if(!watchExpressions.contains(watchId))
                    continue;
                values.append(serializeWatch(watchId, watchExpressions[watchId], includeValue));
            }
            QJsonObject output;
            output[QStringLiteral("watches")] = values;
            output[QStringLiteral("count")] = values.size();
            output[QStringLiteral("total")] = selected.size();
            output[QStringLiteral("offset")] = offset;
            output[QStringLiteral("limit")] = limit;
            output[QStringLiteral("next_offset")] = end < selected.size() ? QJsonValue(end) : QJsonValue(QJsonValue::Null);
            sendResultValue(socket, requestId, output);
        }
    }
    else if(method == QStringLiteral("registers.read") || method == QStringLiteral("registers.write") || method == QStringLiteral("code.assemble") || method == QStringLiteral("code.analyze") || method == QStringLiteral("function.list") || method == QStringLiteral("debug.context") || method == QStringLiteral("process.info") || method == QStringLiteral("process.children") || method == QStringLiteral("memory.read") || method == QStringLiteral("memory.hash") || method == QStringLiteral("memory.search") || method == QStringLiteral("memory.write") || method == QStringLiteral("memory.protect") || method == QStringLiteral("memory.map") || method == QStringLiteral("memory.pointer_chain") || method == QStringLiteral("memory.find_pointers") || method == QStringLiteral("search.references") || method == QStringLiteral("modules.list") || method == QStringLiteral("modules.sections") || method == QStringLiteral("modules.imports") || method == QStringLiteral("modules.exports") || method == QStringLiteral("modules.pe") || method == QStringLiteral("windows.list") || method == QStringLiteral("heaps.list") || method == QStringLiteral("handles.list") || method == QStringLiteral("patch.list") || method == QStringLiteral("patch.apply") || method == QStringLiteral("patch.restore") || method == QStringLiteral("annotations.get") || method == QStringLiteral("annotations.set") || method == QStringLiteral("annotations.list") || method == QStringLiteral("connections.list") || method == QStringLiteral("seh.list") || method == QStringLiteral("script.status") || method == QStringLiteral("plugin.list") || method == QStringLiteral("plugin.capabilities") || method == QStringLiteral("breakpoint.list") || method == QStringLiteral("symbols.lookup") || method == QStringLiteral("symbols.source_lookup") || method == QStringLiteral("symbols.source_lookup_many") || method == QStringLiteral("symbols.source_address") || method == QStringLiteral("disassemble") || method == QStringLiteral("stack.read") || method == QStringLiteral("debug.stack_trace") || method == QStringLiteral("debug.stack_frame") || method == QStringLiteral("debug.control_flow") || method == QStringLiteral("threads.list") || method == QStringLiteral("threads.context") || method == QStringLiteral("evaluate") || method == QStringLiteral("evaluate_many") || method == QStringLiteral("debug.coverage.get") || method == QStringLiteral("debug.coverage.summary") || method == QStringLiteral("debug.trace_records"))
    {
        if(!inspectionHandler)
        {
            sendError(socket, requestId, -32008, "inspection handler is unavailable");
            return;
        }
        std::string result;
        std::string error;
        if(inspectionHandler(method.toStdString(), params, result, error))
        {
            if(method == QStringLiteral("breakpoint.list"))
            {
                const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(result));
                if(document.isObject())
                {
                    auto enriched = document.object();
                    const auto nativeBreakpoints = enriched.value(QStringLiteral("breakpoints")).toArray();
                    const auto typedKind = params.value(QStringLiteral("typed_kind")).toString().toLower();
                    auto typedOffset = 0;
                    auto typedLimit = 256;
                    auto hasTypedEnabled = false;
                    auto typedEnabled = false;
                    auto hasTypedMinHitCount = false;
                    auto typedMinHitCount = qint64(0);
                    auto hasTypedMaxHitCount = false;
                    auto typedMaxHitCount = qint64(0);
                    if(params.contains(QStringLiteral("typed_offset")))
                    {
                        const auto value = params.value(QStringLiteral("typed_offset"));
                        bool ok = value.isDouble();
                        if(ok)
                            typedOffset = value.toInt();
                        else if(value.isString())
                            typedOffset = value.toString().toInt(&ok);
                        if(!ok || typedOffset < 0 || typedOffset > 100000)
                        {
                            sendError(socket, requestId, -32602, "typed_offset must be between 0 and 100000");
                            return;
                        }
                    }
                    if(params.contains(QStringLiteral("typed_limit")))
                    {
                        const auto value = params.value(QStringLiteral("typed_limit"));
                        bool ok = value.isDouble();
                        if(ok)
                            typedLimit = value.toInt();
                        else if(value.isString())
                            typedLimit = value.toString().toInt(&ok);
                        if(!ok || typedLimit < 1 || typedLimit > 256)
                        {
                            sendError(socket, requestId, -32602, "typed_limit must be between 1 and 256");
                            return;
                        }
                    }
                    if(params.contains(QStringLiteral("typed_enabled")))
                    {
                        if(!params.value(QStringLiteral("typed_enabled")).isBool())
                        {
                            sendError(socket, requestId, -32602, "typed_enabled must be boolean");
                            return;
                        }
                        hasTypedEnabled = true;
                        typedEnabled = params.value(QStringLiteral("typed_enabled")).toBool();
                    }
                    auto parseHitFilter = [&](const QString& name, bool& present, qint64& target)
                    {
                        if(!params.contains(name))
                            return true;
                        const auto value = params.value(name);
                        bool ok = value.isDouble();
                        if(ok)
                            target = value.toVariant().toLongLong();
                        else if(value.isString())
                            target = value.toString().toLongLong(&ok);
                        if(!ok || target < 0)
                        {
                            sendError(socket, requestId, -32602, name.toStdString() + " must be a non-negative integer");
                            return false;
                        }
                        present = true;
                        return true;
                    };
                    if(!parseHitFilter(QStringLiteral("typed_min_hit_count"), hasTypedMinHitCount, typedMinHitCount)
                        || !parseHitFilter(QStringLiteral("typed_max_hit_count"), hasTypedMaxHitCount, typedMaxHitCount))
                        return;
                    if(hasTypedMinHitCount && hasTypedMaxHitCount && typedMinHitCount > typedMaxHitCount)
                    {
                        sendError(socket, requestId, -32602, "typed_min_hit_count must not exceed typed_max_hit_count");
                        return;
                    }
                    QJsonArray typed;
                    qint64 typedTotal = 0;
                    for(auto it = typedBreakpoints.constBegin(); it != typedBreakpoints.constEnd(); ++it)
                    {
                        QJsonObject breakpoint;
                        breakpoint[QStringLiteral("breakpoint_id")] = it.key();
                        breakpoint[QStringLiteral("kind")] = it.value().kind;
                        breakpoint[QStringLiteral("location")] = it.value().location;
                        if(!it.value().resolvedAddress.isEmpty())
                        {
                            breakpoint[QStringLiteral("resolved_address")] = it.value().resolvedAddress;
                            QJsonArray matches;
                            for(const auto& nativeValue : nativeBreakpoints)
                            {
                                if(!nativeValue.isObject())
                                    continue;
                                const auto native = nativeValue.toObject();
                                const auto nativeAddressText = native.value(QStringLiteral("address")).toString();
                                bool nativeAddressOk = false;
                                bool nativeSizeOk = false;
                                bool typedAddressOk = false;
                                const auto nativeAddress = nativeAddressText.toULongLong(&nativeAddressOk, 0);
                                const auto nativeSize = native.value(QStringLiteral("memory_size")).toVariant().toULongLong(&nativeSizeOk);
                                const auto typedAddress = it.value().resolvedAddress.toULongLong(&typedAddressOk, 0);
                                const auto exactMatch = nativeAddressText.compare(it.value().resolvedAddress, Qt::CaseInsensitive) == 0;
                                const auto rangeMatch = it.value().kind == QStringLiteral("memory")
                                    && nativeAddressOk && nativeSizeOk && typedAddressOk
                                    && typedAddress >= nativeAddress && typedAddress - nativeAddress < nativeSize;
                                if(exactMatch || rangeMatch)
                                    matches.append(native);
                            }
                            if(matches.size() == 1)
                                breakpoint[QStringLiteral("native")] = matches.first();
                            else if(!matches.isEmpty())
                                breakpoint[QStringLiteral("native_matches")] = matches;
                        }
                        breakpoint[QStringLiteral("properties")] = it.value().properties;
                        QJsonObject status;
                        status[QStringLiteral("agent_hit_count")] = it.value().agentHitCount;
                        if(it.value().lastHitEventSeq > 0)
                        {
                            status[QStringLiteral("last_hit_event_seq")] = it.value().lastHitEventSeq;
                            status[QStringLiteral("last_hit_address")] = it.value().lastHitAddress;
                            if(it.value().lastHitThreadId > 0)
                                status[QStringLiteral("last_hit_thread_id")] = it.value().lastHitThreadId;
                        }
                        breakpoint[QStringLiteral("status")] = status;
                        if(!typedKind.isEmpty() && it.value().kind != typedKind)
                            continue;
                        if(hasTypedMinHitCount && it.value().agentHitCount < typedMinHitCount)
                            continue;
                        if(hasTypedMaxHitCount && it.value().agentHitCount > typedMaxHitCount)
                            continue;
                        if(hasTypedEnabled)
                        {
                            if(!breakpoint.value(QStringLiteral("native")).isObject()
                                || breakpoint.value(QStringLiteral("native")).toObject().value(QStringLiteral("enabled")).toBool() != typedEnabled)
                                continue;
                        }
                        ++typedTotal;
                        if(typedTotal <= typedOffset || typed.size() >= typedLimit)
                            continue;
                        typed.append(breakpoint);
                    }
                    enriched[QStringLiteral("typed_breakpoints")] = typed;
                    enriched[QStringLiteral("typed_total")] = typedTotal;
                    enriched[QStringLiteral("typed_offset")] = typedOffset;
                    enriched[QStringLiteral("typed_limit")] = typedLimit;
                    enriched[QStringLiteral("typed_has_more")] = typedOffset + typed.size() < typedTotal;
                    sendResultValue(socket, requestId, enriched);
                }
                else
                    sendResult(socket, requestId, result);
            }
            else
                sendResult(socket, requestId, result);
        }
        else
            sendError(socket, requestId, -32004, error.empty() ? "inspection failed" : error);
    }
    else if(method == QStringLiteral("threads.select") || method == QStringLiteral("threads.suspend")
            || method == QStringLiteral("threads.resume") || method == QStringLiteral("threads.suspend_all")
            || method == QStringLiteral("threads.resume_all") || method == QStringLiteral("threads.set_name")
            || method == QStringLiteral("threads.set_priority"))
    {
        const auto needsThreadId = method == QStringLiteral("threads.select")
            || method == QStringLiteral("threads.suspend") || method == QStringLiteral("threads.resume")
            || method == QStringLiteral("threads.set_name") || method == QStringLiteral("threads.set_priority");
        qint64 threadId = 0;
        if(needsThreadId)
        {
            const auto value = params.value(QStringLiteral("thread_id"));
            bool ok = value.isDouble();
            if(ok)
                threadId = value.toVariant().toLongLong();
            else if(value.isString())
                threadId = value.toString().toLongLong(&ok);
            if(!ok || threadId < 1 || threadId > (std::numeric_limits<quint32>::max)())
            {
                sendError(socket, requestId, -32602, "thread_id must be a positive DWORD");
                return;
            }
        }
    const auto threadExpression = std::string("0x") + QString::number(threadId, 16).toStdString();
    std::string command;
    if(method == QStringLiteral("threads.select"))
        command = "switchthread " + threadExpression + ", quiet";
        else if(method == QStringLiteral("threads.suspend"))
            command = "suspendthread " + threadExpression;
        else if(method == QStringLiteral("threads.resume"))
            command = "resumethread " + threadExpression;
        else if(method == QStringLiteral("threads.set_name"))
        {
            const auto name = params.value(QStringLiteral("name"));
            if(!name.isString() || name.toString().toUtf8().size() > 255)
            {
                sendError(socket, requestId, -32602, "name must be a string of at most 255 UTF-8 bytes");
                return;
            }
            command = "threadsetname " + threadExpression + ", " + agentCommandQuote(name.toString());
        }
        else if(method == QStringLiteral("threads.set_priority"))
        {
            const auto value = params.value(QStringLiteral("priority"));
            QString priority;
            if(value.isString())
            {
                const auto normalized = value.toString().toLower();
                const QHash<QString, QString> names{
                    {QStringLiteral("idle"), QStringLiteral("Idle")},
                    {QStringLiteral("lowest"), QStringLiteral("Lowest")},
                    {QStringLiteral("below_normal"), QStringLiteral("BelowNormal")},
                    {QStringLiteral("normal"), QStringLiteral("Normal")},
                    {QStringLiteral("above_normal"), QStringLiteral("AboveNormal")},
                    {QStringLiteral("highest"), QStringLiteral("Highest")},
                    {QStringLiteral("time_critical"), QStringLiteral("TimeCritical")},
                };
                if(!names.contains(normalized))
                {
                    sendError(socket, requestId, -32602, "priority must be idle, lowest, below_normal, normal, above_normal, highest, or time_critical");
                    return;
                }
                priority = names.value(normalized);
            }
            else
            {
                bool ok = value.isDouble();
                const auto numeric = ok ? value.toVariant().toLongLong() : value.toString().toLongLong(&ok);
                if(!ok || (numeric != THREAD_PRIORITY_IDLE && numeric != THREAD_PRIORITY_LOWEST
                    && numeric != THREAD_PRIORITY_BELOW_NORMAL && numeric != THREAD_PRIORITY_NORMAL
                    && numeric != THREAD_PRIORITY_ABOVE_NORMAL && numeric != THREAD_PRIORITY_HIGHEST
                    && numeric != THREAD_PRIORITY_TIME_CRITICAL))
                {
                    sendError(socket, requestId, -32602, "priority is not a supported Windows thread priority");
                    return;
                }
                priority = QString::number(numeric);
            }
            command = "threadsetpriority " + threadExpression + ", " + priority.toStdString();
        }
        else if(method == QStringLiteral("threads.suspend_all"))
            command = "suspendallthreads";
    else
        command = "resumeallthreads";
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("debug.execute_command"))
    {
        const auto command = params.value(QStringLiteral("command")).toString();
        if(command.isEmpty())
        {
            sendError(socket, requestId, -32602, "command is required");
            return;
        }
        dispatchCommand(socket, requestId, command.toStdString());
    }
    else if(method == QStringLiteral("plugin.command_execute"))
    {
        if(!params.value(QStringLiteral("confirm")).isBool() || !params.value(QStringLiteral("confirm")).toBool())
        {
            sendError(socket, requestId, -32602, "plugin.command_execute requires confirm=true");
            return;
        }
        if(!params.value(QStringLiteral("plugin_handle")).isDouble() || !params.value(QStringLiteral("command")).isString())
        {
            sendError(socket, requestId, -32602, "plugin_handle and command are required");
            return;
        }
        const auto command = params.value(QStringLiteral("command")).toString();
        if(command.isEmpty())
        {
            sendError(socket, requestId, -32602, "command is required");
            return;
        }
        const auto commandName = command.section(QRegularExpression(QStringLiteral("\\s+")), 0, 0);
        const auto handle = params.value(QStringLiteral("plugin_handle")).toInt();
        if(!pluginCommandValidator || !pluginCommandValidator(handle, commandName.toStdString()))
        {
            sendError(socket, requestId, -32004, "plugin command is not registered by the specified plugin");
            return;
        }
        dispatchCommand(socket, requestId, command.toStdString());
    }
    else if(method == QStringLiteral("session.launch"))
    {
        constexpr const char* unsupportedLaunchFields[] = { "user_dir", "auto_initial_break" };
        for(const auto field : unsupportedLaunchFields)
        {
            if(params.contains(QString::fromUtf8(field)))
            {
                sendError(socket, requestId, -32602, std::string("session.launch field is not supported in MVP: ") + field);
                return;
            }
        }
        if(params.contains(QStringLiteral("program")) && !params.value(QStringLiteral("program")).isString())
        {
            sendError(socket, requestId, -32602, "program must be a string");
            return;
        }
        if(params.contains(QStringLiteral("args")) && !params.value(QStringLiteral("args")).isArray())
        {
            sendError(socket, requestId, -32602, "args must be an array of strings");
            return;
        }
        if(params.contains(QStringLiteral("working_dir")) && !params.value(QStringLiteral("working_dir")).isString())
        {
            sendError(socket, requestId, -32602, "working_dir must be a string");
            return;
        }
        if(params.contains(QStringLiteral("environment")) && !params.value(QStringLiteral("environment")).isObject())
        {
            sendError(socket, requestId, -32602, "environment must be an object of string or null values");
            return;
        }
        if(params.contains(QStringLiteral("environment")))
        {
            const auto environment = params.value(QStringLiteral("environment")).toObject();
            for(auto iterator = environment.constBegin(); iterator != environment.constEnd(); ++iterator)
            {
                if(iterator.key().isEmpty() || iterator.key().contains(QChar('='))
                    || (!iterator.value().isString() && !iterator.value().isNull()))
                {
                    sendError(socket, requestId, -32602, "environment keys must be non-empty names without '=' and values must be strings or null");
                    return;
                }
            }
        }
        if(params.contains(QStringLiteral("initial_break")) && !params.value(QStringLiteral("initial_break")).isString())
        {
            sendError(socket, requestId, -32602, "initial_break must be a string");
            return;
        }
        const auto program = params.value(QStringLiteral("program")).toString();
        const auto args = params.value(QStringLiteral("args")).toArray();
        const auto workingDirectory = params.value(QStringLiteral("working_dir")).toString();
        auto initialBreak = params.value(QStringLiteral("initial_break")).toString().toLower();
        if(initialBreak.isEmpty())
            initialBreak = QStringLiteral("system");
        if(initialBreak != QStringLiteral("system") && initialBreak != QStringLiteral("entry")
            && initialBreak != QStringLiteral("none"))
        {
            sendError(socket, requestId, -32602, "initial_break must be system, entry, or none");
            return;
        }
        const auto launchTimeoutMs = params.contains(QStringLiteral("timeout_ms"))
            ? params.value(QStringLiteral("timeout_ms")).toVariant().toLongLong()
            : 30000;
        if(launchTimeoutMs < 1 || launchTimeoutMs > 300000)
        {
            sendError(socket, requestId, -32602, "timeout_ms must be between 1 and 300000");
            return;
        }
        if(params.contains(QStringLiteral("architecture")))
        {
            if(!params.value(QStringLiteral("architecture")).isString())
            {
                sendError(socket, requestId, -32602, "architecture must be a string");
                return;
            }
            const auto architecture = params.value(QStringLiteral("architecture")).toString().toLower();
            if(architecture != QStringLiteral("auto") && architecture != QString::fromUtf8(agentArchitecture()))
            {
                sendError(socket, requestId, -32602, "session.launch architecture does not match this debugger binary");
                return;
            }
        }
        if(program.isEmpty() || !agentStateAllowsLaunch(stateProvider))
        {
            sendError(socket, requestId, -32602, program.isEmpty() ? "program is required" : "a debug session is already active");
            return;
        }
        typedBreakpoints.clear();
        watchExpressions.clear();
        reinstallBreakpointsOnNextInitialBreak = false;
        if(params.contains(QStringLiteral("exit_policy")))
        {
            if(!params.value(QStringLiteral("exit_policy")).isString())
            {
                sendError(socket, requestId, -32602, "exit_policy must be a string");
                return;
            }
            const auto exitPolicy = params.value(QStringLiteral("exit_policy")).toString().toLower();
            if(exitPolicy != QStringLiteral("detach") && exitPolicy != QStringLiteral("terminate")
                && exitPolicy != QStringLiteral("keep"))
            {
                sendError(socket, requestId, -32602, "exit_policy must be detach, terminate, or keep");
                return;
            }
            if(sessionPolicyHandler)
                sessionPolicyHandler(exitPolicy.toStdString());
        }
        std::string commandLine;
        for(int i = 0; i < args.size(); ++i)
        {
            if(!args.at(i).isString())
            {
                sendError(socket, requestId, -32602, "args must contain only strings");
                return;
            }
            if(i)
                commandLine += ' ';
            const auto argument = args.at(i).toString();
            const auto text = argument.toStdString();
            if(argument.contains(QChar(' ')) || argument.contains(QChar('\t')) || argument.contains(QChar('"')))
                commandLine += agentCommandQuote(argument);
            else
                commandLine += text;
        }
        std::string command = "init " + agentCommandQuote(program) + ", " + agentCommandQuote(QString::fromStdString(commandLine));
        if(!workingDirectory.isEmpty())
            command += ", " + agentCommandQuote(workingDirectory);
        launchInitialBreak = initialBreak;
        autoRunsAfterInitialBreak = initialBreak == QStringLiteral("none") ? 1 : 0;
        lastLaunchInitialBreak = initialBreak;
        lastLaunchEnvironment = params.value(QStringLiteral("environment")).toObject();
        if(launchEnvironmentHandler)
            launchEnvironmentHandler(lastLaunchEnvironment);
        lastLaunchCommand = command;
        PendingLaunch pendingLaunch;
        pendingLaunch.socket = socket;
        pendingLaunch.id = requestId;
        pendingLaunch.deadlineMs = QDateTime::currentMSecsSinceEpoch() + launchTimeoutMs;
        pendingLaunch.timeoutMs = launchTimeoutMs;
        pendingLaunches.append(pendingLaunch);
        if(!waitTimer.isActive())
            waitTimer.start();
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("session.attach"))
    {
        const auto pidValue = params.value(QStringLiteral("pid"));
        const auto pidText = pidValue.isString() ? pidValue.toString() : QString::number(pidValue.toVariant().toULongLong());
        bool ok = false;
        const auto pid = pidText.toULong(&ok);
        if(!ok || pid == 0 || !agentStateAllowsLaunch(stateProvider))
        {
            sendError(socket, requestId, -32602, !ok || pid == 0 ? "a positive pid is required" : "a debug session is already active");
            return;
        }
        typedBreakpoints.clear();
        watchExpressions.clear();
        reinstallBreakpointsOnNextInitialBreak = false;
        dispatchCommand(socket, requestId, "attach " + std::to_string(pid));
    }
    else if(method == QStringLiteral("process.terminate"))
    {
        if(!params.value(QStringLiteral("confirm")).isBool() || !params.value(QStringLiteral("confirm")).toBool())
        {
            sendError(socket, requestId, -32602, "process.terminate requires confirm=true");
            return;
        }
        dispatchCommand(socket, requestId, "stop");
    }
    else if(method == QStringLiteral("process.detach"))
    {
        if(!params.value(QStringLiteral("confirm")).isBool() || !params.value(QStringLiteral("confirm")).toBool())
        {
            sendError(socket, requestId, -32602, "process.detach requires confirm=true");
            return;
        }
        dispatchCommand(socket, requestId, "detach");
    }
    else if(method == QStringLiteral("debug.restart"))
    {
        if(lastLaunchCommand.empty())
        {
            sendError(socket, requestId, -32007, "no previous launch is available for restart");
            return;
        }
        launchInitialBreak = lastLaunchInitialBreak;
        autoRunsAfterInitialBreak = launchInitialBreak == QStringLiteral("none") ? 1 : 0;
        reinstallBreakpointsOnNextInitialBreak = true;
        if(launchEnvironmentHandler)
            launchEnvironmentHandler(lastLaunchEnvironment);
        dispatchCommand(socket, requestId, lastLaunchCommand);
    }
    else if(method == QStringLiteral("debug.continue"))
    {
        dispatchCommand(socket, requestId, "run");
    }
    else if(method == QStringLiteral("debug.continue_pass_exception")
            || method == QStringLiteral("debug.continue_swallow_exception"))
    {
        dispatchCommand(socket, requestId, method == QStringLiteral("debug.continue_pass_exception") ? "erun" : "serun");
    }
    else if(method == QStringLiteral("debug.pause"))
    {
        dispatchCommand(socket, requestId, "pause");
    }
    else if(method == QStringLiteral("debug.step_into") || method == QStringLiteral("debug.step_over") || method == QStringLiteral("debug.step_out")
            || method == QStringLiteral("debug.step_into_pass_exception") || method == QStringLiteral("debug.step_over_pass_exception")
            || method == QStringLiteral("debug.step_out_pass_exception"))
    {
        const auto command = method == QStringLiteral("debug.step_into") ? "StepInto"
            : method == QStringLiteral("debug.step_over") ? "StepOver"
            : method == QStringLiteral("debug.step_out") ? "StepOut"
            : method == QStringLiteral("debug.step_into_pass_exception") ? "eStepInto"
            : method == QStringLiteral("debug.step_over_pass_exception") ? "eStepOver"
            : "eStepOut";
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("debug.run_to_user_code"))
    {
        dispatchCommand(socket, requestId, "RunToUserCode");
    }
    else if(method == QStringLiteral("debug.skip_instruction"))
    {
        auto count = 1;
        if(params.contains(QStringLiteral("count")))
        {
            const auto value = params.value(QStringLiteral("count"));
            bool ok = value.isDouble();
            if(ok)
                count = value.toInt();
            else if(value.isString())
                count = value.toString().toInt(&ok);
            if(!ok || count < 1 || count > 1000000)
            {
                sendError(socket, requestId, -32602, "count must be between 1 and 1000000");
                return;
            }
        }
        dispatchCommand(socket, requestId, "skip " + std::to_string(count));
    }
    else if(method == QStringLiteral("script.load") || method == QStringLiteral("script.execute") || method == QStringLiteral("script.run") || method == QStringLiteral("script.abort") || method == QStringLiteral("script.cancel") || method == QStringLiteral("script.pause") || method == QStringLiteral("script.resume"))
    {
        std::string command;
        if(method == QStringLiteral("script.abort") || method == QStringLiteral("script.cancel"))
            command = "scriptabort";
        else if(method == QStringLiteral("script.pause"))
            command = "scriptpause";
        else if(method == QStringLiteral("script.resume"))
            command = "scriptresume";
        else if(method == QStringLiteral("script.run"))
        {
            command = "scriptrun";
            if(params.contains(QStringLiteral("stop_line")))
            {
                const auto value = params.value(QStringLiteral("stop_line"));
                bool ok = value.isDouble();
                auto stopLine = 0;
                if(ok)
                    stopLine = value.toInt();
                else if(value.isString())
                    stopLine = value.toString().toInt(&ok);
                if(!ok || stopLine < 0)
                {
                    sendError(socket, requestId, -32602, "stop_line must be a non-negative integer");
                    return;
                }
                command += " " + std::to_string(stopLine);
            }
        }
        else
        {
            const auto path = params.value(QStringLiteral("path")).toString();
            if(path.isEmpty())
            {
                sendError(socket, requestId, -32602, "path is required");
                return;
            }
            command = method == QStringLiteral("script.load") ? "scriptload " : "scriptexec ";
            command += agentCommandQuote(path);
        }
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("debug.trace_start") || method == QStringLiteral("debug.trace_stop") || method == QStringLiteral("debug.trace_until"))
    {
        std::string command;
        if(method == QStringLiteral("debug.trace_start"))
        {
            const auto path = params.value(QStringLiteral("path")).toString();
            if(path.isEmpty())
            {
                sendError(socket, requestId, -32602, "path is required");
                return;
            }
            command = "opentrace " + agentCommandQuote(path);
        }
        else if(method == QStringLiteral("debug.trace_stop"))
            command = "tc";
        else
        {
            const auto condition = params.value(QStringLiteral("condition")).toString();
            if(condition.isEmpty())
            {
                sendError(socket, requestId, -32602, "condition is required");
                return;
            }
            auto direction = params.value(QStringLiteral("direction")).toString().toLower();
            if(direction.isEmpty())
                direction = QStringLiteral("over");
            if(direction != QStringLiteral("into") && direction != QStringLiteral("over"))
            {
                sendError(socket, requestId, -32602, "direction must be into or over");
                return;
            }
            command = (direction == QStringLiteral("into") ? "ticnd " : "tocnd ") + agentCommandQuote(condition);
            if(params.contains(QStringLiteral("max_steps")))
            {
                const auto value = params.value(QStringLiteral("max_steps"));
                bool ok = value.isDouble();
                auto maxSteps = 0;
                if(ok)
                    maxSteps = value.toInt();
                else if(value.isString())
                    maxSteps = value.toString().toInt(&ok);
                if(!ok || maxSteps < 1 || maxSteps > 100000000)
                {
                    sendError(socket, requestId, -32602, "max_steps must be between 1 and 100000000");
                    return;
                }
                command += ", " + std::to_string(maxSteps);
            }
        }
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("debug.run_to"))
    {
        const auto expression = params.value(QStringLiteral("expression")).toString();
        if(expression.isEmpty())
        {
            sendError(socket, requestId, -32602, "expression is required");
            return;
        }
        // Use x64dbg's native single-shot breakpoint and command separator so
        // the breakpoint is removed automatically after the first hit.
        const auto command = std::string("bp ") + agentCommandQuote(expression) + ", ss; run";
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("debug.run_until"))
    {
        const auto expression = params.value(QStringLiteral("expression")).toString();
        if(params.contains(QStringLiteral("stop_on")) && !params.value(QStringLiteral("stop_on")).isArray())
        {
            sendError(socket, requestId, -32602, "stop_on must be an array");
            return;
        }
        auto stopOnBreakpoint = true;
        if(params.contains(QStringLiteral("stop_on")))
        {
            const auto stopOn = params.value(QStringLiteral("stop_on")).toArray();
            stopOnBreakpoint = false;
            for(const auto& value : stopOn)
            {
                if(!value.isString() || (value.toString() != QStringLiteral("breakpoint")
                    && value.toString() != QStringLiteral("exception")
                    && value.toString() != QStringLiteral("process_exit")))
                {
                    sendError(socket, requestId, -32602, "stop_on contains an unsupported reason");
                    return;
                }
                if(value.toString() == QStringLiteral("breakpoint"))
                    stopOnBreakpoint = true;
            }
        }
        if(stopOnBreakpoint && expression.isEmpty())
        {
            sendError(socket, requestId, -32602, "expression is required when stop_on includes breakpoint");
            return;
        }
        if(!stopOnBreakpoint && !expression.isEmpty())
        {
            sendError(socket, requestId, -32602, "expression requires breakpoint in stop_on");
            return;
        }
        const auto condition = params.value(QStringLiteral("condition")).toString();
        if(params.contains(QStringLiteral("condition")) && condition.isEmpty())
        {
            sendError(socket, requestId, -32602, "condition must be a non-empty expression");
            return;
        }
        if(!condition.isEmpty() && !stopOnBreakpoint)
        {
            sendError(socket, requestId, -32602, "condition requires breakpoint in stop_on");
            return;
        }
        auto ignoreCount = 0;
        if(params.contains(QStringLiteral("ignore_count")))
        {
            bool ok = params.value(QStringLiteral("ignore_count")).isDouble();
            if(ok)
                ignoreCount = params.value(QStringLiteral("ignore_count")).toInt();
            else if(params.value(QStringLiteral("ignore_count")).isString())
                ignoreCount = params.value(QStringLiteral("ignore_count")).toString().toInt(&ok);
            if(!ok || ignoreCount < 0 || ignoreCount > 1000000)
            {
                sendError(socket, requestId, -32602, "ignore_count must be between 0 and 1000000");
                return;
            }
        }
        if(ignoreCount > 0 && expression.isEmpty())
        {
            sendError(socket, requestId, -32602, "ignore_count requires a breakpoint expression");
            return;
        }
        pendingRunUntilIgnoreCounts.insert(agentRequestKey(socket, requestId), ignoreCount);
        const auto command = expression.isEmpty()
            ? std::string("run")
            : std::string("bp ") + agentCommandQuote(expression) + (ignoreCount == 0 ? ", ss" : "")
                + (condition.isEmpty() ? std::string() : std::string("; SetBreakpointCondition ") + agentCommandQuote(expression) + ", " + agentCommandQuote(condition))
                + "; run";
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("symbols.load") || method == QStringLiteral("symbols.download") || method == QStringLiteral("symbols.unload"))
    {
        const auto module = params.value(QStringLiteral("module")).toString();
        if(module.isEmpty())
        {
            if(method != QStringLiteral("symbols.download"))
            {
                sendError(socket, requestId, -32602, "module is required");
                return;
            }
        }
        std::string command;
        if(method == QStringLiteral("symbols.load"))
        {
            const auto pdb = params.value(QStringLiteral("pdb")).toString();
            if(pdb.isEmpty())
            {
                sendError(socket, requestId, -32602, "pdb is required");
                return;
            }
            if(params.contains(QStringLiteral("force")) && !params.value(QStringLiteral("force")).isBool())
            {
                sendError(socket, requestId, -32602, "force must be a boolean");
                return;
            }
            command = "symload " + agentCommandQuote(module) + ", " + agentCommandQuote(pdb);
            if(params.value(QStringLiteral("force")).toBool(false))
                command += ", 1";
        }
        else if(method == QStringLiteral("symbols.download"))
        {
            command = "symdownload";
            if(!module.isEmpty())
            {
                command += " " + agentCommandQuote(module);
                const auto store = params.value(QStringLiteral("store")).toString();
                if(!store.isEmpty())
                    command += ", " + agentCommandQuote(store);
            }
        }
        else
            command = "symunload " + agentCommandQuote(module);
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("database.save") || method == QStringLiteral("database.load") || method == QStringLiteral("database.clear"))
    {
        const auto confirm = params.value(QStringLiteral("confirm"));
        if(!confirm.isBool() || !confirm.toBool())
        {
            sendError(socket, requestId, -32602, "database operations require confirm=true");
            return;
        }
        const auto path = params.value(QStringLiteral("path")).toString();
        if(method != QStringLiteral("database.clear") && path.isEmpty())
        {
            sendError(socket, requestId, -32602, "path is required for database.save/load");
            return;
        }
        std::string command;
        if(method == QStringLiteral("database.save"))
            command = "dbsave " + agentCommandQuote(path);
        else if(method == QStringLiteral("database.load"))
            command = "dbload " + agentCommandQuote(path);
        else
            command = "dbclear";
        dispatchCommand(socket, requestId, command);
    }
    else if(method == QStringLiteral("debug.minidump"))
    {
        const auto path = params.value(QStringLiteral("path")).toString();
        if(path.isEmpty())
        {
            sendError(socket, requestId, -32602, "path is required");
            return;
        }
        dispatchCommand(socket, requestId, "minidump " + agentCommandQuote(path));
    }
    else if(method == QStringLiteral("debug.exception_dump_policy"))
    {
        auto enabled = exceptionDumpEnabled;
        if(params.contains(QStringLiteral("enabled")))
        {
            if(!params.value(QStringLiteral("enabled")).isBool())
            {
                sendError(socket, requestId, -32602, "enabled must be a boolean");
                return;
            }
            enabled = params.value(QStringLiteral("enabled")).toBool();
        }
        const auto path = params.value(QStringLiteral("path")).toString();
        if(enabled && path.isEmpty() && exceptionDumpPath.isEmpty())
        {
            sendError(socket, requestId, -32602, "path is required when enabling exception dump policy");
            return;
        }
        QSet<quint32> dumpCodes = exceptionDumpCodes;
        auto dumpCodesConfigured = exceptionDumpCodesConfigured;
        if(params.contains(QStringLiteral("codes")))
        {
            const auto codes = params.value(QStringLiteral("codes"));
            if(codes.isNull())
            {
                dumpCodes.clear();
                dumpCodesConfigured = false;
            }
            else if(!codes.isArray() || codes.toArray().size() > 128)
            {
                sendError(socket, requestId, -32602, "codes must be an array of at most 128 exception codes or null");
                return;
            }
            else
            {
                dumpCodes.clear();
                dumpCodesConfigured = true;
                for(const auto& codeValue : codes.toArray())
                {
                    bool ok = false;
                    qulonglong code = 0;
                    if(codeValue.isDouble())
                    {
                        const auto number = codeValue.toVariant().toLongLong(&ok);
                        if(ok && number >= 0)
                            code = static_cast<qulonglong>(number);
                    }
                    else if(codeValue.isString())
                        code = codeValue.toString().toULongLong(&ok, 0);
                    if(!ok || code > 0xFFFFFFFFULL)
                    {
                        sendError(socket, requestId, -32602, "codes must contain unsigned 32-bit integers or 0x-prefixed strings");
                        return;
                    }
                    dumpCodes.insert(static_cast<quint32>(code));
                }
            }
        }
        exceptionDumpEnabled = enabled;
        if(!path.isEmpty())
            exceptionDumpPath = path;
        exceptionDumpCodes = dumpCodes;
        exceptionDumpCodesConfigured = dumpCodesConfigured;
        QJsonObject result;
        result[QStringLiteral("enabled")] = exceptionDumpEnabled;
        result[QStringLiteral("path")] = exceptionDumpPath;
        QJsonArray resultCodes;
        QList<quint32> sortedCodes = exceptionDumpCodes.values();
        std::sort(sortedCodes.begin(), sortedCodes.end());
        for(const auto code : sortedCodes)
            resultCodes.append(static_cast<qint64>(code));
        result[QStringLiteral("codes")] = resultCodes;
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("debug.operation_status"))
    {
        if(!params.contains(QStringLiteral("operation_id")))
        {
            sendError(socket, requestId, -32602, "operation_id is required");
            return;
        }
        bool ok = false;
        qint64 operationId = 0;
        const auto value = params.value(QStringLiteral("operation_id"));
        if(value.isDouble())
        {
            operationId = value.toVariant().toLongLong();
            ok = true;
        }
        else if(value.isString())
            operationId = value.toString().toLongLong(&ok);
        if(!ok || operationId < 1)
        {
            sendError(socket, requestId, -32602, "operation_id must be a positive integer");
            return;
        }
        const auto key = QString::number(operationId);
        if(!operationStates.contains(key))
        {
            sendError(socket, requestId, -32007, "operation_id was not found");
            return;
        }
        sendResultValue(socket, requestId, operationStates.value(key));
    }
    else if(method == QStringLiteral("debug.operation_history"))
    {
        const auto limit = params.contains(QStringLiteral("limit"))
            ? params.value(QStringLiteral("limit")).toInt() : 32;
        if(limit < 1 || limit > 256)
        {
            sendError(socket, requestId, -32602, "limit must be between 1 and 256");
            return;
        }
        qint64 sinceOperationId = 0;
        if(params.contains(QStringLiteral("since_operation_id")))
        {
            const auto value = params.value(QStringLiteral("since_operation_id"));
            bool ok = false;
            if(value.isDouble())
            {
                sinceOperationId = value.toVariant().toLongLong();
                ok = true;
            }
            else if(value.isString())
                sinceOperationId = value.toString().toLongLong(&ok);
            if(!ok || sinceOperationId < 0)
            {
                sendError(socket, requestId, -32602, "since_operation_id must be a non-negative integer");
                return;
            }
        }
        const auto statusFilter = params.value(QStringLiteral("status")).toString();
        QList<QJsonObject> operations;
        for(auto it = operationStates.constBegin(); it != operationStates.constEnd(); ++it)
        {
            const auto operationId = it.value().value(QStringLiteral("operation_id")).toVariant().toLongLong();
            if(operationId <= sinceOperationId)
                continue;
            if(!statusFilter.isEmpty() && it.value().value(QStringLiteral("status")).toString() != statusFilter)
                continue;
            operations.append(it.value());
        }
        std::sort(operations.begin(), operations.end(), [](const QJsonObject& left, const QJsonObject& right)
        {
            return left.value(QStringLiteral("operation_id")).toVariant().toLongLong()
                < right.value(QStringLiteral("operation_id")).toVariant().toLongLong();
        });
        if(operations.size() > limit)
            operations = operations.mid(operations.size() - limit);
        QJsonArray operationArray;
        for(const auto& operation : std::as_const(operations))
            operationArray.append(operation);
        QJsonObject result;
        result[QStringLiteral("operations")] = operationArray;
        result[QStringLiteral("count")] = operationArray.size();
        result[QStringLiteral("since_operation_id")] = sinceOperationId;
        result[QStringLiteral("latest_operation_id")] = operationArray.isEmpty()
            ? QJsonValue(QJsonValue::Null)
            : operationArray.last().toObject().value(QStringLiteral("operation_id"));
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("debug.operation_claim"))
    {
        if(!params.contains(QStringLiteral("operation_id")))
        {
            sendError(socket, requestId, -32602, "operation_id is required");
            return;
        }
        bool ok = false;
        qint64 operationId = 0;
        const auto value = params.value(QStringLiteral("operation_id"));
        if(value.isDouble())
        {
            operationId = value.toVariant().toLongLong();
            ok = true;
        }
        else if(value.isString())
            operationId = value.toString().toLongLong(&ok);
        if(!ok || operationId < 1)
        {
            sendError(socket, requestId, -32602, "operation_id must be a positive integer");
            return;
        }
        const auto key = QString::number(operationId);
        if(!operationStates.contains(key))
        {
            sendError(socket, requestId, -32007, "operation_id was not found");
            return;
        }
        auto state = operationStates.value(key);
        const auto status = state.value(QStringLiteral("status")).toString();
        if(status == QStringLiteral("completed") || status == QStringLiteral("failed")
            || status == QStringLiteral("cancelled"))
        {
            sendError(socket, requestId, -32009, "operation is already terminal");
            return;
        }
        const auto ownerConnectionId = state.value(QStringLiteral("owner_connection_id")).toString();
        const auto currentConnectionId = connectionIds.value(socket);
        auto ownerConnected = false;
        for(auto it = connectionIds.constBegin(); it != connectionIds.constEnd(); ++it)
        {
            if(it.value() == ownerConnectionId)
            {
                ownerConnected = true;
                break;
            }
        }
        if(ownerConnected && ownerConnectionId != currentConnectionId)
        {
            sendError(socket, requestId, -32012, "operation is owned by another connected client");
            return;
        }
        state[QStringLiteral("owner_connection_id")] = currentConnectionId;
        state[QStringLiteral("owner_lost")] = false;
        state[QStringLiteral("claimed_at")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        operationStates.insert(key, state);
        QJsonObject result = state;
        result[QStringLiteral("claimed")] = true;
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("debug.cancel"))
    {
        if(!params.contains(QStringLiteral("operation_id")))
        {
            sendError(socket, requestId, -32602, "operation_id is required");
            return;
        }
        bool ok = false;
        qint64 operationId = 0;
        const auto value = params.value(QStringLiteral("operation_id"));
        if(value.isDouble())
        {
            operationId = value.toVariant().toLongLong();
            ok = true;
        }
        else if(value.isString())
            operationId = value.toString().toLongLong(&ok);
        if(!ok || operationId < 1)
        {
            sendError(socket, requestId, -32602, "operation_id must be a positive integer");
            return;
        }
        const auto operationKey = QString::number(operationId);
        if(operationStates.contains(operationKey))
        {
            const auto state = operationStates.value(operationKey);
            const auto ownerConnectionId = state.value(QStringLiteral("owner_connection_id")).toString();
            if(!ownerConnectionId.isEmpty() && ownerConnectionId != connectionIds.value(socket))
            {
                auto ownerConnected = false;
                for(auto it = connectionIds.constBegin(); it != connectionIds.constEnd(); ++it)
                {
                    if(it.value() == ownerConnectionId)
                    {
                        ownerConnected = true;
                        break;
                    }
                }
                sendError(socket, requestId, -32012, ownerConnected
                    ? "operation is owned by another connected client"
                    : "operation claim is required after owner disconnect");
                return;
            }
        }
        if(!cancellationHandler)
        {
            sendError(socket, requestId, -32008, "cancellation handler is unavailable");
            return;
        }
        std::string error;
        if(!cancellationHandler(operationId, error))
        {
            sendError(socket, requestId, -32009, error.empty() ? "operation cannot be cancelled" : error);
            return;
        }
        QJsonObject result;
        result[QStringLiteral("cancelled")] = true;
        result[QStringLiteral("operation_id")] = operationId;
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("debug.wait_for") || method == QStringLiteral("debug.wait_for_any") || method == QStringLiteral("debug.continue_until_any"))
    {
        if(requestId.isUndefined())
            return;
        constexpr int maxPendingWaitsPerConnection = 64;
        auto pendingForSocket = 0;
        for(const auto& pending : pendingWaits)
        {
            if(pending.socket == socket)
                ++pendingForSocket;
        }
        if(pendingForSocket >= maxPendingWaitsPerConnection)
        {
            sendError(socket, requestId, -32006, "too many pending debug.wait_for requests");
            return;
        }
        QString eventName;
        QSet<QString> eventNames;
        if(method == QStringLiteral("debug.wait_for_any") || method == QStringLiteral("debug.continue_until_any"))
        {
            const auto events = params.value(QStringLiteral("events"));
            if(!events.isArray() || events.toArray().isEmpty() || events.toArray().size() > 32)
            {
                sendError(socket, requestId, -32602, "events must contain 1 to 32 event names");
                return;
            }
            for(const auto& value : events.toArray())
            {
                if(!value.isString() || value.toString().isEmpty())
                {
                    sendError(socket, requestId, -32602, "events must contain non-empty strings");
                    return;
                }
                eventNames.insert(value.toString());
            }
        }
        else
        {
            eventName = params.value(QStringLiteral("event")).toString();
            if(eventName.isEmpty())
            {
                sendError(socket, requestId, -32602, "event is required");
                return;
            }
            eventNames.insert(eventName);
        }
        const auto afterEventSequence = params.contains(QStringLiteral("event_seq"))
            ? params.value(QStringLiteral("event_seq")).toVariant().toLongLong()
            : eventSequence;
        if(afterEventSequence < 0)
        {
            sendError(socket, requestId, -32602, "event_seq must be non-negative");
            return;
        }
        const auto timeoutMs = params.contains(QStringLiteral("timeout_ms"))
            ? params.value(QStringLiteral("timeout_ms")).toVariant().toLongLong()
            : 30000;
        if(timeoutMs < 1 || timeoutMs > 300000)
        {
            sendError(socket, requestId, -32602, "timeout_ms must be between 1 and 300000");
            return;
        }
        if(params.contains(QStringLiteral("operation_id")) && !params.value(QStringLiteral("operation_id")).isDouble())
        {
            sendError(socket, requestId, -32602, "operation_id must be a number");
            return;
        }
        PendingWait wait;
        wait.socket = socket;
        wait.id = requestId;
        wait.eventName = eventName;
        wait.eventNames = eventNames;
        wait.afterEventSequence = afterEventSequence;
        wait.operationId = params.contains(QStringLiteral("operation_id")) ? params.value(QStringLiteral("operation_id")).toVariant().toLongLong() : -1;
        wait.kind = params.value(QStringLiteral("kind")).toString();
        wait.address = params.value(QStringLiteral("address")).toString();
        wait.threadId = -1;
        if(params.contains(QStringLiteral("thread_id")))
        {
            const auto value = params.value(QStringLiteral("thread_id"));
            bool ok = false;
            if(value.isDouble())
            {
                wait.threadId = value.toVariant().toLongLong();
                ok = true;
            }
            else if(value.isString())
                wait.threadId = value.toString().toLongLong(&ok);
            if(!ok || wait.threadId < 1)
            {
                sendError(socket, requestId, -32602, "thread_id must be a positive integer");
                return;
            }
        }
        if(params.contains(QStringLiteral("ignore_first_chance_exceptions"))
            && !params.value(QStringLiteral("ignore_first_chance_exceptions")).isBool())
        {
            sendError(socket, requestId, -32602, "ignore_first_chance_exceptions must be a boolean");
            return;
        }
        wait.ignoreFirstChanceExceptions = params.value(QStringLiteral("ignore_first_chance_exceptions")).toBool(false);
        for(const auto& field : { QStringLiteral("pause_on_timeout"), QStringLiteral("pause_on_disconnect") })
        {
            if(params.contains(field) && !params.value(field).isBool())
            {
                sendError(socket, requestId, -32602, field.toStdString() + " must be a boolean");
                return;
            }
        }
        wait.pauseOnTimeout = params.value(QStringLiteral("pause_on_timeout")).toBool(true);
        wait.pauseOnDisconnect = params.value(QStringLiteral("pause_on_disconnect")).toBool(true);
        if(method == QStringLiteral("debug.continue_until_any"))
        {
            const auto requestKey = agentRequestKey(socket, requestId);
            if(executionBusy && executionRequestKey != requestKey)
            {
                QJsonObject details;
                details[QStringLiteral("active_command")] = executionCommand;
                if(executionOperationId > 0)
                    details[QStringLiteral("active_operation_id")] = executionOperationId;
                const auto detailsJson = QJsonDocument(details).toJson(QJsonDocument::Compact).toStdString();
                sendError(socket, requestId, -32014, "another execution operation is active: " + detailsJson);
                return;
            }
            executionBusy = true;
            executionRequestKey = requestKey;
            executionOperationId = 0;
            executionCommand = QStringLiteral("run");
        }
        wait.deadlineMs = QDateTime::currentMSecsSinceEpoch() + timeoutMs;
        wait.ownsExecution = method == QStringLiteral("debug.continue_until_any");
        pendingWaits.append(wait);
        if(method == QStringLiteral("debug.continue_until_any"))
            dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "run");
        if(!waitTimer.isActive())
            waitTimer.start();
        serviceWaiters();
    }
    else if(method == QStringLiteral("debug.wait_cancel"))
    {
        if(!params.contains(QStringLiteral("request_id")) || params.value(QStringLiteral("request_id")).isUndefined())
        {
            sendError(socket, requestId, -32602, "request_id is required");
            return;
        }
        const auto waitRequestId = params.value(QStringLiteral("request_id"));
        auto canceled = false;
        for(auto it = pendingWaits.begin(); it != pendingWaits.end(); ++it)
        {
            if(it->socket != socket || it->id != waitRequestId)
                continue;
            QJsonObject result;
            result[QStringLiteral("matched")] = false;
            result[QStringLiteral("cancelled")] = true;
            result[QStringLiteral("event_seq")] = eventSequence;
            sendResultValue(socket, it->id, result);
            if(it->ownsExecution)
                dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "pause");
            if(it->ownsExecution && executionBusy && executionRequestKey == agentRequestKey(it->socket, it->id))
            {
                executionBusy = false;
                executionOperationId = 0;
                executionRequestKey.clear();
                executionCommand.clear();
            }
            pendingWaits.erase(it);
            canceled = true;
            break;
        }
        if(pendingWaits.isEmpty() && pendingLaunches.isEmpty())
            waitTimer.stop();
        QJsonObject result;
        result[QStringLiteral("cancelled")] = canceled;
        result[QStringLiteral("request_id")] = waitRequestId;
        sendResultValue(socket, requestId, result);
    }
    else if(method == QStringLiteral("breakpoint.create"))
    {
        const auto kind = params.value(QStringLiteral("kind")).toString().toLower();
        const auto location = params.value(QStringLiteral("location")).toString();
        if(location.isEmpty())
        {
            sendError(socket, requestId, -32602, "location is required");
            return;
        }
        if(kind != QStringLiteral("software") && kind != QStringLiteral("hardware")
            && kind != QStringLiteral("memory") && kind != QStringLiteral("dll")
            && kind != QStringLiteral("exception"))
        {
            sendError(socket, requestId, -32602, "kind must be software, hardware, memory, dll, or exception");
            return;
        }

        const auto quotedLocation = agentCommandQuote(location);
        std::string command;
        std::string enableCommand;
        std::string disableCommand;
        std::string deleteCommand;
        if(kind == QStringLiteral("software"))
        {
            command = "bp " + quotedLocation;
            enableCommand = "bpe " + quotedLocation;
            disableCommand = "bpd " + quotedLocation;
            deleteCommand = "bc " + quotedLocation;
        }
        else if(kind == QStringLiteral("hardware"))
        {
            auto access = params.value(QStringLiteral("access")).toString().toLower();
            if(access.isEmpty())
                access = QStringLiteral("x");
            auto size = 1;
            if(params.contains(QStringLiteral("size")))
            {
                const auto sizeValue = params.value(QStringLiteral("size"));
                bool ok = sizeValue.isDouble();
                if(ok)
                    size = sizeValue.toInt();
                else if(sizeValue.isString())
                    size = sizeValue.toString().toInt(&ok);
                if(!ok)
                {
                    sendError(socket, requestId, -32602, "hardware size must be an integer");
                    return;
                }
            }
            if(access != QStringLiteral("x") && access != QStringLiteral("r") && access != QStringLiteral("w"))
            {
                sendError(socket, requestId, -32602, "hardware access must be x, r, or w");
                return;
            }
            if(size != 1 && size != 2 && size != 4 && size != 8)
            {
                sendError(socket, requestId, -32602, "hardware size must be 1, 2, 4, or 8");
                return;
            }
            if(access == QStringLiteral("x") && size != 1)
            {
                sendError(socket, requestId, -32602, "hardware execute breakpoints must use size 1");
                return;
            }
            if(size == 8 && sizeof(void*) < 8)
            {
                sendError(socket, requestId, -32602, "hardware size 8 is unavailable in a 32-bit debugger");
                return;
            }
            if(size > 1 && inspectionHandler)
            {
                QJsonObject evaluateParams;
                evaluateParams[QStringLiteral("expression")] = location;
                std::string evaluated;
                std::string evaluateError;
                if(inspectionHandler("evaluate", evaluateParams, evaluated, evaluateError))
                {
                    const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(evaluated));
                    const auto value = document.isObject()
                        ? document.object().value(QStringLiteral("value")).toString() : QString();
                    bool ok = false;
                    const auto address = value.toULongLong(&ok, 0);
                    if(ok && address % static_cast<qulonglong>(size) != 0)
                    {
                        sendError(socket, requestId, -32602, "hardware data breakpoint address must be aligned to its size");
                        return;
                    }
                }
            }
            command = "bph " + quotedLocation + ", " + access.toStdString() + ", " + std::to_string(size);
            enableCommand = "bphe " + quotedLocation;
            disableCommand = "bphd " + quotedLocation;
            deleteCommand = "bphc " + quotedLocation;
        }
        else if(kind == QStringLiteral("memory"))
        {
            auto access = params.value(QStringLiteral("access")).toString().toLower();
            if(access.isEmpty())
                access = QStringLiteral("a");
            if(access != QStringLiteral("a") && access != QStringLiteral("r")
                && access != QStringLiteral("w") && access != QStringLiteral("x"))
            {
                sendError(socket, requestId, -32602, "memory access must be a, r, w, or x");
                return;
            }
            const auto restore = !params.contains(QStringLiteral("restore")) || params.value(QStringLiteral("restore")).toBool();
            command = "bpm " + quotedLocation + ", " + (restore ? "1" : "0") + ", " + access.toStdString();
            enableCommand = "bpme " + quotedLocation;
            disableCommand = "bpmd " + quotedLocation;
            deleteCommand = "bpmc " + quotedLocation;
        }
        else if(kind == QStringLiteral("dll"))
        {
            auto mode = params.value(QStringLiteral("mode")).toString().toLower();
            if(mode.isEmpty())
                mode = QStringLiteral("a");
            if(mode != QStringLiteral("a") && mode != QStringLiteral("l") && mode != QStringLiteral("u"))
            {
                sendError(socket, requestId, -32602, "dll mode must be a, l, or u");
                return;
            }
            command = "bpdll " + quotedLocation + ", " + mode.toStdString();
            enableCommand = "bpedll " + quotedLocation;
            disableCommand = "bpddll " + quotedLocation;
            deleteCommand = "bcdll " + quotedLocation;
        }
        else
        {
            auto chance = params.value(QStringLiteral("chance")).toString().toLower();
            if(chance.isEmpty())
                chance = QStringLiteral("first");
            if(chance != QStringLiteral("first") && chance != QStringLiteral("second") && chance != QStringLiteral("all"))
            {
                sendError(socket, requestId, -32602, "exception chance must be first, second, or all");
                return;
            }
            command = "SetExceptionBPX " + quotedLocation + ", " + chance.toStdString();
            enableCommand = "EnableExceptionBPX " + quotedLocation;
            disableCommand = "DisableExceptionBPX " + quotedLocation;
            deleteCommand = "DeleteExceptionBPX " + quotedLocation;
        }

        QJsonObject breakpointProperties;
        for(const auto& property : { QStringLiteral("name"), QStringLiteral("condition"),
                                     QStringLiteral("log_message"), QStringLiteral("log_condition"),
                                     QStringLiteral("command"), QStringLiteral("command_condition") })
        {
            if(!params.contains(property))
                continue;
            if(property == QStringLiteral("condition"))
            {
                QString normalized;
                QString conditionError;
                if(!agentNormalizeCondition(params.value(property), normalized, conditionError))
                {
                    sendError(socket, requestId, -32602, conditionError.toStdString());
                    return;
                }
                breakpointProperties[property] = normalized;
                continue;
            }
            if(!params.value(property).isString())
            {
                sendError(socket, requestId, -32602, property.toStdString() + " must be a string");
                return;
            }
            breakpointProperties[property] = params.value(property);
        }
        for(const auto& property : { QStringLiteral("fast_resume"), QStringLiteral("single_shot"), QStringLiteral("silent") })
        {
            if(!params.contains(property))
                continue;
            if(!params.value(property).isBool())
            {
                sendError(socket, requestId, -32602, property.toStdString() + " must be boolean");
                return;
            }
            breakpointProperties[property] = params.value(property);
        }
        auto propertyPrefix = [&](const QString& property)
        {
            if(kind == QStringLiteral("software"))
                return property == QStringLiteral("name") ? QStringLiteral("SetBreakpointName ")
                    : property == QStringLiteral("condition") ? QStringLiteral("SetBreakpointCondition ")
                    : property == QStringLiteral("log_message") ? QStringLiteral("SetBreakpointLog ")
                    : property == QStringLiteral("log_condition") ? QStringLiteral("SetBreakpointLogCondition ")
                    : property == QStringLiteral("command") ? QStringLiteral("SetBreakpointCommand ")
                    : property == QStringLiteral("command_condition") ? QStringLiteral("SetBreakpointCommandCondition ")
                    : property == QStringLiteral("fast_resume") ? QStringLiteral("SetBreakpointFastResume ")
                    : property == QStringLiteral("single_shot") ? QStringLiteral("SetBreakpointSingleshoot ")
                    : QStringLiteral("SetBreakpointSilent ");
            if(kind == QStringLiteral("hardware"))
                return property == QStringLiteral("name") ? QStringLiteral("SetHardwareBreakpointName ")
                    : property == QStringLiteral("condition") ? QStringLiteral("SetHardwareBreakpointCondition ")
                    : property == QStringLiteral("log_message") ? QStringLiteral("SetHardwareBreakpointLog ")
                    : property == QStringLiteral("log_condition") ? QStringLiteral("SetHardwareBreakpointLogCondition ")
                    : property == QStringLiteral("command") ? QStringLiteral("SetHardwareBreakpointCommand ")
                    : property == QStringLiteral("command_condition") ? QStringLiteral("SetHardwareBreakpointCommandCondition ")
                    : property == QStringLiteral("fast_resume") ? QStringLiteral("SetHardwareBreakpointFastResume ")
                    : property == QStringLiteral("single_shot") ? QStringLiteral("SetHardwareBreakpointSingleshoot ")
                    : QStringLiteral("SetHardwareBreakpointSilent ");
            if(kind == QStringLiteral("memory"))
                return property == QStringLiteral("name") ? QStringLiteral("SetMemoryBreakpointName ")
                    : property == QStringLiteral("condition") ? QStringLiteral("SetMemoryBreakpointCondition ")
                    : property == QStringLiteral("log_message") ? QStringLiteral("SetMemoryBreakpointLog ")
                    : property == QStringLiteral("log_condition") ? QStringLiteral("SetMemoryBreakpointLogCondition ")
                    : property == QStringLiteral("command") ? QStringLiteral("SetMemoryBreakpointCommand ")
                    : property == QStringLiteral("command_condition") ? QStringLiteral("SetMemoryBreakpointCommandCondition ")
                    : property == QStringLiteral("fast_resume") ? QStringLiteral("SetMemoryBreakpointFastResume ")
                    : property == QStringLiteral("single_shot") ? QStringLiteral("SetMemoryBreakpointSingleshoot ")
                    : QStringLiteral("SetMemoryBreakpointSilent ");
            if(kind == QStringLiteral("dll"))
                return property == QStringLiteral("name") ? QStringLiteral("SetLibrarianBreakpointName ")
                    : property == QStringLiteral("condition") ? QStringLiteral("SetLibrarianBreakpointCondition ")
                    : property == QStringLiteral("log_message") ? QStringLiteral("SetLibrarianBreakpointLog ")
                    : property == QStringLiteral("log_condition") ? QStringLiteral("SetLibrarianBreakpointLogCondition ")
                    : property == QStringLiteral("command") ? QStringLiteral("SetLibrarianBreakpointCommand ")
                    : property == QStringLiteral("command_condition") ? QStringLiteral("SetLibrarianBreakpointCommandCondition ")
                    : property == QStringLiteral("fast_resume") ? QStringLiteral("SetLibrarianBreakpointFastResume ")
                    : property == QStringLiteral("single_shot") ? QStringLiteral("SetLibrarianBreakpointSingleshoot ")
                    : QStringLiteral("SetLibrarianBreakpointSilent ");
            return property == QStringLiteral("name") ? QStringLiteral("SetExceptionBreakpointName ")
                : property == QStringLiteral("condition") ? QStringLiteral("SetExceptionBreakpointCondition ")
                : property == QStringLiteral("log_message") ? QStringLiteral("SetExceptionBreakpointLog ")
                : property == QStringLiteral("log_condition") ? QStringLiteral("SetExceptionBreakpointLogCondition ")
                : property == QStringLiteral("command") ? QStringLiteral("SetExceptionBreakpointCommand ")
                : property == QStringLiteral("command_condition") ? QStringLiteral("SetExceptionBreakpointCommandCondition ")
                : property == QStringLiteral("fast_resume") ? QStringLiteral("SetExceptionBreakpointFastResume ")
                : property == QStringLiteral("single_shot") ? QStringLiteral("SetExceptionBreakpointSingleshoot ")
                : QStringLiteral("SetExceptionBreakpointSilent ");
        };
        for(auto it = breakpointProperties.constBegin(); it != breakpointProperties.constEnd(); ++it)
        {
            const auto value = it.value().isBool() ? (it.value().toBool() ? std::string("1") : std::string("0"))
                                                   : agentCommandQuote(it.value().toString());
            command += "; " + propertyPrefix(it.key()).toStdString() + quotedLocation + ", " + value;
        }

        QString resolvedAddress;
        if(inspectionHandler)
        {
            QJsonObject evaluateParams;
            evaluateParams[QStringLiteral("expression")] = location;
            std::string evaluated;
            std::string evaluateError;
            if(inspectionHandler("evaluate", evaluateParams, evaluated, evaluateError))
            {
                const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(evaluated));
                if(document.isObject())
                    resolvedAddress = document.object().value(QStringLiteral("value")).toString().toLower();
            }
        }
        const auto breakpointId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        TypedBreakpoint breakpoint{ kind, location, resolvedAddress, breakpointProperties, command, deleteCommand, enableCommand, disableCommand };
        typedBreakpoints.insert(breakpointId, breakpoint);
        QJsonObject fieldsObject;
        fieldsObject[QStringLiteral("breakpoint_id")] = breakpointId;
        fieldsObject[QStringLiteral("breakpoint_kind")] = kind;
        fieldsObject[QStringLiteral("breakpoint_location")] = location;
        if(!resolvedAddress.isEmpty())
            fieldsObject[QStringLiteral("breakpoint_resolved_address")] = resolvedAddress;
        fieldsObject[QStringLiteral("breakpoint_properties")] = breakpointProperties;
        const auto fieldsJson = QJsonDocument(fieldsObject).toJson(QJsonDocument::Compact).toStdString();
        dispatchCommand(socket, requestId, command, "," + fieldsJson.substr(1, fieldsJson.size() - 2));
    }
    else if(method == QStringLiteral("breakpoint.batch"))
    {
        const auto operations = params.value(QStringLiteral("operations"));
        if(!operations.isArray() || operations.toArray().isEmpty() || operations.toArray().size() > 64)
        {
            sendError(socket, requestId, -32602, "operations must contain 1 to 64 items");
            return;
        }
        QJsonArray batch;
        QSet<QString> seen;
        QHash<QString, TypedBreakpoint> pendingCreated;
        std::string command;
        for(const auto& value : operations.toArray())
        {
            if(!value.isObject())
            {
                sendError(socket, requestId, -32602, "each breakpoint batch operation must be an object");
                return;
            }
            const auto operation = value.toObject();
            const auto action = operation.value(QStringLiteral("action")).toString().toLower();
            const auto breakpointId = operation.value(QStringLiteral("breakpoint_id")).toString();
            if(action != QStringLiteral("enable") && action != QStringLiteral("disable")
                && action != QStringLiteral("delete") && action != QStringLiteral("update")
                && action != QStringLiteral("hit_count_reset") && action != QStringLiteral("create"))
            {
                sendError(socket, requestId, -32602, "breakpoint batch action must be create, enable, disable, delete, update, or hit_count_reset");
                return;
            }
            if(action == QStringLiteral("create"))
            {
                auto createParams = operation;
                if(operation.contains(QStringLiteral("properties")))
                {
                    if(!operation.value(QStringLiteral("properties")).isObject())
                    {
                        sendError(socket, requestId, -32602, "create properties must be an object");
                        return;
                    }
                    const auto properties = operation.value(QStringLiteral("properties")).toObject();
                    for(auto propertyIt = properties.constBegin(); propertyIt != properties.constEnd(); ++propertyIt)
                        createParams[propertyIt.key()] = propertyIt.value();
                }
                AgentBreakpointBuild build;
                QString buildError;
                if(!agentBuildBreakpoint(createParams, build, buildError))
                {
                    sendError(socket, requestId, -32602, buildError.toStdString());
                    return;
                }
                QString resolvedAddress;
                if(inspectionHandler)
                {
                    QJsonObject evaluateParams;
                    evaluateParams[QStringLiteral("expression")] = build.location;
                    std::string evaluated;
                    std::string evaluateError;
                    if(inspectionHandler("evaluate", evaluateParams, evaluated, evaluateError))
                    {
                        const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(evaluated));
                        if(document.isObject())
                            resolvedAddress = document.object().value(QStringLiteral("value")).toString().toLower();
                    }
                }
                const auto breakpointId = QUuid::createUuid().toString(QUuid::WithoutBraces);
                pendingCreated.insert(breakpointId, TypedBreakpoint{
                    build.kind, build.location, resolvedAddress, build.properties, build.createCommand,
                    build.deleteCommand, build.enableCommand, build.disableCommand
                });
                QJsonObject item;
                item[QStringLiteral("action")] = action;
                item[QStringLiteral("breakpoint_id")] = breakpointId;
                item[QStringLiteral("breakpoint_kind")] = build.kind;
                item[QStringLiteral("breakpoint_location")] = build.location;
                item[QStringLiteral("breakpoint_properties")] = build.properties;
                if(!resolvedAddress.isEmpty())
                    item[QStringLiteral("breakpoint_resolved_address")] = resolvedAddress;
                if(!command.empty())
                    command += "; ";
                command += build.createCommand;
                batch.append(item);
                continue;
            }
            const auto found = typedBreakpoints.find(breakpointId);
            if(breakpointId.isEmpty() || found == typedBreakpoints.end())
            {
                sendError(socket, requestId, -32009, "unknown breakpoint_id in batch");
                return;
            }
            if(seen.contains(breakpointId))
            {
                sendError(socket, requestId, -32602, "breakpoint_id may occur only once in a batch");
                return;
            }
            seen.insert(breakpointId);
            const auto& breakpoint = found.value();
            QJsonObject item;
            item[QStringLiteral("action")] = action;
            item[QStringLiteral("breakpoint_id")] = breakpointId;
            item[QStringLiteral("breakpoint_kind")] = breakpoint.kind;
            item[QStringLiteral("breakpoint_location")] = breakpoint.location;
            if(action == QStringLiteral("update"))
            {
                const auto propertiesValue = operation.value(QStringLiteral("properties"));
                if(!propertiesValue.isObject() || propertiesValue.toObject().isEmpty())
                {
                    sendError(socket, requestId, -32602, "update batch operation requires a non-empty properties object");
                    return;
                }
                const QSet<QString> supportedProperties{
                    QStringLiteral("name"), QStringLiteral("condition"),
                    QStringLiteral("log_message"), QStringLiteral("log_condition"),
                    QStringLiteral("command"), QStringLiteral("command_condition"),
                    QStringLiteral("fast_resume"), QStringLiteral("single_shot"),
                    QStringLiteral("silent")
                };
                QString breakpointFamily;
                if(breakpoint.kind == QStringLiteral("software"))
                    breakpointFamily = QStringLiteral("Breakpoint");
                else if(breakpoint.kind == QStringLiteral("hardware"))
                    breakpointFamily = QStringLiteral("HardwareBreakpoint");
                else if(breakpoint.kind == QStringLiteral("memory"))
                    breakpointFamily = QStringLiteral("MemoryBreakpoint");
                else if(breakpoint.kind == QStringLiteral("dll"))
                    breakpointFamily = QStringLiteral("LibrarianBreakpoint");
                else
                    breakpointFamily = QStringLiteral("ExceptionBreakpoint");

                auto properties = propertiesValue.toObject();
                if(properties.contains(QStringLiteral("condition")))
                {
                    QString normalized;
                    QString conditionError;
                    if(!agentNormalizeCondition(properties.value(QStringLiteral("condition")), normalized, conditionError))
                    {
                        sendError(socket, requestId, -32602, conditionError.toStdString());
                        return;
                    }
                    properties[QStringLiteral("condition")] = normalized;
                }
                for(auto propertyIt = properties.constBegin(); propertyIt != properties.constEnd(); ++propertyIt)
                {
                    const auto property = propertyIt.key();
                    const auto value = propertyIt.value();
                    if(!supportedProperties.contains(property))
                    {
                        sendError(socket, requestId, -32602, property.toStdString() + " is not a supported breakpoint property");
                        return;
                    }
                    std::string quotedValue;
                    if(property == QStringLiteral("fast_resume") || property == QStringLiteral("single_shot")
                        || property == QStringLiteral("silent"))
                    {
                        if(!value.isBool())
                        {
                            sendError(socket, requestId, -32602, property.toStdString() + " must be boolean");
                            return;
                        }
                        quotedValue = value.toBool() ? "1" : "0";
                    }
                    else
                    {
                        if(!value.isString())
                        {
                            sendError(socket, requestId, -32602, property.toStdString() + " must be a string");
                            return;
                        }
                        quotedValue = agentCommandQuote(value.toString());
                    }
                    const auto suffix = property == QStringLiteral("name") ? QStringLiteral("Name ")
                        : property == QStringLiteral("condition") ? QStringLiteral("Condition ")
                        : property == QStringLiteral("log_message") ? QStringLiteral("Log ")
                        : property == QStringLiteral("log_condition") ? QStringLiteral("LogCondition ")
                        : property == QStringLiteral("command") ? QStringLiteral("Command ")
                        : property == QStringLiteral("command_condition") ? QStringLiteral("CommandCondition ")
                        : property == QStringLiteral("fast_resume") ? QStringLiteral("FastResume ")
                        : property == QStringLiteral("single_shot") ? QStringLiteral("Singleshoot ")
                        : QStringLiteral("Silent ");
                    if(!command.empty())
                        command += "; ";
                    command += "Set" + breakpointFamily.toStdString() + suffix.toStdString()
                        + agentCommandQuote(breakpoint.location) + ", " + quotedValue;
                }
                item[QStringLiteral("breakpoint_properties")] = properties;
            }
            else if(action == QStringLiteral("hit_count_reset"))
            {
                auto hitCount = 0;
                if(operation.contains(QStringLiteral("hit_count")))
                {
                    const auto value = operation.value(QStringLiteral("hit_count"));
                    bool ok = value.isDouble();
                    if(ok)
                        hitCount = value.toInt();
                    else if(value.isString())
                        hitCount = value.toString().toInt(&ok);
                    if(!ok || hitCount < 0)
                    {
                        sendError(socket, requestId, -32602, "hit_count must be a non-negative integer");
                        return;
                    }
                }
                QString breakpointFamily;
                if(breakpoint.kind == QStringLiteral("software"))
                    breakpointFamily = QStringLiteral("Breakpoint");
                else if(breakpoint.kind == QStringLiteral("hardware"))
                    breakpointFamily = QStringLiteral("HardwareBreakpoint");
                else if(breakpoint.kind == QStringLiteral("memory"))
                    breakpointFamily = QStringLiteral("MemoryBreakpoint");
                else if(breakpoint.kind == QStringLiteral("dll"))
                    breakpointFamily = QStringLiteral("LibrarianBreakpoint");
                else
                    breakpointFamily = QStringLiteral("ExceptionBreakpoint");
                if(!command.empty())
                    command += "; ";
                command += "Reset" + breakpointFamily.toStdString() + "HitCount "
                    + agentCommandQuote(breakpoint.location) + ", " + std::to_string(hitCount);
                item[QStringLiteral("hit_count")] = hitCount;
            }
            else
            {
                const auto operationCommand = action == QStringLiteral("enable") ? breakpoint.enableCommand
                    : action == QStringLiteral("disable") ? breakpoint.disableCommand : breakpoint.deleteCommand;
                if(!command.empty())
                    command += "; ";
                command += operationCommand;
            }
            batch.append(item);
        }
        for(auto it = pendingCreated.constBegin(); it != pendingCreated.constEnd(); ++it)
            typedBreakpoints.insert(it.key(), it.value());
        QJsonObject fieldsObject;
        fieldsObject[QStringLiteral("breakpoint_batch")] = batch;
        fieldsObject[QStringLiteral("breakpoint_batch_count")] = batch.size();
        const auto fieldsJson = QJsonDocument(fieldsObject).toJson(QJsonDocument::Compact).toStdString();
        dispatchCommand(socket, requestId, command, "," + fieldsJson.substr(1, fieldsJson.size() - 2));
    }
    else if(method == QStringLiteral("breakpoint.enable") || method == QStringLiteral("breakpoint.disable") || method == QStringLiteral("breakpoint.delete"))
    {
        const auto breakpointId = params.value(QStringLiteral("breakpoint_id")).toString();
        const auto found = typedBreakpoints.find(breakpointId);
        if(breakpointId.isEmpty() || found == typedBreakpoints.end())
        {
            sendError(socket, requestId, -32009, "unknown breakpoint_id");
            return;
        }
        const auto& breakpoint = found.value();
        QJsonObject fieldsObject;
        fieldsObject[QStringLiteral("breakpoint_id")] = breakpointId;
        fieldsObject[QStringLiteral("breakpoint_kind")] = breakpoint.kind;
        fieldsObject[QStringLiteral("breakpoint_location")] = breakpoint.location;
        const auto fieldsJson = QJsonDocument(fieldsObject).toJson(QJsonDocument::Compact).toStdString();
        const auto resultFields = "," + fieldsJson.substr(1, fieldsJson.size() - 2);
        if(method == QStringLiteral("breakpoint.enable"))
            dispatchCommand(socket, requestId, breakpoint.enableCommand, resultFields);
        else if(method == QStringLiteral("breakpoint.disable"))
            dispatchCommand(socket, requestId, breakpoint.disableCommand, resultFields);
        else
        {
            dispatchCommand(socket, requestId, breakpoint.deleteCommand, resultFields);
        }
    }
    else if(method == QStringLiteral("breakpoint.update") || method == QStringLiteral("breakpoint.hit_count_reset"))
    {
        const auto breakpointId = params.value(QStringLiteral("breakpoint_id")).toString();
        const auto found = typedBreakpoints.find(breakpointId);
        if(breakpointId.isEmpty() || found == typedBreakpoints.end())
        {
            sendError(socket, requestId, -32009, "unknown breakpoint_id");
            return;
        }
        const auto& breakpoint = found.value();
        const auto quotedLocation = agentCommandQuote(breakpoint.location);
        const auto quotedLocationText = QString::fromStdString(quotedLocation);
        const auto kind = breakpoint.kind;
        std::string command;
        QJsonObject updateProperties;
        auto resetHitCount = -1;

        auto commandFor = [&](const QString& software, const QString& hardware,
                              const QString& memory, const QString& dll,
                              const QString& exception)
        {
            if(kind == QStringLiteral("software"))
                return software.toStdString();
            if(kind == QStringLiteral("hardware"))
                return hardware.toStdString();
            if(kind == QStringLiteral("memory"))
                return memory.toStdString();
            if(kind == QStringLiteral("dll"))
                return dll.toStdString();
            return exception.toStdString();
        };

        if(method == QStringLiteral("breakpoint.hit_count_reset"))
        {
            auto hitCount = 0;
            if(params.contains(QStringLiteral("hit_count")))
            {
                const auto value = params.value(QStringLiteral("hit_count"));
                bool ok = value.isDouble();
                if(ok)
                    hitCount = value.toInt();
                else if(value.isString())
                    hitCount = value.toString().toInt(&ok);
                if(!ok || hitCount < 0)
                {
                    sendError(socket, requestId, -32602, "hit_count must be a non-negative integer");
                    return;
                }
            }
            command = commandFor(QStringLiteral("ResetBreakpointHitCount ") + quotedLocationText,
                                 QStringLiteral("ResetHardwareBreakpointHitCount ") + quotedLocationText,
                                 QStringLiteral("ResetMemoryBreakpointHitCount ") + quotedLocationText,
                                 QStringLiteral("ResetLibrarianBreakpointHitCount ") + quotedLocationText,
                                 QStringLiteral("ResetExceptionBreakpointHitCount ") + quotedLocationText);
            command += ", " + std::to_string(hitCount);
            resetHitCount = hitCount;
        }
        else
        {
            for(const auto& candidate : { QStringLiteral("name"), QStringLiteral("condition"),
                                          QStringLiteral("log_message"), QStringLiteral("log_condition"),
                                          QStringLiteral("command"), QStringLiteral("command_condition"),
                                          QStringLiteral("fast_resume"), QStringLiteral("single_shot"),
                                          QStringLiteral("silent") })
            {
                if(params.contains(candidate))
                    updateProperties[candidate] = params.value(candidate);
            }
            if(params.contains(QStringLiteral("properties")))
            {
                if(!params.value(QStringLiteral("properties")).isObject())
                {
                    sendError(socket, requestId, -32602, "properties must be an object");
                    return;
                }
                const auto object = params.value(QStringLiteral("properties")).toObject();
                for(auto it = object.constBegin(); it != object.constEnd(); ++it)
                    updateProperties[it.key()] = it.value();
            }

            if(updateProperties.isEmpty())
            {
                sendError(socket, requestId, -32602, "breakpoint.update requires a property or properties object");
                return;
            }
            if(updateProperties.contains(QStringLiteral("condition")))
            {
                QString normalized;
                QString conditionError;
                if(!agentNormalizeCondition(updateProperties.value(QStringLiteral("condition")), normalized, conditionError))
                {
                    sendError(socket, requestId, -32602, conditionError.toStdString());
                    return;
                }
                updateProperties[QStringLiteral("condition")] = normalized;
            }

            const QSet<QString> supportedProperties{
                QStringLiteral("name"), QStringLiteral("condition"),
                QStringLiteral("log_message"), QStringLiteral("log_condition"),
                QStringLiteral("command"), QStringLiteral("command_condition"),
                QStringLiteral("fast_resume"), QStringLiteral("single_shot"),
                QStringLiteral("silent")
            };
            QString breakpointFamily;
            if(kind == QStringLiteral("software"))
                breakpointFamily = QStringLiteral("Breakpoint");
            else if(kind == QStringLiteral("hardware"))
                breakpointFamily = QStringLiteral("HardwareBreakpoint");
            else if(kind == QStringLiteral("memory"))
                breakpointFamily = QStringLiteral("MemoryBreakpoint");
            else if(kind == QStringLiteral("dll"))
                breakpointFamily = QStringLiteral("LibrarianBreakpoint");
            else
                breakpointFamily = QStringLiteral("ExceptionBreakpoint");

            for(auto it = updateProperties.constBegin(); it != updateProperties.constEnd(); ++it)
            {
                const auto property = it.key();
                const auto value = it.value();
                if(!supportedProperties.contains(property))
                {
                    sendError(socket, requestId, -32602, property.toStdString() + " is not a supported breakpoint property");
                    return;
                }
                std::string quotedValue;
                if(property == QStringLiteral("fast_resume") || property == QStringLiteral("single_shot") || property == QStringLiteral("silent"))
                {
                    if(!value.isBool())
                    {
                        sendError(socket, requestId, -32602, property.toStdString() + " must be boolean");
                        return;
                    }
                    quotedValue = value.toBool() ? "1" : "0";
                }
                else
                {
                    if(!value.isString())
                    {
                        sendError(socket, requestId, -32602, property.toStdString() + " must be a string");
                        return;
                    }
                    quotedValue = agentCommandQuote(value.toString());
                }
                const auto suffix = property == QStringLiteral("name") ? QStringLiteral("Name ")
                    : property == QStringLiteral("condition") ? QStringLiteral("Condition ")
                    : property == QStringLiteral("log_message") ? QStringLiteral("Log ")
                    : property == QStringLiteral("log_condition") ? QStringLiteral("LogCondition ")
                    : property == QStringLiteral("command") ? QStringLiteral("Command ")
                    : property == QStringLiteral("command_condition") ? QStringLiteral("CommandCondition ")
                    : property == QStringLiteral("fast_resume") ? QStringLiteral("FastResume ")
                    : property == QStringLiteral("single_shot") ? QStringLiteral("Singleshoot ")
                    : QStringLiteral("Silent ");
                if(!command.empty())
                    command += "; ";
                command += "Set" + breakpointFamily.toStdString() + suffix.toStdString()
                    + quotedLocation + ", " + quotedValue;
            }
        }

        QJsonObject fieldsObject;
        fieldsObject[QStringLiteral("breakpoint_id")] = breakpointId;
        fieldsObject[QStringLiteral("breakpoint_kind")] = breakpoint.kind;
        fieldsObject[QStringLiteral("breakpoint_location")] = breakpoint.location;
        if(method == QStringLiteral("breakpoint.update"))
            fieldsObject[QStringLiteral("breakpoint_properties")] = updateProperties;
        else
            fieldsObject[QStringLiteral("breakpoint_hit_count")] = resetHitCount;
        const auto fieldsJson = QJsonDocument(fieldsObject).toJson(QJsonDocument::Compact).toStdString();
        dispatchCommand(socket, requestId, command, "," + fieldsJson.substr(1, fieldsJson.size() - 2));
    }
    else if(method == QStringLiteral("breakpoint.set"))
    {
        const auto expression = params.value(QStringLiteral("expression")).toString();
        if(expression.isEmpty())
        {
            sendError(socket, requestId, -32602, "expression is required");
            return;
        }
        dispatchCommand(socket, requestId, "bp " + agentCommandQuote(expression));
    }
    else if(method == QStringLiteral("breakpoint.remove"))
    {
        const auto expression = params.value(QStringLiteral("expression")).toString();
        if(expression.isEmpty())
        {
            sendError(socket, requestId, -32602, "expression is required");
            return;
        }
        dispatchCommand(socket, requestId, "bc " + agentCommandQuote(expression));
    }
    else if(method == QStringLiteral("session.close"))
    {
        sendAccepted(socket, requestId, "session.close");
        if(shutdownHandler)
            QTimer::singleShot(50, this, [this]()
            {
                if(shutdownHandler)
                    shutdownHandler();
            });
    }
    else
    {
        sendError(socket, requestId, -32601, "Method not found");
    }
}

void AgentServer::sendJson(QWebSocket* socket, const QString& message)
{
    if(socket != nullptr && socket->state() == QAbstractSocket::ConnectedState)
    {
        if(message.toUtf8().size() > agentMaxMessageBytes)
        {
            socket->close(QWebSocketProtocol::CloseCodeTooMuchData, QStringLiteral("response too large"));
            return;
        }
        if(maxQueuedBytes > 0 && socket->bytesToWrite() > static_cast<qint64>(maxQueuedBytes))
        {
            socket->close(QWebSocketProtocol::CloseCodeBadOperation, QStringLiteral("send queue limit exceeded"));
            return;
        }
        socket->sendTextMessage(message);
    }
}

void AgentServer::sendResult(QWebSocket* socket, const RequestId& id, const std::string& resultJson)
{
    const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(resultJson));
    const auto result = document.isObject() ? document.object() : QJsonObject();
    const auto operationId = result.value(QStringLiteral("operation_id")).toVariant().toLongLong();
    if(operationId > 0)
    {
        const auto key = QString::number(operationId);
        QJsonObject state;
        state[QStringLiteral("operation_id")] = operationId;
        state[QStringLiteral("status")] = QStringLiteral("accepted");
        state[QStringLiteral("owner_connection_id")] = connectionIds.value(socket);
        state[QStringLiteral("request_id")] = id;
        if(result.contains(QStringLiteral("success")))
            state[QStringLiteral("success")] = result.value(QStringLiteral("success"));
        operationStates.insert(key, state);
        const auto pendingKey = agentRequestKey(socket, id);
        if(pendingRunUntilIgnoreCounts.contains(pendingKey))
            runUntilIgnoreCounts.insert(operationId, pendingRunUntilIgnoreCounts.take(pendingKey));
        constexpr int maxOperationStates = 1024;
        while(operationStates.size() > maxOperationStates)
            operationStates.erase(operationStates.begin());
        for(auto it = pendingLaunches.begin(); it != pendingLaunches.end(); ++it)
        {
            if(it->socket != socket || it->id != id)
                continue;
            it->operationId = operationId;
            if(!result.value(QStringLiteral("success")).toBool())
                pendingLaunches.erase(it);
            break;
        }
    }
    if(executionBusy && socket != nullptr && executionRequestKey == agentRequestKey(socket, id))
    {
        executionOperationId = operationId;
        // Keep the admission occupied until the asynchronous command reaches a
        // terminal event.  The response from dispatchCommand only means that
        // the operation was accepted, not that the target stopped.
        if(operationId <= 0)
        {
            executionBusy = false;
            executionRequestKey.clear();
            executionCommand.clear();
        }
    }
    sendResultValue(socket, id, result);
}

void AgentServer::sendResultValue(QWebSocket* socket, const RequestId& id, const QJsonValue& result)
{
    if(id.isUndefined())
        return;
    QJsonObject response;
    response[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    response[QStringLiteral("id")] = id;
    response[QStringLiteral("result")] = result;
    sendJson(socket, QString::fromUtf8(QJsonDocument(response).toJson(QJsonDocument::Compact)));
}

void AgentServer::sendAccepted(QWebSocket* socket, const RequestId& id, const std::string& operation)
{
    sendResult(socket, id, std::string("{\"accepted\":true,\"operation\":\"") + operation + "\"}");
}

void AgentServer::sendError(QWebSocket* socket, const RequestId& id, int code, const std::string& message)
{
    if(id.isUndefined())
        return;
    QJsonObject error;
    error[QStringLiteral("code")] = code;
    error[QStringLiteral("message")] = QString::fromStdString(message);
    QJsonObject response;
    response[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    response[QStringLiteral("id")] = id;
    response[QStringLiteral("error")] = error;
    sendJson(socket, QString::fromUtf8(QJsonDocument(response).toJson(QJsonDocument::Compact)));
}

void AgentServer::sendEvent(const std::string& method, const std::string& paramsJson)
{
    QMetaObject::invokeMethod(this, [this, method, paramsJson]()
    {
        sendEventOnThread(method, paramsJson);
    }, Qt::QueuedConnection);
}

void AgentServer::sendEventOnThread(const std::string& method, const std::string& paramsJson)
{
    const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(paramsJson));
    auto params = document.isObject() ? document.object() : QJsonObject();
    if(params.contains(QStringLiteral("stop_id")))
    {
        const auto stopValue = params.value(QStringLiteral("stop_id"));
        if(stopValue.isDouble())
            currentStopId = stopValue.toVariant().toLongLong();
        else if(stopValue.isString())
            currentStopId = stopValue.toString().toLongLong();
    }
    if(method == "event.initial_break" || method == "event.breakpoint_hit"
        || method == "event.exception" || method == "event.debug_stopped")
    {
        QJsonArray watchValues;
        QJsonArray changedWatches;
        for(auto it = watchExpressions.begin(); it != watchExpressions.end(); ++it)
        {
            auto& watch = it.value();
            if(!watch.enabled)
                continue;
            const auto hadPrevious = watch.hasLastValue;
            const auto previousValid = watch.lastValid;
            const auto previousValue = watch.lastValue;
            QJsonObject value;
            value[QStringLiteral("watch_id")] = it.key();
            value[QStringLiteral("expression")] = watch.expression;
            value[QStringLiteral("name")] = watch.name;
            value[QStringLiteral("valid")] = false;
            std::string captured;
            std::string captureError;
            if(inspectionHandler)
            {
                QJsonObject evaluateParams;
                evaluateParams[QStringLiteral("expression")] = watch.expression;
                if(inspectionHandler("evaluate", evaluateParams, captured, captureError))
                {
                    const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(captured));
                    if(document.isObject())
                    {
                        const auto evaluated = document.object();
                        const auto evaluatedValue = evaluated.value(QStringLiteral("value")).toString();
                        value[QStringLiteral("valid")] = true;
                        value[QStringLiteral("value")] = evaluatedValue;
                        watch.lastValid = true;
                        watch.lastValue = evaluatedValue;
                        watch.lastError.clear();
                    }
                    else
                        watch.lastError = QStringLiteral("evaluate returned invalid JSON");
                }
                else
                    watch.lastError = QString::fromStdString(captureError);
            }
            if(!value.value(QStringLiteral("valid")).toBool())
            {
                watch.lastValid = false;
                value[QStringLiteral("error")] = watch.lastError;
            }
            const auto changed = hadPrevious && (previousValid != watch.lastValid
                || (watch.lastValid && previousValue != watch.lastValue));
            value[QStringLiteral("changed")] = changed;
            watch.hasLastValue = true;
            watchValues.append(value);
            if(changed)
                changedWatches.append(value);
        }
        if(!watchValues.isEmpty())
            params[QStringLiteral("watch_values")] = watchValues;
        if(!changedWatches.isEmpty())
            params[QStringLiteral("watch_changed")] = changedWatches;
    }
    if(method == "event.breakpoint_hit")
    {
        auto hitAddress = params.value(QStringLiteral("breakpoint_address")).toString().toLower();
        if(hitAddress.isEmpty())
        {
            const auto detail = params.value(QStringLiteral("breakpoint_hit_detail")).toObject();
            hitAddress = detail.value(QStringLiteral("breakpoint_address")).toString().toLower();
        }
        if(hitAddress.isEmpty())
        {
            const auto detail = params.value(QStringLiteral("breakpoint_hit_detail")).toObject();
            const auto slotArray = detail.value(QStringLiteral("slots")).toArray();
            if(slotArray.size() == 1)
                hitAddress = slotArray.first().toObject().value(QStringLiteral("address")).toString().toLower();
        }
        if(hitAddress.isEmpty())
            hitAddress = params.value(QStringLiteral("address")).toString().toLower();
        if(!hitAddress.isEmpty())
        {
            QJsonArray matchedBreakpointIds;
            QJsonObject matchedHitCounts;
            QString matchedKind;
            QString matchedLocation;
            auto hitThreadId = params.value(QStringLiteral("thread_id")).toVariant().toLongLong();
            const auto detail = params.value(QStringLiteral("breakpoint_hit_detail")).toObject();
            bool rangeBaseOk = false;
            bool rangeSizeOk = false;
            const auto rangeBase = detail.value(QStringLiteral("breakpoint_address")).toString().toULongLong(&rangeBaseOk, 0);
            const auto rangeSize = detail.value(QStringLiteral("breakpoint_size")).toVariant().toULongLong(&rangeSizeOk);
            for(auto it = typedBreakpoints.begin(); it != typedBreakpoints.end(); ++it)
            {
                auto addressMatches = !it.value().resolvedAddress.isEmpty()
                    && it.value().resolvedAddress.toLower() == hitAddress;
                if(!addressMatches && rangeBaseOk && rangeSizeOk
                    && it.value().kind == QStringLiteral("memory"))
                {
                    bool resolvedOk = false;
                    const auto resolvedAddress = it.value().resolvedAddress.toULongLong(&resolvedOk, 0);
                    addressMatches = resolvedOk && resolvedAddress >= rangeBase
                        && resolvedAddress - rangeBase < rangeSize;
                }
                if(!addressMatches)
                    continue;
                ++it.value().agentHitCount;
                it.value().lastHitEventSeq = eventSequence + 1;
                it.value().lastHitThreadId = hitThreadId;
                it.value().lastHitAddress = hitAddress;
                matchedBreakpointIds.append(it.key());
                matchedHitCounts[it.key()] = it.value().agentHitCount;
                matchedKind = it.value().kind;
                matchedLocation = it.value().location;
            }
            if(!matchedBreakpointIds.isEmpty())
            {
                params[QStringLiteral("breakpoint_ids")] = matchedBreakpointIds;
                params[QStringLiteral("breakpoint_hit_counts")] = matchedHitCounts;
                if(matchedBreakpointIds.size() == 1)
                {
                    params[QStringLiteral("breakpoint_id")] = matchedBreakpointIds.first();
                    params[QStringLiteral("breakpoint_kind")] = matchedKind;
                    params[QStringLiteral("breakpoint_location")] = matchedLocation;
                    const auto matchedId = matchedBreakpointIds.first().toString();
                    params[QStringLiteral("breakpoint_hit_count")] = matchedHitCounts.value(matchedId);
                    if(hitThreadId > 0)
                        params[QStringLiteral("breakpoint_last_hit_thread_id")] = hitThreadId;
                }
            }
        }
        auto operationId = params.value(QStringLiteral("operation_id")).toVariant().toLongLong();
        if(operationId < 1 && runUntilIgnoreCounts.size() == 1)
        {
            operationId = runUntilIgnoreCounts.constBegin().key();
            params[QStringLiteral("operation_id")] = operationId;
            params[QStringLiteral("reason")] = QStringLiteral("run_until");
        }
        if(operationId > 0 && runUntilIgnoreCounts.contains(operationId))
        {
            const auto remaining = runUntilIgnoreCounts.value(operationId);
            if(remaining > 0)
            {
                runUntilIgnoreCounts.insert(operationId, remaining - 1);
                dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "run");
                return;
            }
            runUntilIgnoreCounts.remove(operationId);
            const auto address = params.value(QStringLiteral("address")).toString();
            if(!address.isEmpty())
                dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "bc " + agentCommandQuote(address));
        }
    }
    if(method == "event.process_exit" || method == "event.process_detached")
    {
        if(executionBusy)
        {
            executionBusy = false;
            executionOperationId = 0;
            executionRequestKey.clear();
            executionCommand.clear();
        }
        for(auto it = pendingLaunches.begin(); it != pendingLaunches.end();)
        {
            if(it->operationId > 0)
            {
                const auto key = QString::number(it->operationId);
                auto state = operationStates.value(key);
                state[QStringLiteral("operation_id")] = it->operationId;
                state[QStringLiteral("status")] = QStringLiteral("failed");
                state[QStringLiteral("success")] = false;
                state[QStringLiteral("error")] = QStringLiteral("target exited before initial break");
                state[QStringLiteral("event_seq")] = eventSequence + 1;
                operationStates.insert(key, state);
            }
            it = pendingLaunches.erase(it);
        }
        currentStopId = 0;
        exceptionDumpPending = false;
        runUntilIgnoreCounts.clear();
        if(!reinstallBreakpointsOnNextInitialBreak)
            typedBreakpoints.clear();
        launchInitialBreak = QStringLiteral("system");
        autoRunsAfterInitialBreak = 0;
    }
    else if(method == "event.initial_break")
    {
        pendingLaunches.clear();
        if(reinstallBreakpointsOnNextInitialBreak)
        {
            for(auto it = typedBreakpoints.begin(); it != typedBreakpoints.end(); ++it)
            {
                if(inspectionHandler)
                {
                    QJsonObject evaluateParams;
                    evaluateParams[QStringLiteral("expression")] = it.value().location;
                    std::string evaluated;
                    std::string evaluateError;
                    if(inspectionHandler("evaluate", evaluateParams, evaluated, evaluateError))
                    {
                        const auto document = QJsonDocument::fromJson(QByteArray::fromStdString(evaluated));
                        if(document.isObject())
                            it.value().resolvedAddress = document.object().value(QStringLiteral("value")).toString().toLower();
                    }
                }
                dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), it.value().createCommand);
            }
            reinstallBreakpointsOnNextInitialBreak = false;
        }
        if(launchInitialBreak == QStringLiteral("entry") || launchInitialBreak == QStringLiteral("none"))
        {
            dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "run");
            launchInitialBreak = QStringLiteral("system");
        }
    }
    else if((method == "event.breakpoint_hit" || method == "event.debug_stopped") && autoRunsAfterInitialBreak > 0)
    {
        --autoRunsAfterInitialBreak;
        dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "run");
    }
    else if(method == "event.command_completed")
    {
        const auto command = params.value(QStringLiteral("command")).toString().toStdString();
        const auto success = params.value(QStringLiteral("success")).toBool();
        const auto operationId = params.value(QStringLiteral("operation_id")).toVariant().toLongLong();
        if(operationId > 0)
        {
            const auto key = QString::number(operationId);
            auto state = operationStates.value(key);
            state[QStringLiteral("operation_id")] = operationId;
            state[QStringLiteral("command")] = QString::fromStdString(command);
            const auto launchTimedOut = state.value(QStringLiteral("error")).toString() == QStringLiteral("launch timeout");
            if(!launchTimedOut)
            {
                state[QStringLiteral("status")] = success ? QStringLiteral("completed") : QStringLiteral("failed");
                state[QStringLiteral("success")] = success;
            }
            state[QStringLiteral("event_seq")] = eventSequence + 1;
            for(const auto& field : { QStringLiteral("breakpoint_id"), QStringLiteral("breakpoint_kind"),
                                      QStringLiteral("breakpoint_location"), QStringLiteral("breakpoint_property"),
                                      QStringLiteral("breakpoint_value"), QStringLiteral("breakpoint_properties"),
                                      QStringLiteral("breakpoint_hit_count") })
            {
                if(params.contains(field))
                    state[field] = params.value(field);
            }
            if(params.contains(QStringLiteral("breakpoint_batch")))
                state[QStringLiteral("breakpoint_batch")] = params.value(QStringLiteral("breakpoint_batch"));
            if(params.contains(QStringLiteral("breakpoint_batch_count")))
                state[QStringLiteral("breakpoint_batch_count")] = params.value(QStringLiteral("breakpoint_batch_count"));
            operationStates.insert(key, state);
            if(executionBusy && executionOperationId == operationId)
            {
                executionBusy = false;
                executionOperationId = 0;
                executionRequestKey.clear();
                executionCommand.clear();
            }
        }
        const auto breakpointId = params.value(QStringLiteral("breakpoint_id")).toString();
        const auto breakpointProperty = params.value(QStringLiteral("breakpoint_property")).toString();
        if(success && !breakpointId.isEmpty() && !breakpointProperty.isEmpty() && typedBreakpoints.contains(breakpointId))
        {
            auto& breakpoint = typedBreakpoints[breakpointId];
            breakpoint.properties[breakpointProperty] = params.value(QStringLiteral("breakpoint_value"));
        }
        if(success && !breakpointId.isEmpty() && params.value(QStringLiteral("breakpoint_properties")).isObject()
            && typedBreakpoints.contains(breakpointId))
        {
            auto& breakpoint = typedBreakpoints[breakpointId];
            const auto properties = params.value(QStringLiteral("breakpoint_properties")).toObject();
            for(auto it = properties.constBegin(); it != properties.constEnd(); ++it)
                breakpoint.properties[it.key()] = it.value();
        }
        if(success && !breakpointId.isEmpty() && params.value(QStringLiteral("breakpoint_hit_count")).isDouble()
            && typedBreakpoints.contains(breakpointId))
        {
            auto& breakpoint = typedBreakpoints[breakpointId];
            breakpoint.agentHitCount = params.value(QStringLiteral("breakpoint_hit_count")).toVariant().toLongLong();
            breakpoint.lastHitEventSeq = 0;
            breakpoint.lastHitThreadId = -1;
            breakpoint.lastHitAddress.clear();
        }
        for(auto it = typedBreakpoints.begin(); it != typedBreakpoints.end();)
        {
            if((it.value().createCommand == command && !success)
                || (it.value().deleteCommand == command && success))
                it = typedBreakpoints.erase(it);
            else
                ++it;
        }
        if(params.value(QStringLiteral("breakpoint_batch")).isArray())
        {
            for(const auto& value : params.value(QStringLiteral("breakpoint_batch")).toArray())
            {
                const auto item = value.toObject();
                const auto action = item.value(QStringLiteral("action")).toString();
                const auto itemBreakpointId = item.value(QStringLiteral("breakpoint_id")).toString();
                if(action == QStringLiteral("create") && !success)
                    typedBreakpoints.remove(itemBreakpointId);
                else if(action == QStringLiteral("delete") && success)
                    typedBreakpoints.remove(itemBreakpointId);
                else if(action == QStringLiteral("update") && item.value(QStringLiteral("breakpoint_properties")).isObject()
                    && success && typedBreakpoints.contains(itemBreakpointId))
                {
                    auto& breakpoint = typedBreakpoints[itemBreakpointId];
                    const auto properties = item.value(QStringLiteral("breakpoint_properties")).toObject();
                    for(auto propertyIt = properties.constBegin(); propertyIt != properties.constEnd(); ++propertyIt)
                        breakpoint.properties[propertyIt.key()] = propertyIt.value();
                }
                else if(action == QStringLiteral("hit_count_reset") && success
                    && item.value(QStringLiteral("hit_count")).isDouble() && typedBreakpoints.contains(itemBreakpointId))
                {
                    auto& breakpoint = typedBreakpoints[itemBreakpointId];
                    breakpoint.agentHitCount = item.value(QStringLiteral("hit_count")).toVariant().toLongLong();
                    breakpoint.lastHitEventSeq = 0;
                    breakpoint.lastHitThreadId = -1;
                    breakpoint.lastHitAddress.clear();
                }
            }
        }
    }
    else if(method == "event.command_cancelled" || method == "event.debugger_error")
    {
        const auto operationId = params.value(QStringLiteral("operation_id")).toVariant().toLongLong();
        if(operationId > 0)
        {
            const auto key = QString::number(operationId);
            auto state = operationStates.value(key);
            state[QStringLiteral("operation_id")] = operationId;
            if(params.contains(QStringLiteral("command")))
                state[QStringLiteral("command")] = params.value(QStringLiteral("command"));
            state[QStringLiteral("status")] = method == "event.command_cancelled"
                ? QStringLiteral("cancelled") : QStringLiteral("failed");
            state[QStringLiteral("success")] = false;
            if(params.contains(QStringLiteral("reason")))
                state[QStringLiteral("error")] = params.value(QStringLiteral("reason"));
            else if(params.contains(QStringLiteral("kind")))
                state[QStringLiteral("error")] = params.value(QStringLiteral("kind"));
            state[QStringLiteral("event_seq")] = eventSequence + 1;
            operationStates.insert(key, state);
            if(executionBusy && executionOperationId == operationId)
            {
                executionBusy = false;
                executionOperationId = 0;
                executionRequestKey.clear();
                executionCommand.clear();
            }
        }
    }
    if(method == "event.exception" && exceptionDumpEnabled && !exceptionDumpPath.isEmpty())
    {
        bool matches = !exceptionDumpCodesConfigured;
        const auto codeValue = params.value(QStringLiteral("code"));
        if(!matches && codeValue.isDouble())
            matches = exceptionDumpCodes.contains(static_cast<quint32>(codeValue.toVariant().toLongLong()));
        else if(!matches && codeValue.isString())
        {
            bool ok = false;
            const auto code = codeValue.toString().toULongLong(&ok, 0);
            matches = ok && code <= 0xFFFFFFFFULL && exceptionDumpCodes.contains(static_cast<quint32>(code));
        }
        if(matches)
            exceptionDumpPending = true;
    }
    if(method == "event.debug_stopped" && exceptionDumpPending && exceptionDumpEnabled && !exceptionDumpPath.isEmpty())
    {
        exceptionDumpPending = false;
        const auto dumpPath = exceptionDumpPath;
        dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "minidump " + agentCommandQuote(dumpPath));
        QJsonObject scheduled;
        scheduled[QStringLiteral("path")] = dumpPath;
        sendEvent("event.exception_dump_scheduled", QJsonDocument(scheduled).toJson(QJsonDocument::Compact).toStdString());
    }
    if(method == "event.output" && params.value(QStringLiteral("text")).isString())
    {
        constexpr int maxOutputBytes = 64 * 1024;
        const auto text = params.value(QStringLiteral("text")).toString();
        const auto encoded = text.toUtf8();
        if(encoded.size() > maxOutputBytes)
        {
            params[QStringLiteral("text")] = QString::fromUtf8(encoded.left(maxOutputBytes));
            params[QStringLiteral("truncated")] = true;
        }
    }
    const auto sequence = ++eventSequence;
    params[QStringLiteral("session_id")] = sessionId;
    params[QStringLiteral("event_id")] = QString::number(sequence);
    params[QStringLiteral("event_seq")] = sequence;
    params[QStringLiteral("timestamp")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    QJsonObject event;
    event[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    event[QStringLiteral("method")] = QString::fromStdString(method);
    event[QStringLiteral("params")] = params;
    constexpr qint64 maxEventHistoryBytes = 8 * 1024 * 1024;
    eventHistory.append(event);
    eventHistoryBytes += QJsonDocument(event).toJson(QJsonDocument::Compact).size();
    constexpr int maxEventHistory = 256;
    while(eventHistory.size() > maxEventHistory || eventHistoryBytes > maxEventHistoryBytes)
    {
        eventHistoryBytes -= QJsonDocument(eventHistory.first()).toJson(QJsonDocument::Compact).size();
        eventHistory.removeFirst();
    }
    const auto message = QString::fromUtf8(QJsonDocument(event).toJson(QJsonDocument::Compact));
    for(auto* client : std::as_const(clients))
    {
        const auto& subscriptions = eventSubscriptions[client];
        if(!(subscriptions.isEmpty() || subscriptions.contains(QStringLiteral("*")) || subscriptions.contains(QString::fromStdString(method))))
            continue;
        const auto threadFilter = eventSubscriptionThreadIds.value(client, -1);
        if(threadFilter >= 1 && params.value(QStringLiteral("thread_id")).toVariant().toLongLong() != threadFilter)
            continue;
        const auto operationFilter = eventSubscriptionOperationIds.value(client, -1);
        if(operationFilter >= 0 && params.value(QStringLiteral("operation_id")).toVariant().toLongLong() != operationFilter)
            continue;
        const auto addressFilter = eventSubscriptionAddresses.value(client);
        if(!addressFilter.isEmpty()
            && params.value(QStringLiteral("address")).toString() != addressFilter
            && params.value(QStringLiteral("target")).toString() != addressFilter)
            continue;
        const auto kindFilter = eventSubscriptionKinds.value(client);
        if(!kindFilter.isEmpty() && params.value(QStringLiteral("kind")).toString() != kindFilter)
            continue;
        sendJson(client, message);
    }
    serviceWaiters();
}

void AgentServer::serviceWaiters()
{
    serviceLaunches();
    const auto now = QDateTime::currentMSecsSinceEpoch();
    for(auto it = pendingWaits.begin(); it != pendingWaits.end();)
    {
        auto& wait = *it;
        QJsonObject matchedEvent;
        for(const auto& event : std::as_const(eventHistory))
        {
            const auto eventParams = event.value(QStringLiteral("params")).toObject();
            const auto eventSequenceValue = eventParams.value(QStringLiteral("event_seq")).toVariant().toLongLong();
            if(eventSequenceValue <= wait.afterEventSequence)
                continue;
            const auto eventMethod = event.value(QStringLiteral("method")).toString();
            if(!wait.eventNames.isEmpty() && !wait.eventNames.contains(eventMethod))
                continue;
            if(wait.operationId >= 0 && eventParams.value(QStringLiteral("operation_id")).toVariant().toLongLong() != wait.operationId)
                continue;
            if(!wait.kind.isEmpty() && eventParams.value(QStringLiteral("kind")).toString() != wait.kind)
                continue;
            if(!wait.address.isEmpty() && eventParams.value(QStringLiteral("address")).toString() != wait.address && eventParams.value(QStringLiteral("target")).toString() != wait.address)
                continue;
            if(wait.threadId >= 0 && eventParams.value(QStringLiteral("thread_id")).toVariant().toLongLong() != wait.threadId)
                continue;
            if(wait.ignoreFirstChanceExceptions && eventMethod == QStringLiteral("event.exception")
                && eventParams.value(QStringLiteral("first_chance")).toBool(false))
            {
                wait.afterEventSequence = eventSequenceValue;
                dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "erun");
                continue;
            }
            matchedEvent = event;
            break;
        }
        if(!matchedEvent.isEmpty())
        {
            QJsonObject result;
            result[QStringLiteral("matched")] = true;
            result[QStringLiteral("event")] = matchedEvent;
            sendResultValue(wait.socket, wait.id, result);
            if(wait.ownsExecution && executionBusy && executionRequestKey == agentRequestKey(wait.socket, wait.id))
            {
                executionBusy = false;
                executionOperationId = 0;
                executionRequestKey.clear();
                executionCommand.clear();
            }
            it = pendingWaits.erase(it);
            continue;
        }
        if(now >= wait.deadlineMs)
        {
            const auto pausedOnTimeout = wait.ownsExecution && wait.pauseOnTimeout;
            if(pausedOnTimeout)
                dispatchCommand(nullptr, QJsonValue(QJsonValue::Undefined), "pause");
            QJsonObject result;
            result[QStringLiteral("matched")] = false;
            result[QStringLiteral("timeout")] = true;
            if(wait.ownsExecution)
                result[QStringLiteral("paused_on_timeout")] = pausedOnTimeout;
            result[QStringLiteral("event_seq")] = eventSequence;
            sendResultValue(wait.socket, wait.id, result);
            if(wait.ownsExecution && executionBusy && executionRequestKey == agentRequestKey(wait.socket, wait.id))
            {
                executionBusy = false;
                executionOperationId = 0;
                executionRequestKey.clear();
                executionCommand.clear();
            }
            it = pendingWaits.erase(it);
            continue;
        }
        ++it;
    }
    if(pendingWaits.isEmpty() && pendingLaunches.isEmpty())
        waitTimer.stop();
}

void AgentServer::serviceControlLease()
{
    if(controlOwner == nullptr || controlLeaseDeadlineMs <= 0)
    {
        controlLeaseTimer.stop();
        return;
    }
    if(QDateTime::currentMSecsSinceEpoch() < controlLeaseDeadlineMs)
        return;
    controlOwner = nullptr;
    controlLeaseDeadlineMs = 0;
    controlLeaseDurationMs = 0;
    controlLeaseTimer.stop();
    sendEvent("event.control_owner_changed", "{\"owner_connection_id\":null,\"reason\":\"lease_expired\"}");
}

void AgentServer::serviceLaunches()
{
    const auto now = QDateTime::currentMSecsSinceEpoch();
    for(auto it = pendingLaunches.begin(); it != pendingLaunches.end();)
    {
        if(now < it->deadlineMs)
        {
            ++it;
            continue;
        }
        if(it->operationId > 0)
        {
            const auto key = QString::number(it->operationId);
            auto state = operationStates.value(key);
            state[QStringLiteral("operation_id")] = it->operationId;
            state[QStringLiteral("status")] = QStringLiteral("failed");
            state[QStringLiteral("success")] = false;
            state[QStringLiteral("error")] = QStringLiteral("launch timeout");
            state[QStringLiteral("event_seq")] = eventSequence + 1;
            operationStates.insert(key, state);
        }
        QJsonObject timeout;
        timeout[QStringLiteral("operation_id")] = it->operationId;
        timeout[QStringLiteral("timeout_ms")] = it->timeoutMs;
        timeout[QStringLiteral("reason")] = QStringLiteral("initial break was not reached before timeout");
        sendEvent("event.launch_timeout", QJsonDocument(timeout).toJson(QJsonDocument::Compact).toStdString());
        it = pendingLaunches.erase(it);
    }
}
