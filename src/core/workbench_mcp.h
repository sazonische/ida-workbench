#pragma once
#include "manager.h"
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <optional>

class QTcpServer;
class QTcpSocket;

// Built-in localhost Streamable HTTP MCP server hosted directly inside IDA Workbench
// (http://127.0.0.1:<port>/mcp). Enabled by default and toggleable in the GUI/Settings.
// Speaks directly to the live Manager instance — no CLI flags and no separate process.
class WorkbenchMcpServer : public QObject {
	Q_OBJECT
public:
	static constexpr char SERVER_NAME[] = "ida-workbench";
	static constexpr int DEFAULT_PORT = 17337;

	explicit WorkbenchMcpServer(Manager* manager, QObject* parent = nullptr);
	~WorkbenchMcpServer() override;

	bool Start(int port, QString* error = nullptr);
	void Stop();

	[[nodiscard]] bool IsRunning() const;
	[[nodiscard]] int ListeningPort() const;
	[[nodiscard]] QString EndpointUrl() const;
	[[nodiscard]] QString LastError() const { return _lastError; }

	static QString UrlForPort(int port);

	// Process one JSON-RPC 2.0 request. Returns std::nullopt for notifications.
	std::optional<QJsonObject> HandleMessage(const QJsonObject& message, QString* newSessionId = nullptr);

signals:
	void Log(const QString& message);
	void StateChanged(bool running, int port, const QString& error);

private:
	struct ConnectionBuffer {
		QByteArray data;
	};

	Manager* _manager = nullptr;
	QTcpServer* _server = nullptr;
	QHash<QTcpSocket*, ConnectionBuffer> _connections;
	QSet<QString> _sessions;
	QString _lastError;

	void OnNewConnection();
	void OnReadyRead(QTcpSocket* socket);
	void ProcessHttpRequest(QTcpSocket* socket, const QString& method, const QString& path, const QHash<QString, QString>& headers, const QByteArray& body);
	static void SendHttpResponse(QTcpSocket* socket, int statusCode, const QByteArray& statusText, const QByteArray& contentType, const QByteArray& body, const QList<QPair<QByteArray, QByteArray>>& extraHeaders = {});
	static bool AllowedOrigin(const QString& origin);

	const Workspace* FindWorkspace(const QVector<Workspace>& workspaces, const QString& tag) const;
	QString NormalizeRevision(const Workspace& workspace, const QString& requested, QString* error) const;
	QJsonObject DescribeModule(const QVector<Workspace>& workspaces, const QVector<ExtraLib>& extras, const Workspace& workspace, const QString& relative, const QString& revision);
	QJsonObject DescribeExtraLib(const ExtraLib& extra);

	QJsonObject ToolListWorkspaces();
	QJsonObject ToolListRevisions(const QJsonObject& args, QString* error);
	QJsonObject ToolListLibraries(const QJsonObject& args, QString* error);
	QJsonObject ToolFindLibrary(const QJsonObject& args, QString* error);
	QJsonObject ToolDiffRevisions(const QJsonObject& args, QString* error);
	QJsonObject ToolLabelRevision(const QJsonObject& args, QString* error);
	QJsonObject ToolSnapshotUpdate(const QJsonObject& args, QString* error);
	QJsonObject ToolAnalyzeLibrary(const QJsonObject& args, QString* error);
	QJsonObject ToolWorkbenchStatus();

	static QJsonObject ToolCatalog();
	static QJsonObject MakeToolResult(const QJsonObject& payload, bool isError = false);
	static QJsonObject MakeError(const QJsonValue& id, int code, const QString& message);
};
