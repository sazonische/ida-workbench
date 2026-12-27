#include "manager.h"
#include "mcp_client.h"
#include "revisions.h"
#include "workbench_mcp.h"
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QtEndian>
#include <cstdio>

namespace {

	bool Check(bool ok, const char* message) {
		if (!ok) {
			std::fprintf(stderr, "FAIL: %s\n", message);
		}
		return ok;
	}

	void WriteFile(const QString& path, const QByteArray& data) {
		QDir().mkpath(QFileInfo(path).absolutePath());
		QFile f(path);
		if (f.open(QIODevice::WriteOnly)) {
			f.write(data);
		}
	}

	QByteArray MakePeStub(quint32 timestamp, const QByteArray& payload) {
		QByteArray buf(128, '\0');
		buf[0] = 'M';
		buf[1] = 'Z';
		qToLittleEndian<quint32>(64, reinterpret_cast<uchar*>(buf.data() + 60));
		buf[64] = 'P';
		buf[65] = 'E';
		buf[66] = '\0';
		buf[67] = '\0';
		qToLittleEndian<quint32>(timestamp, reinterpret_cast<uchar*>(buf.data() + 64 + 8));
		buf += payload;
		return buf;
	}

	struct HttpResp {
		int status = 0;
		QNetworkReply::NetworkError netErr = QNetworkReply::NoError;
		QByteArray body;
		QString sessionId;
	};

	HttpResp SendHttp(QNetworkAccessManager& net, const QString& method, const QString& url, const QByteArray& body = {}, const QString& sessionId = {}, const QString& origin = {}) {
		QNetworkRequest req{QUrl(url)};
		req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
		req.setRawHeader("Accept", "application/json");
		if (!sessionId.isEmpty()) {
			req.setRawHeader("Mcp-Session-Id", sessionId.toUtf8());
		}
		if (!origin.isEmpty()) {
			req.setRawHeader("Origin", origin.toUtf8());
		}
		QNetworkReply* reply = nullptr;
		if (method == "POST") {
			reply = net.post(req, body);
		} else if (method == "GET") {
			reply = net.get(req);
		} else if (method == "DELETE") {
			reply = net.deleteResource(req);
		}
		QEventLoop loop;
		QTimer timer;
		timer.setSingleShot(true);
		QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
		QObject::connect(&timer, &QTimer::timeout, reply, &QNetworkReply::abort);
		timer.start(5000);
		loop.exec();

		HttpResp out;
		out.netErr = reply->error();
		out.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
		out.body = reply->readAll();
		out.sessionId = QString::fromLatin1(reply->rawHeader("Mcp-Session-Id"));
		reply->deleteLater();
		return out;
	}

	QJsonObject PostRpc(QNetworkAccessManager& net, const QString& url, const QJsonObject& payload, const QString& sessionId = {}, HttpResp* rawOut = nullptr) {
		const HttpResp r = SendHttp(net, "POST", url, QJsonDocument(payload).toJson(QJsonDocument::Compact), sessionId);
		if (rawOut) {
			*rawOut = r;
		}
		return QJsonDocument::fromJson(r.body).object();
	}

	QJsonObject CallToolHttp(QNetworkAccessManager& net, const QString& url, int id, const QString& name, const QJsonObject& args = {}, const QString& sessionId = {}) {
		const QJsonObject rpc = PostRpc(net, url, {
			{"jsonrpc", "2.0"},
			{"id", id},
			{"method", "tools/call"},
			{"params", QJsonObject{{"name", name}, {"arguments", args}}},
		}, sessionId);
		return rpc.value("result").toObject();
	}

} // namespace

int main(int argc, char** argv) {
	QCoreApplication app(argc, argv);
	app.setApplicationVersion("2.0.0");

	QTemporaryDir tmp;
	if (!Check(tmp.isValid(), "temporary directory created")) {
		return 1;
	}

	const QString srcRoot = tmp.filePath("game-src");
	const QString outRoot = tmp.filePath("game-out");
	const QString oldRev = "2026-12-20_10-00-00-000";
	const QByteArray clientV1 = MakePeStub(1700000000, "client-v1");
	const QByteArray clientV2 = MakePeStub(1700100000, "client-v2-larger");
	const QByteArray clientV3 = MakePeStub(1700200000, "client-v3-live-update");
	const QByteArray engineV1 = MakePeStub(1700000000, "engine-v1");

	WriteFile(srcRoot + "/bin/client.dll", clientV3);
	WriteFile(srcRoot + "/bin/engine.dll", engineV1);
	WriteFile(outRoot + "/bin/client.dll", clientV2);
	WriteFile(outRoot + "/bin/client.dll.i64", "i64-v2");
	WriteFile(outRoot + "/bin/engine.dll", engineV1);
	WriteFile(outRoot + "/bin/engine.dll.i64", "i64-engine");
	WriteFile(outRoot + "/revisions/" + oldRev + "/bin/client.dll", clientV1);
	WriteFile(outRoot + "/revisions/" + oldRev + "/bin/client.dll.i64", "i64-v1");
	WriteFile(outRoot + "/revisions/" + oldRev + "/bin/engine.dll", engineV1);

	const QString steamRoot = tmp.filePath("cs2-depot");
	WriteFile(steamRoot + "/200002/csgo/bin/client.dll", clientV2);
	WriteFile(steamRoot + "/200002/csgo/bin/client.dll.i64", "steam-i64");
	WriteFile(steamRoot + "/200002/csgo/steam.inf", "PatchVersion=1.40.2\nServerVersion=2000\n");
	WriteFile(steamRoot + "/200001/csgo/bin/client.dll", clientV1);
	WriteFile(steamRoot + "/200001/csgo/steam.inf", "PatchVersion=1.40.1\nServerVersion=1999\n");

	const QString extraBin = tmp.filePath("standalone/helper.dll");
	WriteFile(extraBin, engineV1);

	const QString configPath = tmp.filePath("config.json");
	QJsonObject cfg{
		{"schemaVersion", 2},
		{"logDir", tmp.filePath("logs")},
		{"workbenchMcp", QJsonObject{{"enabled", true}, {"port", 0}}}, // ephemeral free port for tests
		{"workspaces", QJsonArray{QJsonObject{
						   {"tag", "mygame"},
						   {"source", srcRoot},
						   {"output", outRoot},
						   {"files", QJsonArray{"bin/client.dll", "bin/engine.dll"}},
						   {"color", "#BFE3FF"},
					   }}},
		{"steamWorkspaces", QJsonArray{QJsonObject{
								{"tag", "cs2-win"},
								{"dir", steamRoot},
								{"appId", 730},
								{"os", "windows"},
								{"current", "200002"},
								{"files", QJsonArray{"csgo/bin/client.dll"}},
								{"color", "#D3E3FD"},
							}}},
		{"extraLibs", QJsonArray{QJsonObject{
						  {"tag", "tools"},
						  {"path", extraBin},
						  {"color", "#EADDFF"},
					  }}},
	};
	WriteFile(configPath, QJsonDocument(cfg).toJson(QJsonDocument::Indented));

	Manager manager;
	QString loadErr;
	if (!Check(manager.LoadConfig(configPath, &loadErr), qPrintable(loadErr))) {
		return 1;
	}
	if (!Check(manager.View().workbenchMcp.enabled, "built-in Workbench MCP is enabled by default")) {
		return 1;
	}
	manager.SyncWorkbenchMcp();
	if (!Check(manager.WorkbenchMcpRunning() && manager.WorkbenchMcpListeningPort() > 0, "built-in HTTP MCP server starts listening on localhost")) {
		return 1;
	}

	const QString url = manager.WorkbenchMcpEndpoint();
	QNetworkAccessManager net;

	// 1. Initialize over Streamable HTTP + Mcp-Session-Id
	HttpResp initRaw;
	const QJsonObject initReply = PostRpc(net, url, {
		{"jsonrpc", "2.0"},
		{"id", 1},
		{"method", "initialize"},
		{"params", QJsonObject{{"protocolVersion", "2025-03-26"}}},
	}, {}, &initRaw);
	if (!Check(initRaw.status == 200 && !initRaw.sessionId.isEmpty(), "HTTP POST /mcp initialize returns 200 and Mcp-Session-Id")) {
		return 1;
	}
	const QJsonObject initResult = initReply.value("result").toObject();
	if (!Check(initResult.value("serverInfo").toObject().value("name").toString() == "ida-workbench", "serverInfo name is ida-workbench")) {
		return 1;
	}
	if (!Check(initResult.value("instructions").toString().contains("ida94"), "initialize instructions reference ida94")) {
		return 1;
	}

	// 2. Notification returns 202 Accepted
	HttpResp notifRaw;
	PostRpc(net, url, {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}, initRaw.sessionId, &notifRaw);
	if (!Check(notifRaw.status == 202, "notifications return 202 Accepted per Streamable HTTP spec")) {
		return 1;
	}

	// 3. GET /mcp returns 405, non-localhost Origin returns 403
	const HttpResp getResp = SendHttp(net, "GET", url, {}, initRaw.sessionId);
	if (!Check(getResp.status == 405, "GET /mcp returns 405 Method Not Allowed")) {
		return 1;
	}
	const HttpResp evilOrigin = SendHttp(net, "POST", url, "{}", initRaw.sessionId, "https://evil.example.com");
	if (!Check(evilOrigin.status == 403, "non-localhost Origin rejected with 403")) {
		return 1;
	}

	// 4. tools/list returns all 9 tools
	const QJsonObject listTools = PostRpc(net, url, {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}}, initRaw.sessionId);
	if (!Check(listTools.value("result").toObject().value("tools").toArray().size() == 9, "tools/list exposes all 9 tools")) {
		return 1;
	}

	// 5. list_workspaces
	const QJsonObject wsRes = CallToolHttp(net, url, 3, "list_workspaces", {}, initRaw.sessionId).value("structuredContent").toObject();
	const QJsonArray workspaces = wsRes.value("workspaces").toArray();
	if (!Check(workspaces.size() == 3 && workspaces[0].toObject().value("updates_available").toInt() == 1 &&
				   workspaces[1].toObject().value("current_label").toString().contains("1.40.2"),
			   "list_workspaces reports folder updates and Steam PatchVersion")) {
		return 1;
	}

	// 6. label_revision + list_revisions
	const QJsonObject labelRes = CallToolHttp(net, url, 4, "label_revision", {
		{"tag", "mygame"}, {"revision", oldRev}, {"label", "Winter Baseline"}, {"notes", "Pre-patch DLLs"}
	}, initRaw.sessionId).value("structuredContent").toObject();
	if (!Check(labelRes.value("ok").toBool(), "label_revision succeeds over HTTP")) {
		return 1;
	}
	const QJsonObject revRes = CallToolHttp(net, url, 5, "list_revisions", {{"tag", "mygame"}}, initRaw.sessionId).value("structuredContent").toObject();
	const QJsonArray revs = revRes.value("revisions").toArray();
	if (!Check(revs.size() == 2 && revs[1].toObject().value("custom_label").toString() == "Winter Baseline",
			   "list_revisions surfaces custom_label from revision.json")) {
		return 1;
	}

	// 7. find_library
	const QJsonObject findRes = CallToolHttp(net, url, 6, "find_library", {{"query", "client"}}, initRaw.sessionId).value("structuredContent").toObject();
	const QJsonArray matches = findRes.value("matches").toArray();
	if (!Check(matches.size() == 2 && matches[0].toObject().value("database_path").toString().endsWith(".i64") &&
				   !matches[0].toObject().value("pe_timestamp").toString().isEmpty(),
			   "find_library returns .i64 paths and PE timestamps")) {
		return 1;
	}

	// 8. snapshot_update + diff_revisions
	CallToolHttp(net, url, 7, "label_revision", {{"tag", "mygame"}, {"revision", "Current"}, {"label", "Before v3"}}, initRaw.sessionId);
	const QJsonObject snapRes = CallToolHttp(net, url, 8, "snapshot_update", {
		{"tag", "mygame"}, {"label", "Patch v3"}, {"analyze_changed", false}
	}, initRaw.sessionId).value("structuredContent").toObject();
	const QString archivedV2 = snapRes.value("archived_revision").toString();
	if (!Check(snapRes.value("ok").toBool() && snapRes.value("updated").toBool() && !archivedV2.isEmpty(),
			   "snapshot_update archives complete snapshot over HTTP")) {
		return 1;
	}
	const QJsonObject diffRes = CallToolHttp(net, url, 9, "diff_revisions", {{"tag", "mygame"}, {"rev_a", archivedV2}}, initRaw.sessionId).value("structuredContent").toObject();
	if (!Check(diffRes.value("summary").toObject().value("changed").toInt() == 1 &&
				   diffRes.value("summary").toObject().value("unchanged").toInt() == 1 &&
				   diffRes.value("rev_a_label").toString().contains("Before v3") &&
				   diffRes.value("rev_b_label").toString().contains("Patch v3"),
			   "diff_revisions shows changed/unchanged modules and carried labels")) {
		return 1;
	}

	// 9. workbench_status + DELETE session
	const QJsonObject statusRes = CallToolHttp(net, url, 10, "workbench_status", {}, initRaw.sessionId).value("structuredContent").toObject();
	if (!Check(statusRes.value("ok").toBool() && statusRes.value("endpoint").toString() == url, "workbench_status reports live endpoint")) {
		return 1;
	}
	const HttpResp delResp = SendHttp(net, "DELETE", url, {}, initRaw.sessionId);
	if (!Check(delResp.status == 204, "DELETE /mcp terminates session with 204")) {
		return 1;
	}

	// 10. GUI toggle (SetWorkbenchMcpEnabled false -> stops listening, true -> starts listening again)
	manager.SetWorkbenchMcpEnabled(false);
	if (!Check(!manager.WorkbenchMcpRunning() && !manager.View().workbenchMcp.enabled, "SetWorkbenchMcpEnabled(false) stops HTTP server and persists setting")) {
		return 1;
	}
	const HttpResp refused = SendHttp(net, "POST", url, "{}");
	if (!Check(refused.status == 0 && refused.netErr != QNetworkReply::NoError, "stopped server rejects connections")) {
		return 1;
	}
	manager.SetWorkbenchMcpEnabled(true);
	if (!Check(manager.WorkbenchMcpRunning() && manager.View().workbenchMcp.enabled, "SetWorkbenchMcpEnabled(true) restarts HTTP server")) {
		return 1;
	}

	// 11. Connect configs export clean HTTP URL (zero CLI flags!) for Antigravity, Codex and Claude Code
	const QString sampleUrl = WorkbenchMcpServer::UrlForPort(17337);
	const QString agyCfg = McpClient::AntigravityConfiguration("C:/uvx.exe", "C:\\IDA 9.4", sampleUrl);
	const QString codexCfg = McpClient::CodexConfiguration("C:/uvx.exe", "C:\\IDA 9.4", sampleUrl);
	const QString claudeCfg = McpClient::ClaudeConfiguration("C:/uvx.exe", "C:\\IDA 9.4", sampleUrl);
	const QString rules = McpClient::AgentInstructions();
	if (!Check(agyCfg.contains("\"ida94\"") && agyCfg.contains("--agent=antigravity") && agyCfg.contains(sampleUrl) && !agyCfg.contains("--mcp"),
			   "Antigravity config uses HTTP URL with no CLI flags")) {
		return 1;
	}
	if (!Check(codexCfg.contains("[mcp_servers.ida94]") && codexCfg.contains("[mcp_servers.ida-workbench]") && codexCfg.contains(sampleUrl) && !codexCfg.contains("--mcp"),
			   "Codex config uses HTTP URL with no CLI flags")) {
		return 1;
	}
	if (!Check(claudeCfg.contains("\"ida94\"") && claudeCfg.contains("\"type\": \"http\"") && claudeCfg.contains(sampleUrl) && !claudeCfg.contains("--mcp"),
			   "Claude config uses Streamable HTTP URL with no CLI flags")) {
		return 1;
	}
	if (!Check(rules.contains("ida-workbench") && rules.contains("ida94.open_database") && rules.contains("diff_revisions"),
			   "Agent rules cover both ida-workbench and ida94")) {
		return 1;
	}

	return 0;
}
