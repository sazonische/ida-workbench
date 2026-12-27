#include "workbench_mcp.h"
#include "revisions.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <QUuid>
#include <algorithm>

namespace {

	QString CanonicalNativePath(const QString& path) {
		const QFileInfo info(path);
		const QString resolved = info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
		return QDir::toNativeSeparators(resolved);
	}

	QJsonObject JsonSchemaProp(const QString& type, const QString& description) {
		return {{"type", type}, {"description", description}};
	}

	QJsonObject MakeToolDef(const QString& name, const QString& description, const QJsonObject& properties, const QStringList& required = {}) {
		QJsonObject schema{{"type", "object"}, {"properties", properties}};
		if (!required.isEmpty()) {
			schema["required"] = QJsonArray::fromStringList(required);
		}
		return {{"name", name}, {"description", description}, {"inputSchema", schema}};
	}

} // namespace

WorkbenchMcpServer::WorkbenchMcpServer(Manager* manager, QObject* parent) :
	QObject(parent),
	_manager(manager) {
}

WorkbenchMcpServer::~WorkbenchMcpServer() {
	blockSignals(true);
	Stop();
}

QString WorkbenchMcpServer::UrlForPort(int port) {
	return QString("http://127.0.0.1:%1/mcp").arg(port > 0 ? port : DEFAULT_PORT);
}

bool WorkbenchMcpServer::IsRunning() const {
	return _server && _server->isListening();
}

int WorkbenchMcpServer::ListeningPort() const {
	return IsRunning() ? static_cast<int>(_server->serverPort()) : 0;
}

QString WorkbenchMcpServer::EndpointUrl() const {
	return UrlForPort(ListeningPort());
}

bool WorkbenchMcpServer::Start(int port, QString* error) {
	if (IsRunning() && port > 0 && ListeningPort() == port) {
		return true;
	}
	Stop();
	_lastError.clear();
	_server = new QTcpServer(this);
	connect(_server, &QTcpServer::newConnection, this, &WorkbenchMcpServer::OnNewConnection);
	const quint16 bindPort = (port >= 0 && port <= 65535) ? static_cast<quint16>(port) : static_cast<quint16>(DEFAULT_PORT);
	if (!_server->listen(QHostAddress::LocalHost, bindPort)) {
		_lastError = _server->errorString();
		delete _server;
		_server = nullptr;
		if (error) {
			*error = _lastError;
		}
		emit Log(QString("[workbench-mcp] cannot listen on 127.0.0.1:%1: %2").arg(bindPort).arg(_lastError));
		emit StateChanged(false, bindPort, _lastError);
		return false;
	}
	const int actualPort = ListeningPort();
	emit Log(QString("[workbench-mcp] listening on %1").arg(UrlForPort(actualPort)));
	emit StateChanged(true, actualPort, {});
	return true;
}

void WorkbenchMcpServer::Stop() {
	const bool wasRunning = IsRunning();
	const int prevPort = ListeningPort();
	for (auto it = _connections.begin(); it != _connections.end(); ++it) {
		if (QTcpSocket* sock = it.key()) {
			sock->disconnect(this);
			sock->disconnectFromHost();
			sock->deleteLater();
		}
	}
	_connections.clear();
	_sessions.clear();
	if (_server) {
		_server->close();
		delete _server;
		_server = nullptr;
	}
	if (wasRunning) {
		emit Log(QString("[workbench-mcp] stopped (was on port %1)").arg(prevPort));
		emit StateChanged(false, prevPort, {});
	}
}

bool WorkbenchMcpServer::AllowedOrigin(const QString& origin) {
	if (origin.trimmed().isEmpty()) {
		return true;
	}
	const QUrl url(origin.trimmed());
	const QString host = url.host().toLower();
	return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

void WorkbenchMcpServer::OnNewConnection() {
	if (!_server) {
		return;
	}
	while (QTcpSocket* socket = _server->nextPendingConnection()) {
		_connections.insert(socket, {});
		connect(socket, &QTcpSocket::readyRead, this, [this, socket] { OnReadyRead(socket); });
		connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
			_connections.remove(socket);
			socket->deleteLater();
		});
	}
}

void WorkbenchMcpServer::OnReadyRead(QTcpSocket* socket) {
	auto it = _connections.find(socket);
	if (it == _connections.end()) {
		return;
	}
	it->data += socket->readAll();
	if (it->data.size() > 8 * 1024 * 1024) {
		SendHttpResponse(socket, 413, "Payload Too Large", "application/json", "{\"error\":\"Request too large\"}");
		socket->disconnectFromHost();
		return;
	}

	const qsizetype headerEnd = it->data.indexOf("\r\n\r\n");
	if (headerEnd < 0) {
		return;
	}
	const QByteArray headerBlock = it->data.left(headerEnd);
	const QList<QByteArray> lines = headerBlock.split('\n');
	if (lines.isEmpty()) {
		SendHttpResponse(socket, 400, "Bad Request", "application/json", "{\"error\":\"Malformed HTTP request\"}");
		socket->disconnectFromHost();
		return;
	}
	const QList<QByteArray> requestLine = lines.first().trimmed().split(' ');
	if (requestLine.size() < 2) {
		SendHttpResponse(socket, 400, "Bad Request", "application/json", "{\"error\":\"Malformed request line\"}");
		socket->disconnectFromHost();
		return;
	}
	const QString method = QString::fromLatin1(requestLine[0]).toUpper();
	const QString rawPath = QString::fromLatin1(requestLine[1]);
	const QString path = rawPath.section('?', 0, 0);

	QHash<QString, QString> headers;
	for (qsizetype i = 1; i < lines.size(); ++i) {
		const QByteArray line = lines[i].trimmed();
		const qsizetype colon = line.indexOf(':');
		if (colon > 0) {
			headers.insert(QString::fromLatin1(line.left(colon)).trimmed().toLower(),
						   QString::fromLatin1(line.mid(colon + 1)).trimmed());
		}
	}

	const qint64 contentLength = headers.value("content-length").toLongLong();
	const qsizetype bodyStart = headerEnd + 4;
	if (contentLength > 0 && it->data.size() - bodyStart < contentLength) {
		return; // wait for remaining body bytes
	}
	const QByteArray body = contentLength > 0 ? it->data.mid(bodyStart, contentLength) : it->data.mid(bodyStart);
	it->data.remove(0, bodyStart + qMax<qint64>(0, contentLength));

	ProcessHttpRequest(socket, method, path, headers, body);
}

void WorkbenchMcpServer::SendHttpResponse(QTcpSocket* socket, int statusCode, const QByteArray& statusText, const QByteArray& contentType, const QByteArray& body, const QList<QPair<QByteArray, QByteArray>>& extraHeaders) {
	QByteArray out;
	out += "HTTP/1.1 " + QByteArray::number(statusCode) + " " + statusText + "\r\n";
	if (!contentType.isEmpty()) {
		out += "Content-Type: " + contentType + "\r\n";
	}
	out += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
	out += "Connection: close\r\n";
	out += "Cache-Control: no-store\r\n";
	out += "Access-Control-Allow-Origin: *\r\n";
	out += "Access-Control-Allow-Methods: POST, DELETE, OPTIONS\r\n";
	out += "Access-Control-Allow-Headers: Content-Type, Accept, Mcp-Session-Id, MCP-Protocol-Version\r\n";
	out += "Access-Control-Expose-Headers: Mcp-Session-Id\r\n";
	for (const auto& header : extraHeaders) {
		out += header.first + ": " + header.second + "\r\n";
	}
	out += "\r\n";
	out += body;
	socket->write(out);
	socket->flush();
	socket->disconnectFromHost();
}

void WorkbenchMcpServer::ProcessHttpRequest(QTcpSocket* socket, const QString& method, const QString& path, const QHash<QString, QString>& headers, const QByteArray& body) {
	if (!AllowedOrigin(headers.value("origin"))) {
		SendHttpResponse(socket, 403, "Forbidden", "application/json", "{\"error\":\"Forbidden Origin\"}");
		return;
	}
	if (method == "OPTIONS") {
		SendHttpResponse(socket, 204, "No Content", {}, {});
		return;
	}
	if (path != "/mcp" && path != "/") {
		SendHttpResponse(socket, 404, "Not Found", "application/json", "{\"error\":\"Not found; use /mcp\"}");
		return;
	}
	if (method == "GET") {
		// Streamable HTTP spec: return 405 when the server does not offer a GET SSE stream.
		SendHttpResponse(socket, 405, "Method Not Allowed", "application/json", "{\"error\":\"Use POST /mcp for JSON-RPC requests\"}", {{"Allow", "POST, DELETE, OPTIONS"}});
		return;
	}
	if (method == "DELETE") {
		const QString sessionId = headers.value("mcp-session-id");
		if (!sessionId.isEmpty()) {
			_sessions.remove(sessionId);
		}
		SendHttpResponse(socket, 204, "No Content", {}, {});
		return;
	}
	if (method != "POST") {
		SendHttpResponse(socket, 405, "Method Not Allowed", "application/json", "{\"error\":\"Method not allowed\"}", {{"Allow", "POST, DELETE, OPTIONS"}});
		return;
	}

	QJsonParseError parseError;
	const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
	if (doc.isNull() || (!doc.isObject() && !doc.isArray())) {
		const QByteArray errBody = QJsonDocument(MakeError(QJsonValue::Null, -32700, "Parse error: " + parseError.errorString())).toJson(QJsonDocument::Compact);
		SendHttpResponse(socket, 400, "Bad Request", "application/json", errBody);
		return;
	}

	QString newSessionId;
	if (doc.isObject()) {
		const auto reply = HandleMessage(doc.object(), &newSessionId);
		if (!reply) {
			SendHttpResponse(socket, 202, "Accepted", {}, {});
			return;
		}
		QList<QPair<QByteArray, QByteArray>> extra;
		if (!newSessionId.isEmpty()) {
			extra.append({"Mcp-Session-Id", newSessionId.toUtf8()});
		}
		SendHttpResponse(socket, 200, "OK", "application/json; charset=utf-8", QJsonDocument(*reply).toJson(QJsonDocument::Compact), extra);
		return;
	}

	// JSON-RPC batch support
	QJsonArray replies;
	for (const QJsonValue item : doc.array()) {
		if (!item.isObject()) {
			replies.append(MakeError(QJsonValue::Null, -32600, "Invalid Request"));
			continue;
		}
		QString sid;
		const auto reply = HandleMessage(item.toObject(), &sid);
		if (!sid.isEmpty()) {
			newSessionId = sid;
		}
		if (reply) {
			replies.append(*reply);
		}
	}
	if (replies.isEmpty()) {
		SendHttpResponse(socket, 202, "Accepted", {}, {});
		return;
	}
	QList<QPair<QByteArray, QByteArray>> extra;
	if (!newSessionId.isEmpty()) {
		extra.append({"Mcp-Session-Id", newSessionId.toUtf8()});
	}
	SendHttpResponse(socket, 200, "OK", "application/json; charset=utf-8", QJsonDocument(replies).toJson(QJsonDocument::Compact), extra);
}

const Workspace* WorkbenchMcpServer::FindWorkspace(const QVector<Workspace>& workspaces, const QString& tag) const {
	for (const Workspace& ws : workspaces) {
		if (ws.tag.compare(tag, Qt::CaseInsensitive) == 0) {
			return &ws;
		}
	}
	return nullptr;
}

QString WorkbenchMcpServer::NormalizeRevision(const Workspace& workspace, const QString& requested, QString* error) const {
	const QString trimmed = requested.trimmed();
	if (trimmed.isEmpty() || trimmed.compare("current", Qt::CaseInsensitive) == 0) {
		return {};
	}
	if (workspace.depot.enabled && trimmed == workspace.depot.manifest) {
		return {};
	}
	const QStringList stored = _manager->StoredVersions(workspace.tag);
	if (stored.contains(trimmed)) {
		return trimmed;
	}
	if (error) {
		*error = QString("Revision '%1' was not found in workspace '%2'. Call list_revisions to see valid revisions.").arg(trimmed, workspace.tag);
	}
	return {};
}

QJsonObject WorkbenchMcpServer::DescribeModule(const QVector<Workspace>& workspaces, const QVector<ExtraLib>& extras, const Workspace& workspace, const QString& relative, const QString& revision) {
	const QString moduleName = QFileInfo(relative).completeBaseName();
	const auto resolved = ResolveInstance(workspaces, extras, {workspace.tag, moduleName, revision});
	QJsonObject obj;
	obj["tag"] = workspace.tag;
	obj["module"] = moduleName;
	obj["relative_file"] = relative;
	const QString displayRevision = revision.isEmpty() ? (workspace.depot.enabled && !workspace.depot.manifest.isEmpty() ? workspace.depot.manifest : QStringLiteral("Current")) : revision;
	obj["revision"] = displayRevision;
	obj["is_current"] = revision.isEmpty();
	if (!resolved) {
		obj["exists"] = false;
		obj["has_database"] = false;
		obj["state"] = "No binary";
		return obj;
	}
	const QString bin = resolved->binary;
	const QString db = bin + ".i64";
	const QString input = DatabaseInput(bin);
	const bool binExists = QFile::exists(bin);
	const bool hasDb = QFile::exists(db);
	const bool liveExists = resolved->hasSource && !resolved->sourceBinary.isEmpty() && QFile::exists(resolved->sourceBinary);
	const bool i64Stale = hasDb && binExists && QFileInfo(db).lastModified() < QFileInfo(bin).lastModified();
	const bool srcDiff = resolved->compareSource && liveExists && binExists && Revisions::FileSha256(bin) != Revisions::FileSha256(resolved->sourceBinary);

	QString state = "Ready";
	if (!binExists) {
		state = "No binary";
	} else if (srcDiff) {
		state = "Update available";
	} else if (!hasDb) {
		state = "Not analyzed";
	} else if (i64Stale) {
		state = "Re-analyze";
	}

	obj["binary_path"] = CanonicalNativePath(bin);
	obj["database_path"] = CanonicalNativePath(input);
	obj["exists"] = QFile::exists(input);
	obj["binary_exists"] = binExists;
	obj["has_database"] = hasDb;
	obj["state"] = state;
	if (binExists) {
		obj["size"] = QFileInfo(bin).size();
		obj["sha256"] = Revisions::FileSha256(bin);
		const Revisions::PeMetadata pe = Revisions::ReadPeMetadata(bin);
		if (!pe.fileVersion.isEmpty()) {
			obj["file_version"] = pe.fileVersion;
		}
		if (!pe.peTimestamp.isEmpty()) {
			obj["pe_timestamp"] = pe.peTimestamp;
		}
	}
	if (resolved->hasSource) {
		obj["source_diff"] = srcDiff;
	}
	return obj;
}

QJsonObject WorkbenchMcpServer::DescribeExtraLib(const ExtraLib& extra) {
	const QString moduleName = QFileInfo(extra.path).completeBaseName();
	const QString bin = extra.path;
	const QString db = bin + ".i64";
	const QString input = DatabaseInput(bin);
	const bool binExists = QFile::exists(bin);
	const bool hasDb = QFile::exists(db);
	const bool i64Stale = hasDb && binExists && QFileInfo(db).lastModified() < QFileInfo(bin).lastModified();

	QString state = "Ready";
	if (!binExists) {
		state = "No binary";
	} else if (!hasDb) {
		state = "Not analyzed";
	} else if (i64Stale) {
		state = "Re-analyze";
	}

	QJsonObject obj{
		{"tag", extra.tag},
		{"module", moduleName},
		{"revision", "Current"},
		{"is_current", true},
		{"binary_path", CanonicalNativePath(bin)},
		{"database_path", CanonicalNativePath(input)},
		{"exists", QFile::exists(input)},
		{"binary_exists", binExists},
		{"has_database", hasDb},
		{"state", state},
	};
	if (binExists) {
		obj["size"] = QFileInfo(bin).size();
		obj["sha256"] = Revisions::FileSha256(bin);
		const Revisions::PeMetadata pe = Revisions::ReadPeMetadata(bin);
		if (!pe.fileVersion.isEmpty()) {
			obj["file_version"] = pe.fileVersion;
		}
		if (!pe.peTimestamp.isEmpty()) {
			obj["pe_timestamp"] = pe.peTimestamp;
		}
	}
	return obj;
}

QJsonObject WorkbenchMcpServer::ToolListWorkspaces() {
	const ConfigView cfg = _manager->View();
	const QVector<Workspace> allWs = AllWorkspaces(cfg);
	QJsonArray workspaces;
	for (const Workspace& ws : allWs) {
		const QStringList stored = _manager->StoredVersions(ws.tag);
		QJsonArray modules;
		int updatesAvailable = 0;
		for (const QString& rel : ws.files) {
			modules.append(QFileInfo(rel).completeBaseName());
			if (!ws.depot.enabled) {
				const QString local = QDir(ws.output).filePath(rel);
				const QString src = QDir(ws.source).filePath(rel);
				if (QFile::exists(local) && QFile::exists(src) && Revisions::FileSha256(local) != Revisions::FileSha256(src)) {
					++updatesAvailable;
				}
			}
		}
		QJsonObject entry{
			{"tag", ws.tag},
			{"type", ws.depot.enabled ? "steam" : "folder"},
			{"output", CanonicalNativePath(ws.output)},
			{"current_revision", ws.depot.enabled ? (ws.depot.manifest.isEmpty() ? QStringLiteral("none") : ws.depot.manifest) : QStringLiteral("Current")},
			{"current_label", Revisions::PrettyLabel(ws, {})},
			{"stored_revision_count", stored.size()},
			{"module_count", ws.files.size()},
			{"modules", modules},
		};
		if (!ws.depot.enabled) {
			entry["source"] = CanonicalNativePath(ws.source);
			entry["updates_available"] = updatesAvailable;
		} else {
			entry["app_id"] = ws.depot.appId;
			entry["depot_id"] = DepotLayoutFor(ws.depot).depotId;
			if (!ws.depot.os.isEmpty()) {
				entry["os"] = ws.depot.os;
			}
		}
		workspaces.append(entry);
	}

	QHash<QString, QJsonArray> extrasByTag;
	for (const ExtraLib& extra : cfg.extraLibs) {
		extrasByTag[extra.tag].append(QFileInfo(extra.path).completeBaseName());
	}
	for (auto it = extrasByTag.cbegin(); it != extrasByTag.cend(); ++it) {
		workspaces.append(QJsonObject{
			{"tag", it.key()},
			{"type", "extra"},
			{"current_revision", "Current"},
			{"stored_revision_count", 0},
			{"module_count", it.value().size()},
			{"modules", it.value()},
		});
	}

	return QJsonObject{
		{"config_path", CanonicalNativePath(cfg.configPath)},
		{"workspaces", workspaces},
	};
}

QJsonObject WorkbenchMcpServer::ToolListRevisions(const QJsonObject& args, QString* error) {
	const QString tag = args.value("tag").toString().trimmed();
	if (tag.isEmpty()) {
		*error = "Missing required argument: tag";
		return {};
	}
	const ConfigView cfg = _manager->View();
	const QVector<Workspace> allWs = AllWorkspaces(cfg);
	const Workspace* ws = FindWorkspace(allWs, tag);
	if (!ws) {
		*error = QString("Workspace '%1' not found. Call list_workspaces to see configured tags.").arg(tag);
		return {};
	}

	auto describeRev = [&](const QString& revKey) {
		const QString revRoot = Revisions::RootPath(*ws, revKey);
		const Revisions::RevisionMeta meta = Revisions::LoadMeta(revRoot);
		QJsonArray modules;
		QJsonArray changedModules;
		int present = 0;
		int analyzed = 0;
		for (const QString& rel : ws->files) {
			const QJsonObject mod = DescribeModule(allWs, cfg.extraLibs, *ws, rel, revKey);
			if (mod.value("binary_exists").toBool()) {
				++present;
			}
			if (mod.value("has_database").toBool()) {
				++analyzed;
			}
			const bool changed = meta.files.value(rel).changed;
			if (changed) {
				changedModules.append(mod.value("module"));
			}
			QJsonObject compact{
				{"module", mod.value("module")},
				{"exists", mod.value("exists")},
				{"has_database", mod.value("has_database")},
				{"state", mod.value("state")},
				{"database_path", mod.value("database_path")},
				{"changed_from_prev", changed},
			};
			if (mod.contains("size")) {
				compact["size"] = mod.value("size");
			}
			if (mod.contains("sha256")) {
				compact["sha256"] = mod.value("sha256");
			}
			if (mod.contains("file_version")) {
				compact["file_version"] = mod.value("file_version");
			}
			if (mod.contains("pe_timestamp")) {
				compact["pe_timestamp"] = mod.value("pe_timestamp");
			}
			modules.append(compact);
		}
		const QString revId = revKey.isEmpty() ? (ws->depot.enabled && !ws->depot.manifest.isEmpty() ? ws->depot.manifest : QStringLiteral("Current")) : revKey;
		QJsonObject rec{
			{"revision", revId},
			{"is_current", revKey.isEmpty()},
			{"label", Revisions::PrettyLabel(*ws, revKey)},
			{"modules_present", present},
			{"modules_analyzed", analyzed},
			{"modules_total", ws->files.size()},
			{"changed_modules", changedModules},
			{"modules", modules},
		};
		if (!meta.label.isEmpty()) {
			rec["custom_label"] = meta.label;
		}
		if (!meta.notes.isEmpty()) {
			rec["notes"] = meta.notes;
		}
		if (!meta.createdAt.isEmpty()) {
			rec["created_at"] = meta.createdAt;
		}
		return rec;
	};

	QJsonArray revisions;
	if (!ws->depot.enabled || !ws->depot.manifest.isEmpty()) {
		revisions.append(describeRev({}));
	}
	for (const QString& rev : _manager->StoredVersions(ws->tag)) {
		revisions.append(describeRev(rev));
	}
	return QJsonObject{
		{"tag", ws->tag},
		{"type", ws->depot.enabled ? "steam" : "folder"},
		{"current", ws->depot.enabled ? ws->depot.manifest : QStringLiteral("Current")},
		{"revisions", revisions},
	};
}

QJsonObject WorkbenchMcpServer::ToolListLibraries(const QJsonObject& args, QString* error) {
	const QString tagFilter = args.value("tag").toString().trimmed();
	const QString revArg = args.value("revision").toString().trimmed();
	const QString moduleFilter = args.value("module").toString().trimmed();

	if (!revArg.isEmpty() && tagFilter.isEmpty()) {
		*error = "Specify 'tag' when requesting a specific 'revision'.";
		return {};
	}

	const ConfigView cfg = _manager->View();
	const QVector<Workspace> allWs = AllWorkspaces(cfg);
	QJsonArray libraries;
	if (!tagFilter.isEmpty()) {
		if (const Workspace* ws = FindWorkspace(allWs, tagFilter)) {
			QString revErr;
			const QString revKey = NormalizeRevision(*ws, revArg, &revErr);
			if (!revErr.isEmpty()) {
				*error = revErr;
				return {};
			}
			for (const QString& rel : ws->files) {
				const QString name = QFileInfo(rel).completeBaseName();
				if (!moduleFilter.isEmpty() && !name.contains(moduleFilter, Qt::CaseInsensitive)) {
					continue;
				}
				libraries.append(DescribeModule(allWs, cfg.extraLibs, *ws, rel, revKey));
			}
		} else {
			bool matchedExtra = false;
			for (const ExtraLib& extra : cfg.extraLibs) {
				if (extra.tag.compare(tagFilter, Qt::CaseInsensitive) != 0) {
					continue;
				}
				matchedExtra = true;
				if (!revArg.isEmpty() && revArg.compare("current", Qt::CaseInsensitive) != 0) {
					*error = QString("Extra library tag '%1' has no historical revisions.").arg(tagFilter);
					return {};
				}
				const QString name = QFileInfo(extra.path).completeBaseName();
				if (!moduleFilter.isEmpty() && !name.contains(moduleFilter, Qt::CaseInsensitive)) {
					continue;
				}
				libraries.append(DescribeExtraLib(extra));
			}
			if (!matchedExtra) {
				*error = QString("Tag '%1' not found. Call list_workspaces to see configured tags.").arg(tagFilter);
				return {};
			}
		}
	} else {
		for (const Workspace& ws : allWs) {
			for (const QString& rel : ws.files) {
				const QString name = QFileInfo(rel).completeBaseName();
				if (!moduleFilter.isEmpty() && !name.contains(moduleFilter, Qt::CaseInsensitive)) {
					continue;
				}
				libraries.append(DescribeModule(allWs, cfg.extraLibs, ws, rel, {}));
			}
		}
		for (const ExtraLib& extra : cfg.extraLibs) {
			const QString name = QFileInfo(extra.path).completeBaseName();
			if (!moduleFilter.isEmpty() && !name.contains(moduleFilter, Qt::CaseInsensitive)) {
				continue;
			}
			libraries.append(DescribeExtraLib(extra));
		}
	}

	return QJsonObject{
		{"count", libraries.size()},
		{"libraries", libraries},
	};
}

QJsonObject WorkbenchMcpServer::ToolFindLibrary(const QJsonObject& args, QString* error) {
	const QString query = args.value("query").toString().trimmed();
	if (query.isEmpty()) {
		*error = "Missing required argument: query";
		return {};
	}
	const ConfigView cfg = _manager->View();
	const QVector<Workspace> allWs = AllWorkspaces(cfg);
	QJsonArray matches;
	for (const Workspace& ws : allWs) {
		const int revCount = _manager->StoredVersions(ws.tag).size();
		for (const QString& rel : ws.files) {
			const QString name = QFileInfo(rel).completeBaseName();
			if (name.contains(query, Qt::CaseInsensitive) || rel.contains(query, Qt::CaseInsensitive) || ws.tag.contains(query, Qt::CaseInsensitive)) {
				QJsonObject mod = DescribeModule(allWs, cfg.extraLibs, ws, rel, {});
				mod["stored_revision_count"] = revCount;
				matches.append(mod);
			}
		}
	}
	for (const ExtraLib& extra : cfg.extraLibs) {
		const QString name = QFileInfo(extra.path).completeBaseName();
		if (name.contains(query, Qt::CaseInsensitive) || extra.path.contains(query, Qt::CaseInsensitive) || extra.tag.contains(query, Qt::CaseInsensitive)) {
			QJsonObject mod = DescribeExtraLib(extra);
			mod["stored_revision_count"] = 0;
			matches.append(mod);
		}
	}
	return QJsonObject{
		{"query", query},
		{"count", matches.size()},
		{"matches", matches},
	};
}

QJsonObject WorkbenchMcpServer::ToolDiffRevisions(const QJsonObject& args, QString* error) {
	const QString tag = args.value("tag").toString().trimmed();
	const QString revAArg = args.value("rev_a").toString().trimmed();
	const QString revBArg = args.value("rev_b").toString().trimmed();
	if (tag.isEmpty() || revAArg.isEmpty()) {
		*error = "Missing required arguments: tag and rev_a";
		return {};
	}
	const ConfigView cfg = _manager->View();
	const QVector<Workspace> allWs = AllWorkspaces(cfg);
	const Workspace* ws = FindWorkspace(allWs, tag);
	if (!ws) {
		*error = QString("Workspace '%1' not found. Call list_workspaces to see configured tags.").arg(tag);
		return {};
	}
	QString errA;
	const QString revAKey = NormalizeRevision(*ws, revAArg, &errA);
	if (!errA.isEmpty()) {
		*error = errA;
		return {};
	}
	QString errB;
	const QString revBKey = NormalizeRevision(*ws, revBArg, &errB);
	if (!errB.isEmpty()) {
		*error = errB;
		return {};
	}

	int changed = 0;
	int unchanged = 0;
	int added = 0;
	int removed = 0;
	int missing = 0;
	QJsonArray modules;

	for (const QString& rel : ws->files) {
		const QJsonObject a = DescribeModule(allWs, cfg.extraLibs, *ws, rel, revAKey);
		const QJsonObject b = DescribeModule(allWs, cfg.extraLibs, *ws, rel, revBKey);
		const bool aExists = a.value("binary_exists").toBool();
		const bool bExists = b.value("binary_exists").toBool();

		QString status;
		if (!aExists && !bExists) {
			status = "missing";
			++missing;
		} else if (!aExists && bExists) {
			status = "added";
			++added;
		} else if (aExists && !bExists) {
			status = "removed";
			++removed;
		} else if (a.value("sha256").toString() == b.value("sha256").toString()) {
			status = "unchanged";
			++unchanged;
		} else {
			status = "changed";
			++changed;
		}

		QJsonObject diff{
			{"module", a.value("module")},
			{"relative_file", rel},
			{"status", status},
			{"a", a},
			{"b", b},
		};
		if (aExists && bExists) {
			diff["size_delta"] = b.value("size").toInteger() - a.value("size").toInteger();
		}
		modules.append(diff);
	}

	const QString displayA = revAKey.isEmpty() ? (ws->depot.enabled && !ws->depot.manifest.isEmpty() ? ws->depot.manifest : QStringLiteral("Current")) : revAKey;
	const QString displayB = revBKey.isEmpty() ? (ws->depot.enabled && !ws->depot.manifest.isEmpty() ? ws->depot.manifest : QStringLiteral("Current")) : revBKey;

	return QJsonObject{
		{"tag", ws->tag},
		{"rev_a", displayA},
		{"rev_a_label", Revisions::PrettyLabel(*ws, revAKey)},
		{"rev_b", displayB},
		{"rev_b_label", Revisions::PrettyLabel(*ws, revBKey)},
		{"summary", QJsonObject{{"changed", changed}, {"unchanged", unchanged}, {"added", added}, {"removed", removed}, {"missing", missing}}},
		{"modules", modules},
	};
}

QJsonObject WorkbenchMcpServer::ToolLabelRevision(const QJsonObject& args, QString* error) {
	const QString tag = args.value("tag").toString().trimmed();
	const QString revArg = args.value("revision").toString().trimmed();
	const QString label = args.value("label").toString();
	const QString notes = args.value("notes").toString();
	if (tag.isEmpty()) {
		*error = "Missing required argument: tag";
		return {};
	}
	const QJsonObject res = _manager->LabelRevisionSync(tag, revArg, label, notes);
	if (!res.value("ok").toBool()) {
		*error = res.value("error").toString("label_revision failed");
		return {};
	}
	return res;
}

QJsonObject WorkbenchMcpServer::ToolSnapshotUpdate(const QJsonObject& args, QString* error) {
	const QString tag = args.value("tag").toString().trimmed();
	const QString label = args.value("label").toString();
	const bool analyzeChanged = args.value("analyze_changed").toBool(false);
	if (tag.isEmpty()) {
		*error = "Missing required argument: tag";
		return {};
	}
	const QJsonObject res = _manager->SnapshotWorkspaceSync(tag, label, analyzeChanged);
	if (!res.value("ok").toBool()) {
		*error = res.value("error").toString("snapshot_update failed");
		return {};
	}
	return res;
}

QJsonObject WorkbenchMcpServer::ToolAnalyzeLibrary(const QJsonObject& args, QString* error) {
	const QString tag = args.value("tag").toString().trimmed();
	const QString module = args.value("module").toString().trimmed();
	const QString revArg = args.value("revision").toString().trimmed();
	const bool force = args.value("force").toBool(false);
	if (tag.isEmpty() || module.isEmpty()) {
		*error = "Missing required arguments: tag and module";
		return {};
	}
	const ConfigView cfg = _manager->View();
	const QVector<Workspace> allWs = AllWorkspaces(cfg);
	const Workspace* ws = FindWorkspace(allWs, tag);
	QString revKey;
	if (ws) {
		QString revErr;
		revKey = NormalizeRevision(*ws, revArg, &revErr);
		if (!revErr.isEmpty()) {
			*error = revErr;
			return {};
		}
	}
	const Target target{ws ? ws->tag : tag, module, revKey};
	if (!ResolveInstance(allWs, cfg.extraLibs, target)) {
		*error = QString("Library '%1' not found under tag '%2'.").arg(module, tag);
		return {};
	}
	_manager->Analyze({target}, force);
	return QJsonObject{
		{"ok", true},
		{"queued", true},
		{"tag", target.tag},
		{"module", target.name},
		{"revision", revKey.isEmpty() ? QStringLiteral("Current") : revKey},
		{"force", force},
	};
}

QJsonObject WorkbenchMcpServer::ToolWorkbenchStatus() {
	QJsonObject status = _manager->LiveStatusSnapshot();
	status["endpoint"] = EndpointUrl();
	return status;
}

QJsonObject WorkbenchMcpServer::ToolCatalog() {
	QJsonArray tools;
	tools.append(MakeToolDef(
		"list_workspaces",
		"List all configured IDA Workbench workspaces (folder workspaces, Steam depots, and single libraries), their current revisions, and whether live source updates are available.",
		{}));
	tools.append(MakeToolDef(
		"list_revisions",
		"List the full revision/manifest history of a workspace, newest first, including custom labels, notes, PE metadata, changed modules, and analysis status.",
		{{"tag", JsonSchemaProp("string", "Workspace tag name (from list_workspaces).")}},
		{"tag"}));
	tools.append(MakeToolDef(
		"list_libraries",
		"List managed libraries and their exact database_path (.i64 if analyzed, otherwise binary) to pass to ida94.open_database. Optionally filter by tag, revision, or module substring.",
		{{"tag", JsonSchemaProp("string", "Optional workspace or extra-library tag.")},
		 {"revision", JsonSchemaProp("string", "Optional revision/manifest ID (defaults to Current). Requires 'tag'.")},
		 {"module", JsonSchemaProp("string", "Optional case-insensitive module name substring filter.")}}));
	tools.append(MakeToolDef(
		"find_library",
		"Search across all workspaces for a library by module name, relative path, or tag. Use this first when the user asks to analyze a DLL/EXE/SO so you open the Workbench-managed .i64 instead of its original source directory.",
		{{"query", JsonSchemaProp("string", "Module name, filename, or workspace tag substring (e.g. 'client' or 'server.dll').")}},
		{"query"}));
	tools.append(MakeToolDef(
		"diff_revisions",
		"Compare two revisions of a workspace by SHA-256, size, and PE metadata, returning which modules changed and the exact pair of database_path values ready to open side-by-side in ida94.",
		{{"tag", JsonSchemaProp("string", "Workspace tag name.")},
		 {"rev_a", JsonSchemaProp("string", "Base/older revision ID (or 'Current').")},
		 {"rev_b", JsonSchemaProp("string", "Target/newer revision ID (defaults to 'Current').")}},
		{"tag", "rev_a"}));
	tools.append(MakeToolDef(
		"label_revision",
		"Attach a human-friendly label and optional notes to a revision (or Current) in revision.json, e.g. 'v2.4.0' or 'Pre-update baseline'.",
		{{"tag", JsonSchemaProp("string", "Workspace tag name.")},
		 {"revision", JsonSchemaProp("string", "Revision/manifest ID, or 'Current' (default).")},
		 {"label", JsonSchemaProp("string", "Short human-readable label (empty string clears it).")},
		 {"notes", JsonSchemaProp("string", "Optional longer notes about this build.")}},
		{"tag", "label"}));
	tools.append(MakeToolDef(
		"snapshot_update",
		"Pull all changed binaries from a folder workspace's live source into Current, archiving the previous complete snapshot with hardlinked unchanged binaries and revision.json metadata.",
		{{"tag", JsonSchemaProp("string", "Folder workspace tag name.")},
		 {"label", JsonSchemaProp("string", "Optional label to assign to the newly captured Current build.")},
		 {"analyze_changed", JsonSchemaProp("boolean", "If true, immediately queue headless idat analysis for newly updated binaries lacking a .i64.")}},
		{"tag"}));
	tools.append(MakeToolDef(
		"analyze_library",
		"Queue headless IDA (idat) analysis for a library in Current or any historical revision.",
		{{"tag", JsonSchemaProp("string", "Workspace or extra-library tag.")},
		 {"module", JsonSchemaProp("string", "Module name (file stem, e.g. 'client').")},
		 {"revision", JsonSchemaProp("string", "Optional revision/manifest ID (defaults to Current).")},
		 {"force", JsonSchemaProp("boolean", "Overwrite an existing .i64 if true (default false).")}},
		{"tag", "module"}));
	tools.append(MakeToolDef(
		"workbench_status",
		"Inspect live IDA Workbench state: open IDA Nexus sessions, active analyses, and active depot downloads.",
		{}));
	return QJsonObject{{"tools", tools}};
}

QJsonObject WorkbenchMcpServer::MakeToolResult(const QJsonObject& payload, bool isError) {
	const QString text = isError ? payload.value("error").toString() : QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Indented));
	QJsonObject result{
		{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}},
		{"isError", isError},
	};
	if (!isError) {
		result["structuredContent"] = payload;
	}
	return result;
}

QJsonObject WorkbenchMcpServer::MakeError(const QJsonValue& id, int code, const QString& message) {
	return QJsonObject{
		{"jsonrpc", "2.0"},
		{"id", id},
		{"error", QJsonObject{{"code", code}, {"message", message}}},
	};
}

std::optional<QJsonObject> WorkbenchMcpServer::HandleMessage(const QJsonObject& message, QString* newSessionId) {
	const QString method = message.value("method").toString();
	const bool hasId = message.contains("id");
	const QJsonValue id = message.value("id");

	if (!hasId) {
		return std::nullopt; // JSON-RPC notification (e.g. notifications/initialized)
	}

	if (method == "initialize") {
		const QString requestedVersion = message.value("params").toObject().value("protocolVersion").toString();
		const QString protocolVersion = requestedVersion.isEmpty() ? QStringLiteral("2025-03-26") : requestedVersion;
		const QString version = QCoreApplication::applicationVersion().isEmpty() ? QStringLiteral("2.0.0") : QCoreApplication::applicationVersion();
		const QString sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
		_sessions.insert(sessionId);
		if (newSessionId) {
			*newSessionId = sessionId;
		}
		const QString instructions = QStringLiteral(
			"Built-in catalog, revision registry, and orchestrator for IDA Workbench. ALWAYS query ida-workbench first "
			"(find_library, list_workspaces, list_libraries, list_revisions, diff_revisions) to locate "
			"managed binaries, pre-analyzed .i64 databases, and historical revisions. "
			"NEVER open binaries directly from their original source directory with ida94 when a "
			"Workbench-managed copy exists; always pass the exact database_path returned by "
			"ida-workbench to ida94.open_database. Use snapshot_update to capture updated binaries from "
			"a workspace's source directory, analyze_library to build missing .i64 files (including on "
			"older revisions), and label_revision to tag builds.");
		return QJsonObject{
			{"jsonrpc", "2.0"},
			{"id", id},
			{"result", QJsonObject{
						   {"protocolVersion", protocolVersion},
						   {"capabilities", QJsonObject{{"tools", QJsonObject{}}}},
						   {"serverInfo", QJsonObject{{"name", SERVER_NAME}, {"version", version}}},
						   {"instructions", instructions},
					   }},
		};
	}

	if (method == "ping") {
		return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"result", QJsonObject{}}};
	}

	if (method == "tools/list") {
		return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"result", ToolCatalog()}};
	}

	if (method == "tools/call") {
		if (!_manager) {
			return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"result", MakeToolResult(QJsonObject{{"error", "Workbench manager is unavailable"}}, true)}};
		}
		const QJsonObject params = message.value("params").toObject();
		const QString toolName = params.value("name").toString();
		const QJsonObject args = params.value("arguments").toObject();

		QString toolError;
		QJsonObject payload;
		if (toolName == "list_workspaces") {
			payload = ToolListWorkspaces();
		} else if (toolName == "list_revisions") {
			payload = ToolListRevisions(args, &toolError);
		} else if (toolName == "list_libraries") {
			payload = ToolListLibraries(args, &toolError);
		} else if (toolName == "find_library") {
			payload = ToolFindLibrary(args, &toolError);
		} else if (toolName == "diff_revisions") {
			payload = ToolDiffRevisions(args, &toolError);
		} else if (toolName == "label_revision") {
			payload = ToolLabelRevision(args, &toolError);
		} else if (toolName == "snapshot_update") {
			payload = ToolSnapshotUpdate(args, &toolError);
		} else if (toolName == "analyze_library") {
			payload = ToolAnalyzeLibrary(args, &toolError);
		} else if (toolName == "workbench_status") {
			payload = ToolWorkbenchStatus();
		} else {
			return MakeError(id, -32601, "Unknown tool: " + toolName);
		}

		if (!toolError.isEmpty()) {
			return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"result", MakeToolResult(QJsonObject{{"error", toolError}}, true)}};
		}
		return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"result", MakeToolResult(payload, false)}};
	}

	return MakeError(id, -32601, "Unsupported method: " + method);
}
