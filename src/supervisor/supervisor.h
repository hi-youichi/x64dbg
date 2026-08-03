#pragma once

#include <QHash>
#include <QJsonValue>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QWebSocket>

#include <cstdint>

class QWebSocketServer;
class QProcess;
class QTimer;

class SupervisorServer final : public QObject
{
public:
    explicit SupervisorServer(QObject* parent = nullptr);
    ~SupervisorServer() override;

    bool start(const QString& address, uint16_t port, const QString& childPath,
               const QString& token, uint32_t maxSessions, uint16_t childPortBase,
               uint32_t maxClients, const QString& auditPath, uint64_t auditMaxBytes,
               uint32_t maxRequestsPerSecond, uint32_t maxSessionsPerClient,
               uint32_t controlLeaseMs, uint32_t requestTimeoutMs);
    void stop();

private:
    struct ChildSession
    {
        QString id;
        QString childToken;
        QString childSessionId;
        uint16_t port = 0;
        QProcess* process = nullptr;
        QWebSocket* upstream = nullptr;
        QWebSocket* owner = nullptr;
        qint64 controlLeaseDeadlineMs = 0;
        QSet<QWebSocket*> attachedClients;
        QHash<QString, QWebSocket*> requestClients;
        QHash<QString, QJsonValue> requestIds;
        QHash<QString, qint64> requestStartedMs;
        QList<QJsonObject> eventHistory;
        qint64 eventSequence = 0;
        qint64 eventHistoryBytes = 0;
        QJsonValue createRequestId;
        bool authenticating = false;
        bool ready = false;
        int connectAttempts = 0;
        int restartAttempts = 0;
        bool createPending = true;
        bool restartScheduled = false;
        QString userDirectory;
    };

    void onNewConnection();
    void onClientMessage(QWebSocket* client, const QString& message);
    void onClientDisconnected(QWebSocket* client);
    void onChildMessage(ChildSession* session, const QString& message);
    void onChildDisconnected(ChildSession* session);
    void failPendingRequests(ChildSession* session, int code, const QString& message);
    void recordEvent(ChildSession* session, QJsonObject& event);
    void sendError(QWebSocket* client, const QJsonValue& id, int code, const QString& message);
    void sendResult(QWebSocket* client, const QJsonValue& id, const QJsonValue& result);
    void sendJson(QWebSocket* socket, const QJsonDocument& document);
    void createSession(QWebSocket* client, const QJsonValue& id, const QJsonObject& params);
    void startChild(ChildSession* session);
    void connectChild(ChildSession* session);
    ChildSession* findSession(const QString& id) const;
    ChildSession* sessionFor(QWebSocket* client, const QJsonObject& params) const;
    void destroySession(ChildSession* session);
    bool authenticated(QWebSocket* client) const;
    void audit(QWebSocket* client, const QString& method, const QJsonValue& id, const QString& outcome);
    void auditChild(ChildSession* session, const QString& kind, const QString& outcome);
    void publishControlOwner(ChildSession* session, const QString& reason);
    void releaseControl(ChildSession* session, const QString& reason);
    bool isControlMethod(const QString& method) const;
    bool checkControl(QWebSocket* client, ChildSession* session, const QString& method,
                      const QJsonValue& id);
    static QJsonObject controlStatus(const ChildSession* session);
    static QString requestKey(QWebSocket* client, const QJsonValue& id);
    bool allowRequest(QWebSocket* client);

    QWebSocketServer* server = nullptr;
    QString childPath;
    QString authToken;
    uint32_t maxSessions = 8;
    uint32_t maxClients = 16;
    uint32_t maxRequestsPerSecond = 0;
    uint32_t maxSessionsPerClient = 4;
    uint32_t controlLeaseMs = 60000;
    uint32_t requestTimeoutMs = 120000;
    static constexpr int maxMessageBytes = 4 * 1024 * 1024;
    QString auditFilePath;
    uint64_t auditMaxBytes = 64 * 1024 * 1024;
    uint16_t childPortBase = 19000;
    QList<QWebSocket*> clients;
    QHash<QWebSocket*, bool> authenticatedClients;
    QHash<QWebSocket*, qint64> requestWindowStartMs;
    QHash<QWebSocket*, uint32_t> requestWindowCount;
    QList<ChildSession*> sessions;
    QTimer* controlLeaseTimer = nullptr;
};
