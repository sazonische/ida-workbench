#pragma once
#include "manager.h"
#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace Revisions {

	struct PeMetadata {
		QString fileVersion;
		QString peTimestamp; // ISO-8601 UTC compile timestamp from PE COFF header
	};

	struct FileRecord {
		QString sha256;
		qint64 size = -1;
		QString fileVersion;
		QString peTimestamp;
		bool changed = false;
	};

	struct RevisionMeta {
		QString id;
		QString label;
		QString notes;
		QString createdAt;
		QString sourceType; // "folder" | "steam"
		QString patchVersion;
		QString serverVersion;
		QHash<QString, FileRecord> files; // keyed by workspace-relative path
	};

	// Canonical root directory for a workspace revision (empty revision = Current).
	QString RootPath(const Workspace& workspace, const QString& revision);

	// Metadata file path (<revisionRoot>/revision.json).
	QString MetaFilePath(const QString& revisionRoot);

	// Read PE COFF compile timestamp and (on Windows) FileVersion resource.
	PeMetadata ReadPeMetadata(const QString& binaryPath);

	// Compute SHA-256 hex digest of a file.
	QString FileSha256(const QString& path);

	// Atomically copy a file using QSaveFile.
	bool CopyFileAtomically(const QString& sourcePath, const QString& destinationPath, QString* error = nullptr);

	// Create an NTFS/POSIX hardlink for immutable binaries, falling back to an atomic copy
	// across volumes or filesystems that do not support hardlinks.
	bool HardLinkOrCopy(const QString& sourcePath, const QString& destinationPath, QString* error = nullptr, bool* usedHardLink = nullptr);

	// Load/save revision.json inside a revision root. Missing file returns empty metadata.
	RevisionMeta LoadMeta(const QString& revisionRoot);
	bool SaveMeta(const QString& revisionRoot, const RevisionMeta& meta, QString* error = nullptr);

	// Update label/notes on any revision (preserving existing file/timestamp metadata).
	bool SetLabel(const Workspace& workspace, const QString& revision, const QString& label, const QString& notes, QString* error = nullptr);

	// Scan all configured files in a revision root and build/update its RevisionMeta,
	// marking files as `changed` when their SHA-256 differs from `previousHashes`.
	RevisionMeta BuildMeta(const Workspace& workspace, const QString& revisionId, const QString& revisionRoot, const QHash<QString, QString>& previousHashes = {});

	// Human-friendly display label shared by the UI dropdown and MCP server.
	QString PrettyLabel(const Workspace& workspace, const QString& revision);

} // namespace Revisions
