#include "supervisor.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QProcess>
#include <QTimer>
#include <QUuid>
#include <QWebSocketServer>

#include <utility>

static QJsonObject rpcResponse(const QJsonValue& id, const QJsonValue& value)
{
    QJsonObject response;
    response[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    response[QStringLiteral("id")] = id;
    response[QStringLiteral("result")] = value;
    return response;
}

static QString jsonRpcIdKey(const QJsonValue& id)
{
    QJsonObject value;
    value[QStringLiteral("id")] = id;
    return QString::fromUtf8(QJsonDocument(value).toJson(QJsonDocument::Compact));
}

SupervisorServer::SupervisorServer(QObject* parent)
    : QObject(parent)
    , server(new QWebSocketServer(QStringLiteral("x64dbg Supervisor"), QWebSocketServer::NonSecureMode, this))
    , controlLeaseTimer(new QTimer(this))
{
    connect(server, &QWebSocketServer::newConnection, this, &SupervisorServer::onNewConnection);
    controlLeaseTimer->setInterval(1000);
    connect(controlLeaseTimer, &QTimer::timeout, this, [this]()
    {
        if(controlLeaseMs == 0)
            return;
        const auto now = QDateTime::currentMSecsSinceEpoch();
        for(auto* session : std::as_const(sessions))
        {
            if(session->owner && session->controlLeaseDeadlineMs > 0
                && now >= session->controlLeaseDeadlineMs)
                releaseControl(session, QStringLiteral("lease_expired"));
            if(requestTimeoutMs > 0)
            {
                const auto pendingKeys = session->requestClients.keys();
                for(const auto& key : pendingKeys)
                {
                    if(now - session->requestStartedMs.value(key, now) < requestTimeoutMs)
                        continue;
                    const auto client = session->requestClients.take(key);
                    const auto requestId = session->requestIds.take(key);
                    session->requestStartedMs.remove(key);
                    sendError(client, requestId, -32027, QStringLiteral("supervisor request timed out waiting for child daemon"));
                    audit(client, QStringLiteral("supervisor.forwarded_request"), requestId, QStringLiteral("child_timeout"));
                }
            }
        }
    });
}

SupervisorServer::~SupervisorServer()
{
    stop();
}

bool SupervisorServer::start(const QString& address, uint16_t port, const QString& childPathValue,
                             const QString& token, uint32_t sessionLimit, uint16_t portBase,
                             uint32_t clientLimit, const QString& auditPath, uint64_t auditBytes,
                             uint32_t requestLimit, uint32_t sessionClientLimit,
                             uint32_t controlLease, uint32_t requestTimeout)
{
    childPath = childPathValue;
    authToken = token;
    maxSessions = sessionLimit;
    maxClients = clientLimit;
    maxRequestsPerSecond = requestLimit;
    maxSessionsPerClient = sessionClientLimit;
    controlLeaseMs = controlLease;
    requestTimeoutMs = requestTimeout;
    childPortBase = portBase;
    auditFilePath = auditPath;
    auditMaxBytes = auditBytes;
    if(childPath.isEmpty() || !QFileInfo::exists(childPath))
        return false;
    if(!auditFilePath.isEmpty())
    {
        QFile file(auditFilePath);
        if(!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
            return false;
        file.close();
    }
    const auto listening = server->listen(QHostAddress(address), port);
    if(listening)
        controlLeaseTimer->start();
    return listening;
}

void SupervisorServer::stop()
{
    const auto currentSessions = sessions;
    for(auto* session : currentSessions)
        destroySession(session);
    for(auto* client : std::as_const(clients))
        client->close();
    clients.clear();
    authenticatedClients.clear();
    requestWindowStartMs.clear();
    requestWindowCount.clear();
    if(controlLeaseTimer)
        controlLeaseTimer->stop();
    if(server->isListening())
        server->close();
}

bool SupervisorServer::authenticated(QWebSocket* client) const
{
    return authToken.isEmpty() || authenticatedClients.value(client, false);
}

QString SupervisorServer::requestKey(QWebSocket* client, const QJsonValue& id)
{
    return QString::number(reinterpret_cast<quintptr>(client), 16)
        + QLatin1Char(':')
        + jsonRpcIdKey(id);
}

bool SupervisorServer::allowRequest(QWebSocket* client)
{
    if(maxRequestsPerSecond == 0 || !client)
        return true;
    const auto now = QDateTime::currentMSecsSinceEpoch();
    auto windowStart = requestWindowStartMs.value(client, 0);
    auto count = requestWindowCount.value(client, 0U);
    if(windowStart == 0 || now - windowStart >= 1000)
    {
        windowStart = now;
        count = 0;
    }
    if(count >= maxRequestsPerSecond)
    {
        requestWindowStartMs.insert(client, windowStart);
        requestWindowCount.insert(client, count);
        return false;
    }
    requestWindowStartMs.insert(client, windowStart);
    requestWindowCount.insert(client, count + 1);
    return true;
}

void SupervisorServer::audit(QWebSocket* client, const QString& method, const QJsonValue& id, const QString& outcome)
{
    if(auditFilePath.isEmpty())
        return;
    const auto path = auditFilePath;
    if(auditMaxBytes > 0 && QFileInfo(path).size() >= static_cast<qint64>(auditMaxBytes))
    {
        const auto rotated = path + QStringLiteral(".1");
        QFile::remove(rotated);
        QFile::rename(path, rotated);
    }
    QJsonObject record;
    record[QStringLiteral("timestamp")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    record[QStringLiteral("method")] = method;
    record[QStringLiteral("outcome")] = outcome;
    record[QStringLiteral("client_id")] = QString::number(reinterpret_cast<quintptr>(client), 16);
    if(id.isString() || id.isDouble() || id.isNull())
        record[QStringLiteral("request_id")] = id;
    QFile file(path);
    if(file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
    {
        file.write(QJsonDocument(record).toJson(QJsonDocument::Compact));
        file.write("\n");
        file.close();
    }
}

void SupervisorServer::auditChild(ChildSession* session, const QString& kind, const QString& outcome)
{
    if(auditFilePath.isEmpty() || !session)
        return;
    const auto path = auditFilePath;
    if(auditMaxBytes > 0 && QFileInfo(path).size() >= static_cast<qint64>(auditMaxBytes))
    {
        const auto rotated = path + QStringLiteral(".1");
        QFile::remove(rotated);
        QFile::rename(path, rotated);
    }
    QJsonObject record;
    record[QStringLiteral("timestamp")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    record[QStringLiteral("source")] = QStringLiteral("child");
    record[QStringLiteral("session_id")] = session->id;
    record[QStringLiteral("kind")] = kind;
    record[QStringLiteral("outcome")] = outcome;
    QFile file(path);
    if(file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
    {
        file.write(QJsonDocument(record).toJson(QJsonDocument::Compact));
        file.write("\n");
        file.close();
    }
}

bool SupervisorServer::isControlMethod(const QString& method) const
{
    if(method == QStringLiteral("debug.control_acquire")
        || method == QStringLiteral("debug.control_release")
        || method == QStringLiteral("debug.control_status"))
        return false;
    static const QStringList exact{
        QStringLiteral("session.launch"), QStringLiteral("session.attach"),
        QStringLiteral("session.close"), QStringLiteral("debug.run"),
        QStringLiteral("process.terminate"), QStringLiteral("process.detach"),
        QStringLiteral("memory.write"), QStringLiteral("plugin.command_execute"),
        QStringLiteral("annotations.set"), QStringLiteral("patch.apply"),
        QStringLiteral("patch.restore"), QStringLiteral("debug.execute_command"),
        QStringLiteral("debug.continue"), QStringLiteral("debug.pause"),
        QStringLiteral("debug.step_into"), QStringLiteral("debug.step_over"),
        QStringLiteral("debug.step_out"), QStringLiteral("debug.run_to"),
        QStringLiteral("debug.run_until"), QStringLiteral("debug.minidump"),
        QStringLiteral("debug.exception_dump_policy"), QStringLiteral("debug.restart"),
        QStringLiteral("debug.continue_pass_exception"), QStringLiteral("debug.continue_swallow_exception"),
        QStringLiteral("debug.step_into_pass_exception"), QStringLiteral("debug.step_over_pass_exception"),
        QStringLiteral("debug.step_out_pass_exception"), QStringLiteral("debug.run_to_user_code"),
        QStringLiteral("debug.skip_instruction"), QStringLiteral("debug.trace_start"),
        QStringLiteral("debug.trace_stop"), QStringLiteral("debug.trace_until"),
        QStringLiteral("script.load"), QStringLiteral("script.execute"),
        QStringLiteral("script.run"), QStringLiteral("script.abort"),
        QStringLiteral("script.cancel"), QStringLiteral("script.pause"),
        QStringLiteral("script.resume"), QStringLiteral("breakpoint.set"),
        QStringLiteral("breakpoint.remove"), QStringLiteral("breakpoint.create"),
        QStringLiteral("breakpoint.enable"), QStringLiteral("breakpoint.disable"),
        QStringLiteral("breakpoint.delete"), QStringLiteral("breakpoint.update"),
        QStringLiteral("breakpoint.hit_count_reset")
    };
    return exact.contains(method);
}

QJsonObject SupervisorServer::controlStatus(const ChildSession* session)
{
    QJsonObject result;
    if(!session)
    {
        result[QStringLiteral("available")] = false;
        return result;
    }
    result[QStringLiteral("available")] = session->owner == nullptr;
    if(session->owner)
        result[QStringLiteral("owner_connection_id")] = QString::number(reinterpret_cast<quintptr>(session->owner), 16);
    if(session->controlLeaseDeadlineMs > 0)
    {
        const auto remaining = qMax<qint64>(0, session->controlLeaseDeadlineMs - QDateTime::currentMSecsSinceEpoch());
        result[QStringLiteral("lease_remaining_ms")] = remaining;
    }
    return result;
}

void SupervisorServer::publishControlOwner(ChildSession* session, const QString& reason)
{
    if(!session)
        return;
    QJsonObject params = controlStatus(session);
    params[QStringLiteral("session_id")] = session->id;
    params[QStringLiteral("supervisor_session_id")] = session->id;
    params[QStringLiteral("reason")] = reason;
    QJsonObject event;
    event[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    event[QStringLiteral("method")] = QStringLiteral("event.control_owner_changed");
    event[QStringLiteral("params")] = params;
    recordEvent(session, event);
    for(auto* client : std::as_const(session->attachedClients))
        sendJson(client, QJsonDocument(event));
}

void SupervisorServer::releaseControl(ChildSession* session, const QString& reason)
{
    if(!session || !session->owner)
        return;
    session->owner = nullptr;
    session->controlLeaseDeadlineMs = 0;
    publishControlOwner(session, reason);
}

bool SupervisorServer::checkControl(QWebSocket* client, ChildSession* session,
                                    const QString& method, const QJsonValue& id)
{
    if(!isControlMethod(method))
        return true;
    if(!session->owner)
    {
        session->owner = client;
        session->controlLeaseDeadlineMs = controlLeaseMs == 0 ? 0 : QDateTime::currentMSecsSinceEpoch() + controlLeaseMs;
        publishControlOwner(session, QStringLiteral("auto_acquired"));
    }
    else if(session->owner != client)
    {
        audit(client, method, id, QStringLiteral("control_busy"));
        sendError(client, id, -32012, QStringLiteral("debug control is owned by another client"));
        return false;
    }
    else if(controlLeaseMs > 0)
        session->controlLeaseDeadlineMs = QDateTime::currentMSecsSinceEpoch() + controlLeaseMs;
    return true;
}

void SupervisorServer::onNewConnection()
{
    auto* client = server->nextPendingConnection();
    if(!client)
        return;
    if(clients.size() >= static_cast<int>(maxClients))
    {
        client->close(QWebSocketProtocol::CloseCodeBadOperation, QStringLiteral("maximum supervisor clients reached"));
        client->deleteLater();
        return;
    }
    clients.append(client);
    authenticatedClients.insert(client, authToken.isEmpty());
    connect(client, &QWebSocket::textMessageReceived, this, [this, client](const QString& message)
    {
        onClientMessage(client, message);
    });
    connect(client, &QWebSocket::disconnected, this, [this, client]()
    {
        onClientDisconnected(client);
    });
}

void SupervisorServer::onClientDisconnected(QWebSocket* client)
{
    clients.removeAll(client);
    authenticatedClients.remove(client);
    requestWindowStartMs.remove(client);
    requestWindowCount.remove(client);
    for(auto* session : sessions)
    {
        session->attachedClients.remove(client);
        for(auto it = session->requestClients.begin(); it != session->requestClients.end();)
        {
            if(it.value() == client)
            {
                session->requestIds.remove(it.key());
                session->requestStartedMs.remove(it.key());
                it = session->requestClients.erase(it);
            }
            else
                ++it;
        }
        if(session->owner == client)
            releaseControl(session, QStringLiteral("owner_disconnected"));
    }
    client->deleteLater();
}

void SupervisorServer::sendJson(QWebSocket* socket, const QJsonDocument& document)
{
    if(socket && socket->state() == QAbstractSocket::ConnectedState)
        socket->sendTextMessage(QString::fromUtf8(document.toJson(QJsonDocument::Compact)));
}

void SupervisorServer::sendError(QWebSocket* client, const QJsonValue& id, int code, const QString& message)
{
    QJsonObject error;
    error[QStringLiteral("code")] = code;
    error[QStringLiteral("message")] = message;
    QJsonObject response;
    response[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    response[QStringLiteral("id")] = id;
    response[QStringLiteral("error")] = error;
    sendJson(client, QJsonDocument(response));
}

void SupervisorServer::sendResult(QWebSocket* client, const QJsonValue& id, const QJsonValue& result)
{
    sendJson(client, QJsonDocument(rpcResponse(id, result)));
}

SupervisorServer::ChildSession* SupervisorServer::findSession(const QString& id) const
{
    for(auto* session : sessions)
    {
        if(session->id == id)
            return session;
    }
    return nullptr;
}

SupervisorServer::ChildSession* SupervisorServer::sessionFor(QWebSocket* client, const QJsonObject& params) const
{
    const auto explicitId = params.value(QStringLiteral("supervisor_session_id")).toString();
    if(!explicitId.isEmpty())
        return findSession(explicitId);
    for(auto* session : sessions)
    {
        if(session->owner == client)
            return session;
    }
    return nullptr;
}

void SupervisorServer::createSession(QWebSocket* client, const QJsonValue& id, const QJsonObject&)
{
    if(sessions.size() >= static_cast<int>(maxSessions))
    {
        audit(client, QStringLiteral("session.create"), id, QStringLiteral("session_quota_global"));
        sendError(client, id, -32020, QStringLiteral("maximum supervisor sessions reached"));
        return;
    }
    uint32_t clientSessionCount = 0;
    for(const auto* existing : std::as_const(sessions))
    {
        if(existing->attachedClients.contains(client))
            ++clientSessionCount;
    }
    if(clientSessionCount >= maxSessionsPerClient)
    {
        audit(client, QStringLiteral("session.create"), id, QStringLiteral("session_quota_client"));
        sendError(client, id, -32024, QStringLiteral("maximum sessions per client reached"));
        return;
    }
    audit(client, QStringLiteral("session.create"), id, QStringLiteral("accepted"));
    auto* session = new ChildSession;
    session->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    session->childToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
    session->port = static_cast<uint16_t>(childPortBase + sessions.size());
    session->owner = client;
    session->controlLeaseDeadlineMs = controlLeaseMs == 0 ? 0 : QDateTime::currentMSecsSinceEpoch() + controlLeaseMs;
    session->attachedClients.insert(client);
    session->createRequestId = id;
    sessions.append(session);
    publishControlOwner(session, QStringLiteral("session_created"));

    session->userDirectory = QDir::toNativeSeparators(QDir(QDir::tempPath()).filePath(QStringLiteral("x64dbg-supervisor/%1").arg(session->id)));
    QDir().mkpath(session->userDirectory);
    startChild(session);
}

void SupervisorServer::startChild(ChildSession* session)
{
    if(!session || !sessions.contains(session))
        return;
    session->process = new QProcess(this);
    QStringList arguments{
        QStringLiteral("--server"),
        QStringLiteral("--server-listen"), QStringLiteral("127.0.0.1"),
        QStringLiteral("--server-port"), QString::number(session->port),
        QStringLiteral("--server-token"), session->childToken,
        QStringLiteral("--user-dir"), session->userDirectory,
    };
    connect(session->process, &QProcess::errorOccurred, this, [this, session](QProcess::ProcessError)
    {
        if(session->createPending && session->owner)
            sendError(session->owner, session->createRequestId, -32021, QStringLiteral("child daemon failed to start"));
        onChildDisconnected(session);
    });
    connect(session->process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, [this, session](int, QProcess::ExitStatus)
    {
        onChildDisconnected(session);
    });
    session->process->start(childPath, arguments);
    connectChild(session);
}

void SupervisorServer::connectChild(ChildSession* session)
{
    if(!session || !sessions.contains(session) || session->ready)
        return;
    if(session->upstream)
    {
        auto* oldSocket = session->upstream;
        disconnect(oldSocket, nullptr, this, nullptr);
        oldSocket->abort();
        oldSocket->deleteLater();
    }
    session->upstream = new QWebSocket;
    auto* socket = session->upstream;
    connect(socket, &QWebSocket::connected, this, [this, session]()
    {
        session->authenticating = true;
        QJsonObject params;
        params[QStringLiteral("token")] = session->childToken;
        QJsonObject request;
        request[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
        request[QStringLiteral("id")] = QStringLiteral("supervisor-auth");
        request[QStringLiteral("method")] = QStringLiteral("session.authenticate");
        request[QStringLiteral("params")] = params;
        sendJson(session->upstream, QJsonDocument(request));
    });
    connect(socket, &QWebSocket::textMessageReceived, this, [this, session](const QString& message)
    {
        onChildMessage(session, message);
    });
    connect(socket, &QWebSocket::disconnected, this, [this, session]()
    {
        onChildDisconnected(session);
    });
    socket->open(QUrl(QStringLiteral("ws://127.0.0.1:%1/ws").arg(session->port)));
}

void SupervisorServer::destroySession(ChildSession* session)
{
    if(!session || !sessions.contains(session))
        return;
    sessions.removeAll(session);
    if(session->upstream)
    {
        session->upstream->close();
        session->upstream->deleteLater();
        session->upstream = nullptr;
    }
    if(session->process)
    {
        if(session->process->state() != QProcess::NotRunning)
            session->process->kill();
        session->process->deleteLater();
        session->process = nullptr;
    }
    delete session;
}

void SupervisorServer::failPendingRequests(ChildSession* session, int code, const QString& message)
{
    if(!session)
        return;
    const auto pending = session->requestClients;
    for(auto it = pending.constBegin(); it != pending.constEnd(); ++it)
    {
        const auto requestId = session->requestIds.value(it.key(), QJsonValue(QJsonValue::Null));
        sendError(it.value(), requestId, code, message);
    }
    session->requestClients.clear();
    session->requestIds.clear();
    session->requestStartedMs.clear();
}

void SupervisorServer::recordEvent(ChildSession* session, QJsonObject& event)
{
    if(!session)
        return;
    auto params = event.value(QStringLiteral("params")).toObject();
    const auto sequence = ++session->eventSequence;
    params[QStringLiteral("supervisor_event_id")] = QString::number(sequence);
    params[QStringLiteral("supervisor_event_seq")] = sequence;
    event[QStringLiteral("params")] = params;
    session->eventHistory.append(event);
    session->eventHistoryBytes += QJsonDocument(event).toJson(QJsonDocument::Compact).size();
    constexpr qint64 maxEventHistoryBytes = 8 * 1024 * 1024;
    constexpr int maxEventHistory = 256;
    while(session->eventHistory.size() > maxEventHistory || session->eventHistoryBytes > maxEventHistoryBytes)
    {
        session->eventHistoryBytes -= QJsonDocument(session->eventHistory.first()).toJson(QJsonDocument::Compact).size();
        session->eventHistory.removeFirst();
    }
}

void SupervisorServer::onChildDisconnected(ChildSession* session)
{
    if(!session || !sessions.contains(session))
        return;
    if(session->restartScheduled)
        return;
    if(session->ready && !session->attachedClients.isEmpty() && session->restartAttempts < 3)
    {
        failPendingRequests(session, -32025, QStringLiteral("child daemon restarted before the request completed"));
        ++session->restartAttempts;
        session->restartScheduled = true;
        session->ready = false;
        session->authenticating = false;
        session->childSessionId.clear();
        QJsonObject params;
        params[QStringLiteral("session_id")] = session->id;
        params[QStringLiteral("supervisor_session_id")] = session->id;
        params[QStringLiteral("attempt")] = session->restartAttempts;
        params[QStringLiteral("reason")] = QStringLiteral("child_disconnected");
        params[QStringLiteral("timestamp")] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        QJsonObject event;
        event[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
        event[QStringLiteral("method")] = QStringLiteral("event.supervisor_child_restarting");
        event[QStringLiteral("params")] = params;
        recordEvent(session, event);
        for(auto* client : std::as_const(session->attachedClients))
            sendJson(client, QJsonDocument(event));
        if(session->upstream)
        {
            auto* socket = session->upstream;
            disconnect(socket, nullptr, this, nullptr);
            socket->abort();
            socket->deleteLater();
            session->upstream = nullptr;
        }
        if(session->process)
        {
            if(session->process->state() != QProcess::NotRunning)
                session->process->kill();
            session->process->deleteLater();
            session->process = nullptr;
        }
        QTimer::singleShot(250, this, [this, session]()
        {
            if(sessions.contains(session))
            {
                session->restartScheduled = false;
                startChild(session);
            }
        });
        return;
    }
    if(!session->ready && session->process && session->process->state() != QProcess::NotRunning && session->connectAttempts < 50)
    {
        ++session->connectAttempts;
        QTimer::singleShot(100, this, [this, session]()
        {
            connectChild(session);
        });
        return;
    }
    failPendingRequests(session, -32026, QStringLiteral("child daemon disconnected before the request completed"));
    QJsonObject params;
    params[QStringLiteral("session_id")] = session->id;
    params[QStringLiteral("supervisor_session_id")] = session->id;
    params[QStringLiteral("attempts")] = session->restartAttempts;
    QJsonObject event;
    event[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    event[QStringLiteral("method")] = QStringLiteral("event.supervisor_child_failed");
    event[QStringLiteral("params")] = params;
    recordEvent(session, event);
    for(auto* client : std::as_const(session->attachedClients))
    {
        sendJson(client, QJsonDocument(event));
        sendError(client, QJsonValue(QJsonValue::Null), -32022, QStringLiteral("child daemon disconnected"));
    }
    destroySession(session);
}

void SupervisorServer::onChildMessage(ChildSession* session, const QString& message)
{
    if(!session)
        return;
    QJsonParseError parseError{};
    auto document = QJsonDocument::fromJson(message.toUtf8(), &parseError);
    if(parseError.error != QJsonParseError::NoError || !document.isObject())
        return;
    auto object = document.object();
    const auto id = object.value(QStringLiteral("id"));
    auditChild(session, object.value(QStringLiteral("method")).toString().isEmpty()
        ? QStringLiteral("response") : object.value(QStringLiteral("method")).toString(), QStringLiteral("received"));
    if(session->authenticating && id.toString() == QStringLiteral("supervisor-auth"))
    {
        session->authenticating = false;
        if(object.contains(QStringLiteral("error")))
        {
            if(session->owner)
                sendError(session->owner, session->createRequestId, -32021, QStringLiteral("child authentication failed"));
            destroySession(session);
            return;
        }
        session->ready = true;
        session->connectAttempts = 0;
        session->childSessionId = object.value(QStringLiteral("result")).toObject().value(QStringLiteral("session_id")).toString();
        if(session->createPending)
        {
            QJsonObject result;
            result[QStringLiteral("supervisor_session_id")] = session->id;
            result[QStringLiteral("session_id")] = session->id;
            result[QStringLiteral("state")] = QStringLiteral("ready");
            result[QStringLiteral("architecture")] = object.value(QStringLiteral("result")).toObject().value(QStringLiteral("architecture"));
            if(session->owner)
                sendResult(session->owner, session->createRequestId, result);
            session->createPending = false;
        }
        return;
    }
    if(object.contains(QStringLiteral("result")) && object.value(QStringLiteral("result")).isObject())
    {
        auto result = object.value(QStringLiteral("result")).toObject();
        if(result.contains(QStringLiteral("session_id")))
            result[QStringLiteral("session_id")] = session->id;
        result[QStringLiteral("supervisor_session_id")] = session->id;
        result[QStringLiteral("control")] = controlStatus(session);
        object[QStringLiteral("result")] = result;
    }
    if(object.value(QStringLiteral("method")).toString().startsWith(QStringLiteral("event.")))
    {
        auto params = object.value(QStringLiteral("params")).toObject();
        params[QStringLiteral("session_id")] = session->id;
        params[QStringLiteral("supervisor_session_id")] = session->id;
        object[QStringLiteral("params")] = params;
    }
    const auto event = object.value(QStringLiteral("method")).toString().startsWith(QStringLiteral("event."));
    if(event)
    {
        // The child sees the Supervisor's single upstream socket as its owner.
        // Do not expose that internal ownership event; the Supervisor emits
        // the parent-client ownership event above.
        if(object.value(QStringLiteral("method")).toString() == QStringLiteral("event.control_owner_changed"))
            return;
        recordEvent(session, object);
        for(auto* client : std::as_const(session->attachedClients))
            sendJson(client, QJsonDocument(object));
        return;
    }
    QWebSocket* recipient = nullptr;
    if(id.isString() || id.isDouble() || id.isNull())
    {
        const auto suffix = QLatin1Char(':') + jsonRpcIdKey(id);
        for(auto it = session->requestClients.begin(); it != session->requestClients.end(); ++it)
        {
            if(it.key().endsWith(suffix))
            {
                recipient = it.value();
                session->requestIds.remove(it.key());
                session->requestStartedMs.remove(it.key());
                session->requestClients.erase(it);
                break;
            }
        }
    }
    if(!recipient)
    {
        // Notifications do not have a response id; use the active owner only
        // as a best-effort destination for legacy child responses.
    }
    if(!recipient)
        recipient = session->owner;
    sendJson(recipient, QJsonDocument(object));
}

void SupervisorServer::onClientMessage(QWebSocket* client, const QString& message)
{
    if(message.toUtf8().size() > maxMessageBytes)
    {
        sendError(client, QJsonValue(QJsonValue::Null), -32600, QStringLiteral("JSON-RPC message exceeds 4 MiB limit"));
        client->close(QWebSocketProtocol::CloseCodeTooMuchData, QStringLiteral("message too large"));
        return;
    }
    QJsonParseError parseError{};
    const auto document = QJsonDocument::fromJson(message.toUtf8(), &parseError);
    if(parseError.error != QJsonParseError::NoError || !document.isObject())
    {
        sendError(client, QJsonValue(QJsonValue::Null), -32600, QStringLiteral("Invalid Request"));
        return;
    }
    const auto request = document.object();
    const auto id = request.value(QStringLiteral("id"));
    const auto method = request.value(QStringLiteral("method")).toString();
    const auto params = request.value(QStringLiteral("params")).toObject();
    if(request.value(QStringLiteral("jsonrpc")).toString() != QStringLiteral("2.0") || method.isEmpty())
    {
        sendError(client, id, -32600, QStringLiteral("Invalid Request"));
        return;
    }
    if(!allowRequest(client))
    {
        audit(client, method, id, QStringLiteral("rate_limited"));
        sendError(client, id, -32010, QStringLiteral("request rate limit exceeded"));
        return;
    }
    audit(client, method, id, QStringLiteral("received"));
    if(method == QStringLiteral("session.authenticate"))
    {
        if(params.value(QStringLiteral("token")).toString() == authToken)
        {
            authenticatedClients.insert(client, true);
            audit(client, method, id, QStringLiteral("authenticated"));
            QJsonObject result;
            result[QStringLiteral("authenticated")] = true;
            result[QStringLiteral("access")] = QStringLiteral("control");
            sendResult(client, id, result);
        }
        else
        {
            audit(client, method, id, QStringLiteral("authentication_failed"));
            sendError(client, id, -32003, QStringLiteral("authentication failed"));
        }
        return;
    }
    if(!authenticated(client))
    {
        audit(client, method, id, QStringLiteral("authentication_required"));
        sendError(client, id, -32003, QStringLiteral("authentication required"));
        return;
    }
    if(method == QStringLiteral("session.list"))
    {
        QJsonArray result;
        for(const auto* session : std::as_const(sessions))
        {
            QJsonObject item;
            item[QStringLiteral("session_id")] = session->id;
            item[QStringLiteral("state")] = session->ready ? QStringLiteral("ready") : QStringLiteral("starting");
            item[QStringLiteral("port")] = static_cast<int>(session->port);
            item[QStringLiteral("control")] = controlStatus(session);
            result.append(item);
        }
        sendResult(client, id, result);
        return;
    }
    if(method == QStringLiteral("session.create"))
    {
        createSession(client, id, params);
        return;
    }
    auto* session = sessionFor(client, params);
    if(!session || !session->ready || !session->upstream)
    {
        sendError(client, id, -32023, QStringLiteral("supervisor session is not ready or not found"));
        return;
    }
    session->attachedClients.insert(client);
    if(method == QStringLiteral("session.events_since"))
    {
        const auto since = params.value(QStringLiteral("event_seq")).toVariant().toLongLong();
        if(since < 0)
        {
            sendError(client, id, -32602, QStringLiteral("event_seq must be non-negative"));
            return;
        }
        QJsonArray events;
        bool historyTruncated = false;
        if(!session->eventHistory.isEmpty())
        {
            const auto oldest = session->eventHistory.first().value(QStringLiteral("params")).toObject()
                .value(QStringLiteral("supervisor_event_seq")).toVariant().toLongLong();
            historyTruncated = since + 1 < oldest;
        }
        for(const auto& event : std::as_const(session->eventHistory))
        {
            if(event.value(QStringLiteral("params")).toObject().value(QStringLiteral("supervisor_event_seq"))
                .toVariant().toLongLong() > since)
                events.append(event);
        }
        QJsonObject result;
        result[QStringLiteral("from_event_seq")] = since;
        result[QStringLiteral("to_event_seq")] = session->eventSequence;
        result[QStringLiteral("history_truncated")] = historyTruncated;
        result[QStringLiteral("events")] = events;
        sendResult(client, id, result);
        return;
    }
    if(method == QStringLiteral("debug.control_status"))
    {
        sendResult(client, id, controlStatus(session));
        return;
    }
    if(method == QStringLiteral("debug.control_acquire"))
    {
        if(session->owner && session->owner != client)
        {
            sendError(client, id, -32012, QStringLiteral("debug control is owned by another client"));
            return;
        }
        if(!session->owner)
        {
            session->owner = client;
            publishControlOwner(session, QStringLiteral("acquired"));
        }
        if(controlLeaseMs > 0)
            session->controlLeaseDeadlineMs = QDateTime::currentMSecsSinceEpoch() + controlLeaseMs;
        sendResult(client, id, controlStatus(session));
        return;
    }
    if(method == QStringLiteral("debug.control_release"))
    {
        if(session->owner && session->owner != client)
        {
            sendError(client, id, -32013, QStringLiteral("only the control owner can release control"));
            return;
        }
        releaseControl(session, QStringLiteral("released"));
        sendResult(client, id, controlStatus(session));
        return;
    }
    if(!checkControl(client, session, method, id))
        return;
    auto forwarded = request;
    auto forwardedParams = params;
    if(forwardedParams.contains(QStringLiteral("supervisor_session_id")))
        forwardedParams.remove(QStringLiteral("supervisor_session_id"));
    if(forwardedParams.value(QStringLiteral("session_id")).toString() == session->id)
        forwardedParams[QStringLiteral("session_id")] = session->childSessionId;
    if(!forwardedParams.isEmpty() || request.contains(QStringLiteral("params")))
        forwarded[QStringLiteral("params")] = forwardedParams;
    if(id.isString() || id.isDouble() || id.isNull())
    {
        session->requestClients.insert(requestKey(client, id), client);
        session->requestIds.insert(requestKey(client, id), id);
        session->requestStartedMs.insert(requestKey(client, id), QDateTime::currentMSecsSinceEpoch());
    }
    sendJson(session->upstream, QJsonDocument(forwarded));
}
