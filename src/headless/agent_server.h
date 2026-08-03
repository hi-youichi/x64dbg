#pragma once

#include <QObject>
#include <QJsonArray>
#include <QList>
#include <QJsonObject>
#include <QJsonValue>
#include <QHash>
#include <QSet>
#include <QString>
#include <QTimer>

#include <functional>
#include <string>

class QWebSocket;
class QWebSocketServer;

class AgentServer final : public QObject
{
public:
    using RequestId = QJsonValue;
    using CommandHandler = std::function<void(QWebSocket*, RequestId, const std::string&)>;
    using MetadataCommandHandler = std::function<void(QWebSocket*, RequestId, const std::string&, const std::string&)>;
    using ShutdownHandler = std::function<void()>;
    using SessionPolicyHandler = std::function<void(const std::string&)>;
    using LaunchEnvironmentHandler = std::function<void(const QJsonObject&)>;
    using CancellationHandler = std::function<bool(qint64, std::string&)>;
    using StateProvider = std::function<std::string()>;
    using InspectionHandler = std::function<bool(const std::string&, const QJsonObject&, std::string&, std::string&)>;
    using PluginCommandValidator = std::function<bool(int, const std::string&)>;

    explicit AgentServer(bool secure = false, QObject* parent = nullptr);
    ~AgentServer() override;

    bool start(const std::string& address, uint16_t port, const std::string& token = {}, const std::string& readonlyToken = {}, const std::string& certificate = {}, const std::string& key = {});
    void stop();
    void setCommandHandler(CommandHandler handler);
    void setMetadataCommandHandler(MetadataCommandHandler handler);
    void setShutdownHandler(ShutdownHandler handler);
    void setSessionPolicyHandler(SessionPolicyHandler handler);
    void setLaunchEnvironmentHandler(LaunchEnvironmentHandler handler);
    void setCancellationHandler(CancellationHandler handler);
    void setStateProvider(StateProvider provider);
    void setInspectionHandler(InspectionHandler handler);
    void setPluginCommandValidator(PluginCommandValidator handler);
    void setResourceLimits(uint32_t maxClients, uint32_t maxQueuedBytes);
    void setRequestRateLimit(uint32_t maxRequestsPerSecond);
    void setAuditFile(const std::string& path);
    void setAuditMaxBytes(uint64_t maxBytes);

    void sendResult(QWebSocket* socket, const RequestId& id, const std::string& resultJson);
    void sendResultValue(QWebSocket* socket, const RequestId& id, const QJsonValue& result);
    void sendAccepted(QWebSocket* socket, const RequestId& id, const std::string& operation);
    void sendError(QWebSocket* socket, const RequestId& id, int code, const std::string& message);
    void sendEvent(const std::string& method, const std::string& paramsJson);

private:
    void onNewConnection();
    void onTextMessage(QWebSocket* socket, const QString& message);
    void sendEventOnThread(const std::string& method, const std::string& paramsJson);
    void serviceWaiters();
    void serviceLaunches();
    void serviceControlLease();
    void dispatchCommand(QWebSocket* socket, const RequestId& id, const std::string& command, const std::string& resultFields = {});
    void sendJson(QWebSocket* socket, const QString& message);
    bool allowRequest(QWebSocket* socket);
    void auditRequest(QWebSocket* socket, const QString& method, const RequestId& id, const QString& outcome);

    struct PendingWait
    {
        QWebSocket* socket = nullptr;
        RequestId id;
        QString eventName;
        QSet<QString> eventNames;
        qint64 afterEventSequence = 0;
        qint64 operationId = -1;
        QString kind;
        QString address;
        qint64 threadId = -1;
        qint64 deadlineMs = 0;
        bool ignoreFirstChanceExceptions = false;
        bool pauseOnTimeout = true;
        bool pauseOnDisconnect = true;
        bool ownsExecution = false;
    };

    struct PendingLaunch
    {
        QWebSocket* socket = nullptr;
        RequestId id;
        qint64 deadlineMs = 0;
        qint64 timeoutMs = 0;
        qint64 operationId = 0;
    };

    QWebSocketServer* server = nullptr;
    bool secure = false;
    bool exceptionDumpEnabled = false;
    bool exceptionDumpPending = false;
    QString exceptionDumpPath;
    QSet<quint32> exceptionDumpCodes;
    bool exceptionDumpCodesConfigured = false;
    uint32_t maxClients = 8;
    uint32_t maxQueuedBytes = 8 * 1024 * 1024;
    uint32_t maxRequestsPerSecond = 0;
    std::string auditFilePath;
    uint64_t auditMaxBytes = 64 * 1024 * 1024;
    QList<QWebSocket*> clients;
    QHash<QWebSocket*, QString> connectionIds;
    QHash<QWebSocket*, QSet<QString>> eventSubscriptions;
    QHash<QWebSocket*, qint64> eventSubscriptionThreadIds;
    QHash<QWebSocket*, qint64> eventSubscriptionOperationIds;
    QHash<QWebSocket*, QString> eventSubscriptionAddresses;
    QHash<QWebSocket*, QString> eventSubscriptionKinds;
    QHash<QWebSocket*, qint64> eventAcknowledgements;
    QSet<QWebSocket*> authenticatedClients;
    QList<QJsonObject> eventHistory;
    CommandHandler commandHandler;
    MetadataCommandHandler metadataCommandHandler;
    ShutdownHandler shutdownHandler;
    SessionPolicyHandler sessionPolicyHandler;
    LaunchEnvironmentHandler launchEnvironmentHandler;
    CancellationHandler cancellationHandler;
    StateProvider stateProvider;
    InspectionHandler inspectionHandler;
    PluginCommandValidator pluginCommandValidator;
    qint64 eventSequence = 0;
    qint64 eventHistoryBytes = 0;
    qint64 currentStopId = 0;
    QString sessionId;
    QString authToken;
    QString readonlyToken;
    QSet<QWebSocket*> privilegedClients;
    QWebSocket* controlOwner = nullptr;
    bool executionBusy = false;
    qint64 executionOperationId = 0;
    QString executionRequestKey;
    QString executionCommand;
    qint64 controlLeaseDeadlineMs = 0;
    qint64 controlLeaseDurationMs = 0;
    QHash<QWebSocket*, qint64> requestWindowStartMs;
    QHash<QWebSocket*, uint32_t> requestWindowCount;
    QList<PendingWait> pendingWaits;
    QList<PendingLaunch> pendingLaunches;
    QHash<QString, QJsonObject> operationStates;
    QHash<QString, int> pendingRunUntilIgnoreCounts;
    QHash<qint64, int> runUntilIgnoreCounts;
    QTimer waitTimer;
    QTimer controlLeaseTimer;
    std::string lastLaunchCommand;
    QJsonObject lastLaunchEnvironment;
    QString lastLaunchInitialBreak = QStringLiteral("system");
    QString launchInitialBreak = QStringLiteral("system");
    int autoRunsAfterInitialBreak = 0;
    bool reinstallBreakpointsOnNextInitialBreak = false;

    struct TypedBreakpoint
    {
        QString kind;
        QString location;
        QString resolvedAddress;
        QJsonObject properties;
        std::string createCommand;
        std::string deleteCommand;
        std::string enableCommand;
        std::string disableCommand;
        qint64 agentHitCount = 0;
        qint64 lastHitEventSeq = 0;
        qint64 lastHitThreadId = -1;
        QString lastHitAddress;
    };
    QHash<QString, TypedBreakpoint> typedBreakpoints;

    struct WatchExpression
    {
        QString expression;
        QString name;
        bool enabled = true;
        bool hasLastValue = false;
        bool lastValid = false;
        QString lastValue;
        QString lastError;
    };
    QHash<QString, WatchExpression> watchExpressions;
};
