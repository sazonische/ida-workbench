#include "revisions.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QtEndian>

#ifdef Q_OS_WIN
	#define NOMINMAX
	#include <windows.h>
#else
	#include <unistd.h>
#endif

namespace Revisions {

	QString RootPath(const Workspace& workspace, const QString& revision) {
		if (workspace.depot.enabled) {
			const QString manifest = revision.isEmpty() ? workspace.depot.manifest : revision;
			return QDir(workspace.output).filePath(manifest.isEmpty() ? ".no-current-manifest" : manifest);
		}
		return revision.isEmpty() ? workspace.output : QDir(workspace.output).filePath("revisions/" + revision);
	}

	QString MetaFilePath(const QString& revisionRoot) {
		return QDir(revisionRoot).filePath("revision.json");
	}

	PeMetadata ReadPeMetadata(const QString& binaryPath) {
		PeMetadata meta;
		QFile file(binaryPath);
		if (!file.open(QIODevice::ReadOnly)) {
			return meta;
		}
		const QByteArray dos = file.read(64);
		if (dos.size() >= 64 && dos[0] == 'M' && dos[1] == 'Z') {
			const quint32 peOffset = qFromLittleEndian<quint32>(reinterpret_cast<const uchar*>(dos.constData() + 60));
			if (peOffset < 1024 * 1024 && file.seek(peOffset)) {
				const QByteArray peHdr = file.read(12);
				if (peHdr.size() == 12 && peHdr[0] == 'P' && peHdr[1] == 'E' && peHdr[2] == '\0' && peHdr[3] == '\0') {
					const quint32 timestamp = qFromLittleEndian<quint32>(reinterpret_cast<const uchar*>(peHdr.constData() + 8));
					if (timestamp > 0) {
						meta.peTimestamp = QDateTime::fromSecsSinceEpoch(timestamp, Qt::UTC).toString(Qt::ISODate);
					}
				}
			}
		}
		file.close();

#ifdef Q_OS_WIN
		const std::wstring wpath = QDir::toNativeSeparators(binaryPath).toStdWString();
		const DWORD verSize = GetFileVersionInfoSizeW(wpath.c_str(), nullptr);
		if (verSize > 0) {
			QByteArray data(static_cast<qsizetype>(verSize), Qt::Uninitialized);
			if (GetFileVersionInfoW(wpath.c_str(), 0, verSize, data.data())) {
				VS_FIXEDFILEINFO* info = nullptr;
				UINT len = 0;
				if (VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) && info) {
					meta.fileVersion = QString("%1.%2.%3.%4")
										   .arg(HIWORD(info->dwFileVersionMS))
										   .arg(LOWORD(info->dwFileVersionMS))
										   .arg(HIWORD(info->dwFileVersionLS))
										   .arg(LOWORD(info->dwFileVersionLS));
				}
			}
		}
#endif
		return meta;
	}

	QString FileSha256(const QString& path) {
		QFile f(path);
		if (!f.open(QIODevice::ReadOnly)) {
			return {};
		}
		QCryptographicHash h(QCryptographicHash::Sha256);
		if (!h.addData(&f)) {
			return {};
		}
		return QString::fromLatin1(h.result().toHex());
	}

	bool CopyFileAtomically(const QString& sourcePath, const QString& destinationPath, QString* error) {
		QFile source(sourcePath);
		if (!source.open(QIODevice::ReadOnly)) {
			if (error) {
				*error = source.errorString();
			}
			return false;
		}
		if (!QDir().mkpath(QFileInfo(destinationPath).absolutePath())) {
			if (error) {
				*error = "cannot create destination directory";
			}
			return false;
		}
		QSaveFile destination(destinationPath);
		destination.setDirectWriteFallback(false);
		if (!destination.open(QIODevice::WriteOnly)) {
			if (error) {
				*error = destination.errorString();
			}
			return false;
		}
		QByteArray block(1024 * 1024, Qt::Uninitialized);
		while (!source.atEnd()) {
			const qint64 count = source.read(block.data(), block.size());
			if (count < 0 || destination.write(block.constData(), count) != count) {
				if (error) {
					*error = count < 0 ? source.errorString() : destination.errorString();
				}
				destination.cancelWriting();
				return false;
			}
		}
		destination.setPermissions(source.permissions());
		if (!destination.commit()) {
			if (error) {
				*error = destination.errorString();
			}
			return false;
		}
		return true;
	}

	bool HardLinkOrCopy(const QString& sourcePath, const QString& destinationPath, QString* error, bool* usedHardLink) {
		if (usedHardLink) {
			*usedHardLink = false;
		}
		if (!QFile::exists(sourcePath)) {
			if (error) {
				*error = "source file does not exist: " + sourcePath;
			}
			return false;
		}
		if (!QDir().mkpath(QFileInfo(destinationPath).absolutePath())) {
			if (error) {
				*error = "cannot create destination directory";
			}
			return false;
		}
		if (QFile::exists(destinationPath)) {
			QFile::remove(destinationPath);
		}
#ifdef Q_OS_WIN
		const std::wstring dst = QDir::toNativeSeparators(destinationPath).toStdWString();
		const std::wstring src = QDir::toNativeSeparators(sourcePath).toStdWString();
		if (CreateHardLinkW(dst.c_str(), src.c_str(), nullptr)) {
			if (usedHardLink) {
				*usedHardLink = true;
			}
			return true;
		}
#else
		if (::link(QFile::encodeName(sourcePath).constData(), QFile::encodeName(destinationPath).constData()) == 0) {
			if (usedHardLink) {
				*usedHardLink = true;
			}
			return true;
		}
#endif
		return CopyFileAtomically(sourcePath, destinationPath, error);
	}

	RevisionMeta LoadMeta(const QString& revisionRoot) {
		RevisionMeta meta;
		QFile f(MetaFilePath(revisionRoot));
		if (!f.open(QIODevice::ReadOnly)) {
			return meta;
		}
		const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
		if (!doc.isObject()) {
			return meta;
		}
		const QJsonObject obj = doc.object();
		meta.id = obj.value("id").toString();
		meta.label = obj.value("label").toString();
		meta.notes = obj.value("notes").toString();
		meta.createdAt = obj.value("created_at").toString();
		meta.sourceType = obj.value("source_type").toString();
		meta.patchVersion = obj.value("patch_version").toString();
		meta.serverVersion = obj.value("server_version").toString();
		const QJsonObject filesObj = obj.value("files").toObject();
		for (auto it = filesObj.constBegin(); it != filesObj.constEnd(); ++it) {
			const QJsonObject fo = it.value().toObject();
			FileRecord rec;
			rec.sha256 = fo.value("sha256").toString();
			rec.size = fo.value("size").toInteger(-1);
			rec.fileVersion = fo.value("file_version").toString();
			rec.peTimestamp = fo.value("pe_timestamp").toString();
			rec.changed = fo.value("changed").toBool(false);
			meta.files.insert(it.key(), rec);
		}
		return meta;
	}

	bool SaveMeta(const QString& revisionRoot, const RevisionMeta& meta, QString* error) {
		if (!QDir().mkpath(revisionRoot)) {
			if (error) {
				*error = "cannot create revision directory: " + revisionRoot;
			}
			return false;
		}
		QJsonObject filesObj;
		for (auto it = meta.files.cbegin(); it != meta.files.cend(); ++it) {
			QJsonObject fo{
				{"sha256", it->sha256},
				{"size", it->size},
				{"changed", it->changed},
			};
			if (!it->fileVersion.isEmpty()) {
				fo["file_version"] = it->fileVersion;
			}
			if (!it->peTimestamp.isEmpty()) {
				fo["pe_timestamp"] = it->peTimestamp;
			}
			filesObj.insert(it.key(), fo);
		}
		QJsonObject root{
			{"id", meta.id},
			{"created_at", meta.createdAt.isEmpty() ? QDateTime::currentDateTimeUtc().toString(Qt::ISODate) : meta.createdAt},
			{"source_type", meta.sourceType},
			{"files", filesObj},
		};
		if (!meta.label.trimmed().isEmpty()) {
			root["label"] = meta.label.trimmed();
		}
		if (!meta.notes.trimmed().isEmpty()) {
			root["notes"] = meta.notes.trimmed();
		}
		if (!meta.patchVersion.isEmpty()) {
			root["patch_version"] = meta.patchVersion;
		}
		if (!meta.serverVersion.isEmpty()) {
			root["server_version"] = meta.serverVersion;
		}

		QSaveFile out(MetaFilePath(revisionRoot));
		out.setDirectWriteFallback(false);
		const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
		if (!out.open(QIODevice::WriteOnly) || out.write(bytes) != bytes.size() || !out.commit()) {
			if (error) {
				*error = out.errorString();
			}
			return false;
		}
		return true;
	}

	bool SetLabel(const Workspace& workspace, const QString& revision, const QString& label, const QString& notes, QString* error) {
		const QString root = RootPath(workspace, revision);
		if (!QDir(root).exists()) {
			if (error) {
				*error = QString("Revision directory does not exist: %1").arg(root);
			}
			return false;
		}
		RevisionMeta meta = LoadMeta(root);
		if (meta.id.isEmpty()) {
			meta = BuildMeta(workspace, revision.isEmpty() ? (workspace.depot.enabled ? workspace.depot.manifest : QStringLiteral("Current")) : revision, root);
		}
		meta.label = label.trimmed();
		meta.notes = notes.trimmed();
		return SaveMeta(root, meta, error);
	}

	RevisionMeta BuildMeta(const Workspace& workspace, const QString& revisionId, const QString& revisionRoot, const QHash<QString, QString>& previousHashes) {
		RevisionMeta meta = LoadMeta(revisionRoot);
		meta.id = revisionId;
		if (meta.createdAt.isEmpty()) {
			meta.createdAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
		}
		meta.sourceType = workspace.depot.enabled ? QStringLiteral("steam") : QStringLiteral("folder");
		if (workspace.depot.enabled) {
			const QString versionFile = DepotLayoutFor(workspace.depot).versionFile;
			if (!versionFile.isEmpty()) {
				ReadSteamVersions(QDir(revisionRoot).filePath(versionFile), &meta.patchVersion, &meta.serverVersion);
			}
		}
		meta.files.clear();
		for (const QString& relative : workspace.files) {
			const QString fullPath = QDir(revisionRoot).filePath(relative);
			if (!QFile::exists(fullPath)) {
				continue;
			}
			FileRecord rec;
			rec.size = QFileInfo(fullPath).size();
			rec.sha256 = FileSha256(fullPath);
			const PeMetadata pe = ReadPeMetadata(fullPath);
			rec.fileVersion = pe.fileVersion;
			rec.peTimestamp = pe.peTimestamp;
			const QString prevHash = previousHashes.value(relative);
			rec.changed = !prevHash.isEmpty() && prevHash != rec.sha256;
			meta.files.insert(relative, rec);
		}
		return meta;
	}

	QString PrettyLabel(const Workspace& workspace, const QString& revision) {
		const QString root = RootPath(workspace, revision);
		const RevisionMeta meta = LoadMeta(root);

		if (workspace.depot.enabled) {
			const QString manifest = revision.isEmpty() ? workspace.depot.manifest : revision;
			if (manifest.isEmpty()) {
				return QStringLiteral("No manifest");
			}
			QString patchVersion = meta.patchVersion;
			QString serverVersion = meta.serverVersion;
			if (patchVersion.isEmpty() && serverVersion.isEmpty()) {
				const QString versionFile = DepotLayoutFor(workspace.depot).versionFile;
				if (!versionFile.isEmpty()) {
					ReadSteamVersions(QDir(workspace.output).filePath(manifest + "/" + versionFile), &patchVersion, &serverVersion);
				}
			}
			QStringList parts;
			if (!meta.label.isEmpty()) {
				parts << meta.label;
			}
			if (!patchVersion.isEmpty()) {
				parts << ("Patch " + patchVersion);
			}
			if (!serverVersion.isEmpty()) {
				parts << ("Server " + serverVersion);
			}
			if (parts.isEmpty()) {
				return manifest;
			}
			return parts.join(QStringLiteral(" \u00b7 ")) + " (" + manifest + ")";
		}

		QString base;
		if (revision.isEmpty()) {
			base = QStringLiteral("Current");
		} else {
			const QDateTime dt = QDateTime::fromString(revision, "yyyy-MM-dd_HH-mm-ss-zzz");
			base = dt.isValid() ? dt.toString("d MMM yyyy \u00b7 HH:mm:ss") : revision;
		}
		return meta.label.isEmpty() ? base : (meta.label + QStringLiteral(" \u00b7 ") + base);
	}

} // namespace Revisions
