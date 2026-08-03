#include "supervisor.h"

#include <QCoreApplication>
#include <QCommandLineParser>
#include <QFileInfo>

#ifdef _WIN64
static constexpr const char* defaultChildName = "x64dbg-cli.exe";
#else
static constexpr const char* defaultChildName = "x32dbg-cli.exe";
#endif

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("x64dbg multi-session supervisor"));
    parser.addHelpOption();
    QCommandLineOption listenOption(QStringList() << QStringLiteral("l") << QStringLiteral("server-listen"), QStringLiteral("Listen address"), QStringLiteral("address"), QStringLiteral("127.0.0.1"));
    QCommandLineOption portOption(QStringList() << QStringLiteral("p") << QStringLiteral("server-port"), QStringLiteral("Listen port"), QStringLiteral("port"), QStringLiteral("8876"));
    QCommandLineOption tokenOption(QStringLiteral("server-token"), QStringLiteral("Control token"), QStringLiteral("token"));
    QCommandLineOption childOption(QStringLiteral("child"), QStringLiteral("CLI daemon executable"), QStringLiteral("path"), QCoreApplication::applicationDirPath() + QLatin1Char('/') + QString::fromUtf8(defaultChildName));
    QCommandLineOption maxOption(QStringLiteral("max-sessions"), QStringLiteral("Maximum child sessions"), QStringLiteral("count"), QStringLiteral("8"));
    QCommandLineOption clientsOption(QStringLiteral("max-clients"), QStringLiteral("Maximum WebSocket clients"), QStringLiteral("count"), QStringLiteral("16"));
    QCommandLineOption auditOption(QStringLiteral("audit-file"), QStringLiteral("JSONL supervisor audit file"), QStringLiteral("path"));
    QCommandLineOption auditSizeOption(QStringLiteral("audit-max-bytes"), QStringLiteral("Rotate audit file at this size"), QStringLiteral("bytes"), QStringLiteral("67108864"));
    QCommandLineOption requestRateOption(QStringLiteral("max-requests-per-second"), QStringLiteral("Per-client request rate, zero disables"), QStringLiteral("count"), QStringLiteral("0"));
    QCommandLineOption sessionQuotaOption(QStringLiteral("max-sessions-per-client"), QStringLiteral("Maximum sessions per client"), QStringLiteral("count"), QStringLiteral("4"));
    QCommandLineOption childPortOption(QStringLiteral("child-port-base"), QStringLiteral("First child daemon port"), QStringLiteral("port"), QStringLiteral("19000"));
    QCommandLineOption controlLeaseOption(QStringLiteral("control-lease-ms"), QStringLiteral("Supervisor control lease in milliseconds, zero disables expiry"), QStringLiteral("milliseconds"), QStringLiteral("60000"));
    QCommandLineOption requestTimeoutOption(QStringLiteral("request-timeout-ms"), QStringLiteral("Forwarded RPC timeout in milliseconds, zero disables expiry"), QStringLiteral("milliseconds"), QStringLiteral("120000"));
    parser.addOption(listenOption);
    parser.addOption(portOption);
    parser.addOption(tokenOption);
    parser.addOption(childOption);
    parser.addOption(maxOption);
    parser.addOption(clientsOption);
    parser.addOption(auditOption);
    parser.addOption(auditSizeOption);
    parser.addOption(requestRateOption);
    parser.addOption(sessionQuotaOption);
    parser.addOption(childPortOption);
    parser.addOption(controlLeaseOption);
    parser.addOption(requestTimeoutOption);
    parser.process(app);
    bool ok = false;
    const auto port = parser.value(portOption).toUShort(&ok);
    if(!ok || port == 0)
        return 2;
    const auto maxSessions = parser.value(maxOption).toUInt(&ok);
    if(!ok || maxSessions == 0 || maxSessions > 256)
        return 2;
    const auto maxClients = parser.value(clientsOption).toUInt(&ok);
    if(!ok || maxClients == 0 || maxClients > 256)
        return 2;
    const auto childPort = parser.value(childPortOption).toUShort(&ok);
    if(!ok || childPort == 0)
        return 2;
    const auto auditMaxBytes = parser.value(auditSizeOption).toULongLong(&ok);
    if(!ok || auditMaxBytes < 1024ULL * 1024 || auditMaxBytes > 1024ULL * 1024 * 1024)
        return 2;
    const auto maxRequestsPerSecond = parser.value(requestRateOption).toUInt(&ok);
    if(!ok || maxRequestsPerSecond > 100000)
        return 2;
    const auto maxSessionsPerClient = parser.value(sessionQuotaOption).toUInt(&ok);
    if(!ok || maxSessionsPerClient == 0 || maxSessionsPerClient > 256)
        return 2;
    const auto controlLeaseMs = parser.value(controlLeaseOption).toUInt(&ok);
    if(!ok || controlLeaseMs > 24U * 60U * 60U * 1000U)
        return 2;
    const auto requestTimeoutMs = parser.value(requestTimeoutOption).toUInt(&ok);
    if(!ok || requestTimeoutMs > 24U * 60U * 60U * 1000U)
        return 2;
    SupervisorServer supervisor;
    if(!supervisor.start(parser.value(listenOption), port, QFileInfo(parser.value(childOption)).absoluteFilePath(), parser.value(tokenOption), maxSessions, childPort, maxClients, parser.value(auditOption), auditMaxBytes, maxRequestsPerSecond, maxSessionsPerClient, controlLeaseMs, requestTimeoutMs))
        return 2;
    return app.exec();
}
