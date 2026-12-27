#include "main_window.h"
#include "delegates.h"
#include "logging.h"
#include "mcp_client.h"
#include "palette.h"
#include "paths.h"
#include "revisions.h"
#include "settings_panel.h"
#include "ui_util.h"
#include "version.h"
#include "workbench_mcp.h"

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QEnterEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontMetricsF>
#include <QFrame>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegion>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QResizeEvent>
#include <QSaveFile>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QSplitter>
#include <QSplitterHandle>
#include <QStackedWidget>
#include <QStyle>
#include <QSyntaxHighlighter>
#include <QSystemTrayIcon>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTextCharFormat>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QVersionNumber>
#include <QWidget>
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <numeric>

// COL_ORDER is a hidden scratch column: ApplySort() writes each row's target rank
// into it and lets QTableWidget::sortItems reorder the rows to that permutation.
enum { COL_SEL = 0,
	   COL_MODULE,
	   COL_TAG,
	   COL_SERVER,
	   COL_STATUS,
	   COL_SIZE,
	   COL_DELTA,
	   COL_ORDER,
	   COL_COUNT };

namespace {

	// A cell that sorts by a numeric key stored in Qt::UserRole (so "16.51 MB" sorts
	// above "8.86 MB"). Falls back to text when unset.
	// A cell that sorts by a numeric key stored in Qt::UserRole (so "16.51 MB" sorts
	// above "8.86 MB"). Falls back to text when unset.
	class NumericItem final : public QTableWidgetItem {
	public:
		bool operator<(const QTableWidgetItem& other) const override {
			const QVariant a = data(Qt::UserRole);
			const QVariant b = other.data(Qt::UserRole);
			if (a.isValid() && b.isValid()) {
				return a.toLongLong() < b.toLongLong();
			}
			return QTableWidgetItem::operator<(other);
		}
	};

	class HeaderCheckBox final : public QAbstractButton {
	public:
		explicit HeaderCheckBox(QWidget* parent = nullptr) : QAbstractButton(parent) {
			setCursor(Qt::PointingHandCursor);
			setToolTip("Select all visible modules");
			setFixedSize(24, 24);
			setAttribute(Qt::WA_TranslucentBackground);
		}

		void SetCheckState(Qt::CheckState state) {
			if (_state == state) {
				return;
			}
			_state = state;
			update();
		}

	protected:
		void paintEvent(QPaintEvent*) override {
			QPainter painter(this);
			painter.setRenderHint(QPainter::Antialiasing);
			const QRectF box((width() - 18) / 2.0, (height() - 18) / 2.0, 18, 18);
			if (_state == Qt::Unchecked) {
				painter.setPen(QPen(isEnabled() ? Pal::OUTLINE : QColor("#A9A3AD"), 2));
				painter.setBrush(Qt::NoBrush);
				painter.drawRoundedRect(box.adjusted(1, 1, -1, -1), 4, 4);
			} else {
				painter.setPen(Qt::NoPen);
				painter.setBrush(isEnabled() ? Pal::PRIMARY : QColor("#A9A3AD"));
				painter.drawRoundedRect(box, 4, 4);
				if (_state == Qt::Checked) {
					Ui::DrawSpinningGlyph(&painter, "check", 16, Pal::ON_PRIMARY, box.center(), 0, true);
				} else {
					painter.setBrush(Pal::ON_PRIMARY);
					painter.drawRoundedRect(QRectF(box.center().x() - 5, box.center().y() - 1, 10, 2), 1, 1);
				}
			}
		}

	private:
		Qt::CheckState _state = Qt::Unchecked;
	};

	class SelectHeader final : public TrailingInsetHeader {
	public:
		explicit SelectHeader(Qt::Orientation orientation, QWidget* parent = nullptr) :
			TrailingInsetHeader(orientation, parent), _checkBox(new HeaderCheckBox(viewport())) {
			connect(this, &QHeaderView::geometriesChanged, this, [this] { PositionCheckBox(); });
			connect(this, &QHeaderView::sectionResized, this, [this](int, int, int) { PositionCheckBox(); });
			_checkBox->raise();
		}

		void SetCheckState(Qt::CheckState state) { _checkBox->SetCheckState(state); }
		void SetSelectionEnabled(bool enabled) { _checkBox->setEnabled(enabled); }
		void SetToggleHandler(std::function<void()> handler) {
			connect(_checkBox, &QAbstractButton::clicked, this, [handler = std::move(handler)] { handler(); });
		}

	protected:
		void resizeEvent(QResizeEvent* event) override {
			QHeaderView::resizeEvent(event);
			PositionCheckBox();
		}

	private:
		void PositionCheckBox() {
			// QTableWidget indicators sit 6 px left of the geometric section centre
			// because the item delegate reserves leading content padding. Match that
			// visual axis so the header and every row form one straight column.
			const int x = sectionViewportPosition(COL_SEL) + (sectionSize(COL_SEL) - _checkBox->width()) / 2 - 6;
			const int y = (height() - _checkBox->height()) / 2;
			_checkBox->move(x, y);
			_checkBox->setVisible(!isSectionHidden(COL_SEL));
			_checkBox->raise();
		}
		HeaderCheckBox* _checkBox;
	};

	// Main table behavior; the shared Ui::OverlayVerticalScrollBar supplies the
	// scrollbar and its content inset, as it does for every settings table.
	class OverlayTableWidget final : public QTableWidget {
	public:
		explicit OverlayTableWidget(int rows, int columns, QWidget* parent = nullptr) :
			QTableWidget(rows, columns, parent) {
			setMouseTracking(true);
			viewport()->setMouseTracking(true);
			_outline = Ui::RoundedOutline(this, 16.0, Pal::OUTLINE_VARIANT);
		}

	protected:
		void resizeEvent(QResizeEvent* event) override {
			QTableWidget::resizeEvent(event);
			// QTableWidget's header and viewport are native child widgets.  They
			// otherwise paint square white corners over the rounded QSS frame.
			// The HTML card clips all of its contents to the same 16 px radius.
			QPainterPath clipPath;
			clipPath.addRoundedRect(QRectF(rect()), 16.0, 16.0);
			setMask(QRegion(clipPath.toFillPolygon().toPolygon()));
			_outline->raise();
		}

		void mouseMoveEvent(QMouseEvent* event) override {
			const int row = indexAt(event->position().toPoint()).row();
			if (property("hoveredRow").toInt() != row) {
				setProperty("hoveredRow", row);
				viewport()->update();
			}
			QTableWidget::mouseMoveEvent(event);
		}

		void leaveEvent(QEvent* event) override {
			setProperty("hoveredRow", -1);
			viewport()->update();
			QTableWidget::leaveEvent(event);
		}

	private:
		QWidget* _outline = nullptr;
	};

	// Lightweight regex highlighter for the MCP config previews (JSON / TOML). Keys,
	// string values and URLs each get their own colour so the config reads clearly.
	class CodeHighlighter final : public QSyntaxHighlighter {
	public:
		enum Mode { Json,
					Toml,
					Markdown };
		CodeHighlighter(QTextDocument* doc, Mode mode) :
			QSyntaxHighlighter(doc), _mode(mode) {}

	protected:
		void highlightBlock(const QString& text) override {
			auto apply = [this, &text](const QString& pattern, const QColor& color, bool bold = false) {
				const QRegularExpression re(pattern);
				auto it = re.globalMatch(text);
				while (it.hasNext()) {
					const QRegularExpressionMatch m = it.next();
					QTextCharFormat fmt;
					fmt.setForeground(color);
					if (bold) {
						fmt.setFontWeight(QFont::DemiBold);
					}
					setFormat(int(m.capturedStart()), int(m.capturedLength()), fmt);
				}
			};
			const QColor punct("#79747E");
			const QColor key("#8250DF");
			const QColor str("#0B57D0");
			const QColor url("#0B7B83");
			if (_mode == Markdown) {
				apply("^#+\\s+.*$", QColor("#4F378A"), true);
				apply("`[^`]+`", QColor("#1F5729"));
				apply("^\\d+\\.", str, true);
				return;
			}
			if (_mode == Json) {
				apply("[{}\\[\\],:]", punct);
				apply("\"[^\"]*\"", str);		   // strings (values first)
				apply("\"[^\"]*\"(?=\\s*:)", key); // quoted keys (before a colon) win over values
				apply("\"https?://[^\"]*\"", url); // URLs win over plain strings
			} else {
				apply("=", punct);
				apply("\\[[^\\]]*\\]", key);			   // [table.header]
				apply("^\\s*[A-Za-z0-9_]+(?=\\s*=)", key); // bare key before '='
				apply("\"[^\"]*\"", str);
				apply("\"https?://[^\"]*\"", url);
			}
		}

	private:
		Mode _mode;
	};

	// The grip between the table and the log. Dragging it resizes the log the way
	// the VSCode terminal / browser devtools panels resize; a double-click toggles
	// the bottom pane collapsed, remembering its height so the next one restores it.
	class LogSplitterHandle final : public QSplitterHandle {
	public:
		using QSplitterHandle::QSplitterHandle;

	protected:
		void mouseDoubleClickEvent(QMouseEvent*) override {
			auto* sp = splitter();
			if (!sp || sp->count() < 2) {
				return;
			}
			const int lo = sp->count() - 2; // table
			const int hi = sp->count() - 1; // log
			QList<int> sizes = sp->sizes();
			const int total = sizes.value(lo) + sizes.value(hi);
			int want;
			if (sizes.value(hi) > 0) { // collapse the log, remembering its height
				sp->setProperty("restoreSize", sizes.at(hi));
				want = 0;
			} else { // restore it to its remembered height (or a sensible default)
				want = sp->property("restoreSize").toInt();
				if (want <= 0) {
					want = 130;
				}
				want = qBound(60, want, qMax(60, total - 120));
			}
			sizes[hi] = want;
			sizes[lo] = total - want;
			sp->setSizes(sizes);
		}

		void enterEvent(QEnterEvent*) override {
			_hot = true;
			update();
		}
		void leaveEvent(QEvent*) override {
			_hot = false;
			update();
		}

		void paintEvent(QPaintEvent*) override {
			QPainter p(this);
			p.fillRect(rect(), Pal::SURFACE);
			p.setRenderHint(QPainter::Antialiasing);
			p.setPen(Qt::NoPen);
			p.setBrush(_hot ? Pal::PRIMARY : Pal::DIVIDER);
			const qreal w = 36;
			const qreal h = 4;
			p.drawRoundedRect(QRectF((width() - w) / 2.0, (height() - h) / 2.0, w, h), h / 2, h / 2);
		}

	private:
		bool _hot = false;
	};

	class LogSplitter final : public QSplitter {
	public:
		using QSplitter::QSplitter;

	protected:
		QSplitterHandle* createHandle() override { return new LogSplitterHandle(orientation(), this); }
	};

} // namespace

static QString FormatMegabytes(qint64 n) {
	return n < 0 ? QStringLiteral("—") : QString::number(n / 1048576.0, 'f', 2) + " MB";
}
static QString RowKey(const QString& name, const QString& tag) { return name + "\t" + tag; }
static QString TargetKey(const Target& target) { return target.tag + "\t" + target.name + "\t" + target.revision; }
// Live elapsed time for the Analyzing… / Opening… cell: m:ss (mm:ss past ten minutes).
static QString FormatElapsed(qint64 ms) {
	const qint64 s = ms / 1000;
	return QString("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
}
// A pending Nexus operation on a leased database can only be its release.
static QString PendingLabel(bool owned, qint64 elapsedMs) {
	return (owned ? QStringLiteral("Releasing… ") : QStringLiteral("Opening… ")) + FormatElapsed(elapsedMs);
}
// The Refresh glyph rotated by `angle`, spun in place via the shared helper.
static QIcon SpunRefreshIcon(int angle) { return Ui::SpinningIcon("refresh", 20, Pal::ON_SURFACE_VARIANT, angle); }

// config.json and the pure-UI layout preferences (splitter position, …) both live in
// the app folder — see Paths:: for why that folder no longer holds the logs. They are
// separate files so resizing a panel never rewrites the app configuration.
static QJsonObject ReadUiState() {
	QFile f(Paths::UiStateFile());
	if (!f.open(QIODevice::ReadOnly)) {
		return {};
	}
	return QJsonDocument::fromJson(f.readAll()).object();
}

// Read-modify-write, so one setting never drops the others (the file also carries the
// splitter layout and the declined update).
static void StoreUiState(const QString& key, const QJsonValue& value) {
	QJsonObject state = ReadUiState();
	state[key] = value;
	QSaveFile f(Paths::UiStateFile());
	if (f.open(QIODevice::WriteOnly)) {
		f.write(QJsonDocument(state).toJson(QJsonDocument::Compact));
		f.commit();
	}
}

MainWindow::MainWindow(QWidget* parent) :
	QMainWindow(parent) {
	setWindowTitle("IDA Workbench");
	// This is the smallest layout that keeps the toolbar, table and log usable.
	setMinimumSize(1100, 920);
	resize(minimumSize());

	auto* appBar = new QFrame;
	appBar->setObjectName("appBar");
	auto* barLay = new QHBoxLayout(appBar);
	barLay->setContentsMargins(24, 18, 24, 14);
	barLay->setSpacing(16);

	// app icon (hub) in a rounded container
	auto* iconChip = new QFrame;
	iconChip->setObjectName("iconChip");
	iconChip->setFixedSize(52, 52);
	auto* icL = new QVBoxLayout(iconChip);
	icL->setContentsMargins(0, 0, 0, 0);
	// Our own app icon, rendered monochrome in the primary tone (replaces the
	// stock Material "hub" glyph).
	auto* icImg = new QLabel;
	icImg->setPixmap(Ui::TintedPixmap(":/icons/app_nobg.png", Pal::ON_PRIMARY_CONTAINER, 30));
	icImg->setFixedSize(52, 52);
	icImg->setAlignment(Qt::AlignCenter);
	icL->addWidget(icImg);

	auto* title = new QLabel("IDA Workbench");
	title->setObjectName("appTitle");

	// header stat pills (icon + text); returns the text label for later updates
	auto statPill = [](const QString& iconName, const QColor& fg, const QColor& bg, QLabel** outText) {
		auto* f = new QFrame;
		f->setStyleSheet(QString("background:%1; border-radius:9px;").arg(bg.name()));
		auto* h = new QHBoxLayout(f);
		h->setContentsMargins(9, 3, 11, 3);
		h->setSpacing(5);
		h->addWidget(Ui::IconLabel(iconName, 14, fg));
		auto* t = new QLabel;
		t->setStyleSheet(QString("color:%1; font-size:12px; font-weight:600; background:transparent;").arg(fg.name()));
		h->addWidget(t);
		*outText = t;
		return f;
	};
	auto* pServers = statPill("dns", Pal::ON_SURFACE_VARIANT, Pal::PILL_SERVER_BG, &_statServers);
	auto* pNeed = statPill("manage_search", Pal::CHIP_AMBER_FG, Pal::CHIP_AMBER_BG, &_statNeed);
	auto* pDiffer = statPill("difference", Pal::ON_TERTIARY_CONTAINER, Pal::TERTIARY_CONTAINER, &_statDiffer);

	// readiness chips (icon + text), updated in OnReadiness
	auto readyPill = [](QLabel** outIcon, QLabel** outText) {
		auto* f = new QFrame;
		f->setStyleSheet("background:transparent;");
		auto* h = new QHBoxLayout(f);
		h->setContentsMargins(0, 0, 0, 0);
		h->setSpacing(4);
		auto* ic = Ui::IconLabel("check_circle", 15, Pal::OK_GREEN, true);
		auto* t = new QLabel;
		t->setStyleSheet("font-size:12px; background:transparent;");
		h->addWidget(ic);
		h->addWidget(t);
		*outIcon = ic;
		*outText = t;
		return f;
	};
	auto* pPython = readyPill(&_chipPythonIc, &_chipPython);
	auto* pIda = readyPill(&_chipIdaIc, &_chipIda);
	auto* pMcp = readyPill(&_chipMcpIc, &_chipMcp);

	auto* chipsRow = new QHBoxLayout;
	chipsRow->setSpacing(8);
	chipsRow->addWidget(pServers);
	chipsRow->addWidget(pNeed);
	chipsRow->addWidget(pDiffer);
	chipsRow->addSpacing(8);
	chipsRow->addWidget(pPython);
	chipsRow->addWidget(pIda);
	chipsRow->addWidget(pMcp);
	chipsRow->addStretch();

	auto* titleBox = new QVBoxLayout;
	titleBox->setSpacing(6);
	titleBox->addWidget(title);
	titleBox->addLayout(chipsRow);

	// segmented view switcher (top-right): List | Tabs | Settings
	_listBtn = Ui::IconButton("list", "List", "text");
	_tabsBtn = Ui::IconButton("tab", "Tabs", "text");
	_settingsBtn = Ui::IconButton("settings", "Settings", "text");
	auto* seg = Ui::SegmentedControl({_listBtn, _tabsBtn, _settingsBtn}, 286);
	barLay->addWidget(iconChip);
	barLay->addLayout(titleBox);
	barLay->addStretch();
	barLay->addWidget(seg);

	_startBtn = Ui::IconButton("play_arrow", "Open MCP", nullptr, true); // filled primary
	_openIdaBtn = Ui::IconButton("open_in_new", "Open IDA", "tonal");
	_stopBtn = Ui::IconButton("stop", "Release", "tonal", true);
	_analyzeBtn = Ui::IconButton("autorenew", "Analyze", "tonal");
	_replaceBtn = Ui::IconButton("swap_horiz", "Replace", "tonal");
	_depotBtn = Ui::IconButton("download", "Update Depot…", "tonal");
	_startBtn->setObjectName("startButton");
	_openIdaBtn->setObjectName("openIdaBtn");
	_analyzeBtn->setObjectName("analyzeBtn");
	_replaceBtn->setObjectName("replaceBtn");
	_depotBtn->setObjectName("depotBtn");
	_stopBtn->setObjectName("stopBtn");
	// Icon tints matched to each button's text colour (see material3.qss).
	_startBtn->setIcon(Ui::Icon("play_arrow", Pal::START_FG, 18, true));
	_openIdaBtn->setIcon(Ui::Icon("open_in_new", Pal::PRIMARY, 18));
	_analyzeBtn->setIcon(Ui::Icon("autorenew", Pal::ANALYZE_FG, 18));
	_replaceBtn->setIcon(Ui::Icon("swap_horiz", Pal::REPLACE_FG, 18));
	_depotBtn->setIcon(Ui::Icon("download", Pal::PRIMARY, 18));
	_stopBtn->setIcon(Ui::Icon("stop", Pal::STOP_FG, 18, true));
	for (QPushButton* button : {_openIdaBtn, _stopBtn, _analyzeBtn, _replaceBtn, _depotBtn}) {
		button->setProperty("actionPill", true);
	}
	// Action tooltips are selection-dependent and owned by UpdateActionButtons().
	_startBtn->setAutoDefault(false);
	_startBtn->setDefault(false);
	_refreshBtn = Ui::RoundIconButton("refresh", "Refresh database status", Pal::PRIMARY, Pal::PRIMARY);
	_addBinBtn = Ui::RoundIconButton("note_add", "Add binary… (quick-add a standalone file)", Pal::PRIMARY, Pal::PRIMARY);
	_deleteBtn = Ui::RoundIconButton("delete", "Delete from workbench (files on disk are kept)", Pal::ERROR_COLOR, Pal::ERROR_COLOR);
	_deleteBtn->setEnabled(false); // enabled only when a stopped row is selected (UpdateActionButtons)
	// "Connect agents" is connection info, not a table action — it sits apart on the
	// right, the way database dashboards place their Connect button. Next to it sits
	// a direct ON/OFF toggle for the built-in Workbench MCP HTTP server.
	_workbenchMcpBtn = Ui::IconButton("hub", "Workbench MCP", "outlined");
	_mcpBtn = Ui::IconButton("dns", "Connect", "outlined");

	auto* actions = new QHBoxLayout;
	actions->setSpacing(8);
	actions->addWidget(_startBtn);
	actions->addWidget(_openIdaBtn);
	actions->addWidget(_analyzeBtn);
	actions->addWidget(_replaceBtn);
	actions->addWidget(_depotBtn);
	actions->addWidget(_stopBtn);
	actions->addSpacing(8);
	actions->addWidget(Ui::VerticalDivider(24));
	actions->addSpacing(8);
	actions->addWidget(_refreshBtn);
	actions->addWidget(_addBinBtn);
	actions->addWidget(_deleteBtn);
	actions->addStretch();
	actions->addWidget(_workbenchMcpBtn);
	actions->addWidget(_mcpBtn);

	_table = new OverlayTableWidget(0, COL_COUNT);
	auto* selectHeader = new SelectHeader(Qt::Horizontal, _table);
	selectHeader->SetToggleHandler([this] { ToggleAll(); });
	_table->setHorizontalHeader(selectHeader);
	_table->setHorizontalHeaderLabels({"", "Module", "Tag", "Session", "Status", "Size", "Sync", ""});
	_table->horizontalHeaderItem(COL_SEL)->setToolTip("Select all visible modules");
	_table->setProperty("hoveredRow", -1);
	_table->setProperty("spinRow", -1);
	_table->verticalHeader()->setVisible(false);
	_table->horizontalHeader()->setFixedHeight(48);
	Ui::OverlayVerticalScrollBar(_table, 50);
	_table->verticalHeader()->setDefaultSectionSize(46);
	_table->setShowGrid(false);
	_table->setSelectionMode(QAbstractItemView::NoSelection);
	_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
	_table->setFocusPolicy(Qt::NoFocus);
	_table->setContextMenuPolicy(Qt::CustomContextMenu);
	_table->setIconSize(QSize(18, 18));
	_table->setItemDelegate(new RowDelegate(_table));
	_table->setItemDelegateForColumn(COL_SEL, new CheckDelegate(this));
	_table->setItemDelegateForColumn(COL_TAG, new TagDelegate(this));
	_table->setItemDelegateForColumn(COL_SERVER, new ChipDelegate(this));
	_table->setItemDelegateForColumn(COL_STATUS, new ChipDelegate(this));
	_table->setItemDelegateForColumn(COL_DELTA, new ChipDelegate(this));
	_table->horizontalHeaderItem(COL_MODULE)->setTextAlignment(Qt::AlignLeft | Qt::AlignVCenter);
	_table->horizontalHeaderItem(COL_TAG)->setTextAlignment(Qt::AlignCenter);
	_table->horizontalHeaderItem(COL_SERVER)->setTextAlignment(Qt::AlignCenter);
	_table->horizontalHeaderItem(COL_STATUS)->setTextAlignment(Qt::AlignCenter);
	_table->horizontalHeaderItem(COL_SIZE)->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
	_table->horizontalHeaderItem(COL_DELTA)->setTextAlignment(Qt::AlignCenter);
	connect(_table, &QTableWidget::cellClicked, this, [this](int row, int col) {
		if (col == COL_SEL) {
			return;
		}
		auto* it = _table->item(row, COL_SEL);
		if (it) {
			it->setCheckState(it->checkState() == Qt::Checked ? Qt::Unchecked : Qt::Checked);
			UpdateRowSelection(row);
			UpdateActionButtons();
		}
	});
	connect(_table, &QWidget::customContextMenuRequested, this, &MainWindow::ShowLibraryContextMenu);
	// Custom sorting: no arrow indicator; a header click cycles that column
	// off -> ascending -> descending, and several columns can be combined.
	_table->setSortingEnabled(false);
	_table->horizontalHeader()->setSortIndicatorShown(false);
	_table->horizontalHeader()->setSectionsClickable(true);
	connect(_table->horizontalHeader(), &QHeaderView::sectionClicked, this, [this](int column) {
		if (column == COL_SEL) {
			ToggleAll();
		} else {
			CycleSort(column);
		}
	});
	connect(_table, &QTableWidget::itemChanged, this, [this](QTableWidgetItem* item) {
		if (item && item->column() == COL_SEL) {
			UpdateRowSelection(item->row());
			UpdateActionButtons();
		}
	});

	// log wrapped in a labelled card
	_log = new QPlainTextEdit;
	_log->setReadOnly(true);
	_log->setMaximumBlockCount(2000);
	_log->setPlaceholderText("log output…");
	auto* logCard = new QFrame;
	logCard->setObjectName("logCard");
	logCard->setMinimumHeight(70); // a drag keeps the log usable; a double-click can still hide it
	auto* logLay = new QVBoxLayout(logCard);
	logLay->setContentsMargins(16, 10, 16, 12);
	logLay->setSpacing(6);
	auto* logHead = new QHBoxLayout;
	logHead->setSpacing(6);
	logHead->addWidget(Ui::IconLabel("terminal", 16, Pal::PRIMARY));
	auto* logTitle = new QLabel("LOG");
	logTitle->setObjectName("logTitle");
	logHead->addWidget(logTitle);
	logHead->addStretch();
	// Jump straight to the on-disk log (the panel is a live tail of the same file).
	auto* openLogBtn = Ui::RoundIconButton("folder_open", "Open the log folder", Pal::ON_SURFACE_VARIANT, Pal::ON_SURFACE_VARIANT, 28, 16);
	connect(openLogBtn, &QPushButton::clicked, this, [] {
		const QString p = Log::Path();
		if (!p.isEmpty()) {
			QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(p).absolutePath()));
		}
	});
	logHead->addWidget(openLogBtn);
	logLay->addLayout(logHead);
	logLay->addWidget(_log);

	_readyMsg = Ui::Hint(QString()); // "not ready" hint, shown only when needed
	_readyMsg->setTextFormat(Qt::PlainText);
	_readyMsg->setTextInteractionFlags(Qt::TextSelectableByMouse);
	_readyMsg->setVisible(false);

	_tagCombo = Ui::ComboBox();
	_tagCombo->setIconSize(QSize(18, 18));
	_tagCombo->setToolTip("Workspace shown in the table");
	auto* tagsField = Ui::ComboField("Workspace", _tagCombo);
	tagsField->setFixedWidth(250);
	auto* compareCombo = Ui::ComboBox();
	_compareCombo = compareCombo;
	_compareCombo->setIconSize(QSize(18, 18));
	_compareCombo->setToolTip("Compare the visible revision against live source or another stored revision");
	auto* compareField = Ui::ComboField("Compare", compareCombo);
	_compareField = compareField;
	compareField->setFixedWidth(220);

	auto* versionCombo = Ui::ComboBox();
	_versionCombo = versionCombo;
	_versionCombo->setIconSize(QSize(18, 18));
	_versionCombo->setToolTip("Current or stored version opened by the active tag");
	auto* versionField = Ui::ComboField("Revision", versionCombo);
	_versionField = versionField;
	versionField->setFixedWidth(250);

	_labelRevBtn = Ui::RoundIconButton("note_add", "Label or annotate this revision", Pal::ON_SURFACE_VARIANT, Pal::ON_SURFACE_VARIANT, 38, 18);

	_tabsRow = new QWidget;
	auto* tabsLayout = new QHBoxLayout(_tabsRow);
	tabsLayout->setContentsMargins(0, 0, 0, 0);
	tabsLayout->setSpacing(10);
	tabsLayout->addWidget(tagsField);
	tabsLayout->addStretch();
	tabsLayout->addWidget(compareField);
	tabsLayout->addWidget(versionField);
	tabsLayout->addWidget(_labelRevBtn, 0, Qt::AlignVCenter);
	_tabsRow->setVisible(false);

	_mainPage = new QWidget;
	_mainPage->setObjectName("appSurface");
	auto* content = new QVBoxLayout(_mainPage);
	content->setContentsMargins(24, 6, 24, 20);
	content->setSpacing(14);
	// The table and the log share a draggable divider (like the VSCode terminal):
	// drag the handle to resize the log, double-click it to hide / show the log.
	_logSplitter = new LogSplitter(Qt::Vertical);
	_logSplitter->setObjectName("logSplitter");
	_logSplitter->setHandleWidth(11);
	_logSplitter->addWidget(_table);
	_logSplitter->addWidget(logCard);
	_logSplitter->setStretchFactor(0, 1);	// the table takes the extra space on resize
	_logSplitter->setStretchFactor(1, 0);	// the log keeps its dragged height
	_logSplitter->setCollapsible(0, false); // the table never fully collapses
	_logSplitter->setCollapsible(1, true);	// the log can be double-clicked shut

	content->addWidget(_readyMsg);
	content->addLayout(actions);
	content->addWidget(_tabsRow);
	content->addWidget(_logSplitter, 1);

	// Restore the last dragged layout (falls back to a comfortable default height).
	const QByteArray splitterState = QByteArray::fromBase64(ReadUiState().value("logSplitter").toString().toLatin1());
	if (!splitterState.isEmpty()) {
		_logSplitter->restoreState(splitterState);
	} else {
		_logSplitter->setSizes({640, 130});
	}

	_stack = new QStackedWidget;
	_stack->addWidget(_mainPage); // page 0 = main (list/tabs)

	// Thin footer pinned to the bottom: the CMake-recorded version + author credit.
	auto* footer = new QWidget;
	footer->setObjectName("appFooter");
	auto* footerLay = new QHBoxLayout(footer);
	footerLay->setContentsMargins(24, 5, 24, 6);
	footerLay->setSpacing(0);
	auto* credit = new QLabel("Created by <a href=\"https://t.me/sazonische\">@sazonische</a>");
	credit->setObjectName("footerText");
	credit->setTextFormat(Qt::RichText);
	credit->setOpenExternalLinks(true);
	credit->setTextInteractionFlags(Qt::TextBrowserInteraction);
	auto* version = new QLabel(QString("IDA Workbench v%1").arg(APP_VERSION));
	version->setObjectName("footerText");
	footerLay->addWidget(credit);
	footerLay->addStretch();
	footerLay->addWidget(version);

	auto* central = new QWidget;
	central->setObjectName("appSurface");
	auto* root = new QVBoxLayout(central);
	root->setContentsMargins(0, 0, 0, 0);
	root->setSpacing(0);
	root->addWidget(appBar);
	root->addWidget(_stack, 1);
	root->addWidget(footer);
	setCentralWidget(central);

	_mgr = new Manager;
	QString err;
	const QString cfg = Paths::ConfigFile();
	// First run (or the file was deleted): write a clean, loadable default so the
	// app opens ready to edit instead of failing. IDA is auto-detected if present.
	if (!QFile::exists(cfg)) {
		QString createErr;
		if (_mgr->CreateDefaultConfig(cfg, &createErr)) {
			OnLog("created a clean config: " + QDir::toNativeSeparators(cfg));
		} else {
			OnLog("could not create a clean config: " + createErr);
		}
	}
	if (!_mgr->LoadConfig(cfg, &err)) {
		QMessageBox::critical(this, "Config error", QString("Failed to load %1\n\n%2\n\nOpen Settings to fix the paths.").arg(cfg, err));
	} else {
		OnLog("config: " + QDir::toNativeSeparators(cfg));
	}
	_cfg = _mgr->View();
	RecomputeModel();
	BuildTable();
	// Prime the header synchronously so nothing pops in / shifts after the first Refresh.
	_statServers->setText("0 databases open");
	_statNeed->setText("0 need re-Analyze");
	_statDiffer->setText("0 differ from source");
	OnReadiness(_mgr->CurrentReadiness());
	SetView(1);

	_thread = new QThread(this);
	_mgr->moveToThread(_thread);
	connect(_thread, &QThread::finished, _mgr, &QObject::deleteLater);

	connect(_mgr, &Manager::Log, this, &MainWindow::OnLog);
	connect(_mgr, &Manager::StatusReady, this, &MainWindow::OnStatus);
	connect(_mgr, &Manager::ConfigLoaded, this, &MainWindow::OnConfigLoaded);
	connect(_mgr, &Manager::ConfigSaveFinished, this, [this](bool ok, const QString& message) {
		OnBusy(false);
		if (ok) {
			if (_settingsPanel) {
				CloseSettings();
			}
			// ConfigLoaded already rebuilt the table.
		} else {
			QMessageBox::warning(this, "Could not save", message);
			if (_settingsPanel) {
				_settingsPanel->setEnabled(true);
			} else {
				QueueRefresh(); // refresh the saved configuration
			}
		}
	});
	connect(_mgr, &Manager::ReadinessChanged, this, &MainWindow::OnReadiness);
	connect(_mgr, &Manager::WorkbenchMcpStateChanged, this, &MainWindow::OnWorkbenchMcpState);
	connect(_mgr, &Manager::AnalyzeStarted, this, &MainWindow::OnAnalyzeStarted);
	connect(_mgr, &Manager::AnalyzeFinished, this, &MainWindow::OnAnalyzeFinished);
	connect(_mgr, &Manager::OperationChanged, this, &MainWindow::OnOperationChanged);
	connect(_mgr, &Manager::WorkspaceOperationChanged, this, &MainWindow::OnWorkspaceOperationChanged);
	connect(_mgr, &Manager::UpdateAvailable, this, &MainWindow::OnUpdateAvailable);

	// Rotates the Analyzing… chip icon while idat runs on the worker thread. Several
	// libraries can analyze at once, so repaint the whole viewport to spin them all.
	_spinTimer = new QTimer(this);
	_spinTimer->setInterval(60);
	connect(_spinTimer, &QTimer::timeout, this, [this]() {
		_spinAngle = (_spinAngle + 30) % 360;
		_table->setProperty("spinAngle", _spinAngle);
		// Once per second, refresh the live "Analyzing… m:ss" / "Opening… m:ss"
		// elapsed counter in each active cell (a real progress signal; headless idat
		// and a pending Nexus open expose no %).
		qint64 anyElapsed = -1;
		if (!_analyzeClocks.isEmpty()) {
			anyElapsed = _analyzeClocks.constBegin()->elapsed();
		} else if (!_startingClocks.isEmpty()) {
			anyElapsed = _startingClocks.constBegin()->elapsed();
		}
		if (anyElapsed >= 0 && int(anyElapsed / 1000) != _spinSec) {
			_spinSec = int(anyElapsed / 1000);
			for (auto it = _startingClocks.constBegin(); it != _startingClocks.constEnd(); ++it) {
				const int row = _rowOf.value(it.key(), -1);
				if (row < 0) {
					continue;
				}
				if (auto* cell = _table->item(row, COL_STATUS)) {
					cell->setText(PendingLabel(_rowState.value(it.key()).owned, it.value().elapsed()));
				}
			}
			for (auto it = _analyzeClocks.constBegin(); it != _analyzeClocks.constEnd(); ++it) {
				const QStringList parts = it.key().split('\t');
				if (parts.size() < 3 || ActiveRevision(parts[0]) != parts[2]) {
					continue;
				}
				const int row = _rowOf.value(RowKey(parts[1], parts[0]), -1);
				if (row >= 0) {
					_table->item(row, COL_STATUS)->setText("Analyzing… " + FormatElapsed(it.value().elapsed()));
				}
			}
		}
		_table->viewport()->update();
	});

	// Spins the Refresh button icon while a manual Refresh is in flight.
	_refreshSpinTimer = new QTimer(this);
	_refreshSpinTimer->setInterval(60);
	connect(_refreshSpinTimer, &QTimer::timeout, this, [this]() {
		_refreshAngle = (_refreshAngle + 30) % 360;
		_refreshBtn->setIcon(SpunRefreshIcon(_refreshAngle));
	});

	connect(this, &MainWindow::RequestRefresh, _mgr, &Manager::Refresh);
	connect(this, &MainWindow::RequestOpenIda, _mgr, &Manager::OpenIda);
	connect(this, &MainWindow::RequestStart, _mgr, &Manager::Start);
	connect(this, &MainWindow::RequestStop, _mgr, &Manager::Stop);
	connect(this, &MainWindow::RequestAnalyze, _mgr, &Manager::Analyze);
	connect(this, &MainWindow::RequestStopOperations, _mgr, &Manager::StopOperations);
	connect(this, &MainWindow::RequestReplace, _mgr, &Manager::Replace);
	connect(this, &MainWindow::RequestSnapshotWorkspace, _mgr, &Manager::SnapshotWorkspace);
	connect(this, &MainWindow::RequestLabelRevision, _mgr, &Manager::LabelRevision);
	connect(this, &MainWindow::RequestDepotUpdate, _mgr, &Manager::UpdateDepot);
	connect(this, &MainWindow::RequestSaveConfig, _mgr, &Manager::SaveConfig);
	connect(this, &MainWindow::RequestImportConfig, _mgr, &Manager::ImportConfig);
	connect(this, &MainWindow::RequestStoredVersion, _mgr, &Manager::SetStoredVersion);
	connect(this, &MainWindow::RequestSetWorkbenchMcpEnabled, _mgr, &Manager::SetWorkbenchMcpEnabled);
	connect(this, &MainWindow::RequestUpdateCheck, _mgr, &Manager::CheckForUpdate);
	connect(_thread, &QThread::started, _mgr, &Manager::SyncWorkbenchMcp);

	connect(_refreshBtn, &QPushButton::clicked, this, [this]() {
		if (_busy || _refreshPending) {
			return; // mirror QueueRefresh's guard
		}
		_refreshAngle = 0;
		_refreshSpinTimer->start(); // stopped again in OnStatus()
		QueueRefresh();
	});
	connect(_startBtn, &QPushButton::clicked, this, &MainWindow::DoStart);
	connect(_openIdaBtn, &QPushButton::clicked, this, &MainWindow::DoOpenIda);
	connect(_stopBtn, &QPushButton::clicked, this, &MainWindow::DoStop);
	connect(_analyzeBtn, &QPushButton::clicked, this, &MainWindow::DoAnalyze);
	connect(_replaceBtn, &QPushButton::clicked, this, &MainWindow::DoReplace);
	connect(_depotBtn, &QPushButton::clicked, this, &MainWindow::DoDepotUpdate);
	connect(_addBinBtn, &QPushButton::clicked, this, &MainWindow::AddBinary);
	connect(_workbenchMcpBtn, &QPushButton::clicked, this, [this] {
		if (_busy) {
			return;
		}
		emit RequestSetWorkbenchMcpEnabled(!_workbenchMcpEnabled);
	});
	connect(_mcpBtn, &QPushButton::clicked, this, &MainWindow::ShowMcpData);
	OnWorkbenchMcpState(_cfg.workbenchMcp.enabled, false, _cfg.workbenchMcp.port, {});
	connect(_deleteBtn, &QPushButton::clicked, this, &MainWindow::DoDelete);
	connect(_settingsBtn, &QPushButton::clicked, this, &MainWindow::OpenSettings);
	connect(_listBtn, &QPushButton::clicked, this, [this] { SetView(0); });
	connect(_tabsBtn, &QPushButton::clicked, this, [this] { SetView(1); });
	connect(_tagCombo, &QComboBox::currentIndexChanged, this, [this](int) { ApplyFilter(); });
	connect(_versionCombo, &QComboBox::currentIndexChanged, this, [this](int) {
		if (_view != 1 || _versionCombo->signalsBlocked() || !_tagCombo->count()) {
			return;
		}
		const QString tag = _tagCombo->currentData().toString();
		const QString version = _versionCombo->currentData().toString();
		_versionByTag[tag] = version;
		emit RequestStoredVersion(tag, version);
		UpdateCompareColumn();
		UpdateActionButtons();
	});
	connect(_compareCombo, &QComboBox::currentIndexChanged, this, [this](int) {
		if (_view != 1 || _compareCombo->signalsBlocked() || !_tagCombo->count()) {
			return;
		}
		const QString tag = _tagCombo->currentData().toString();
		_compareByTag[tag] = _compareCombo->currentData().toString();
		UpdateCompareColumn();
	});
	connect(_labelRevBtn, &QPushButton::clicked, this, &MainWindow::EditRevisionLabel);

	_thread->start();
	QueueRefresh();
	// Behind the first Refresh and the readiness probes: those decide what the window shows,
	// an update check only decides whether to mention one.
	QTimer::singleShot(4000, this, [this] { emit RequestUpdateCheck(); });

	_refreshTimer = new QTimer(this);
	connect(_refreshTimer, &QTimer::timeout, this, &MainWindow::QueueRefresh);
	_refreshTimer->start(15000);
	auto* logCapTimer = new QTimer(this);
	logCapTimer->setInterval(5000);
	connect(logCapTimer, &QTimer::timeout, this, [] { Log::EnforceCap(); });
	logCapTimer->start();

	SetupTray();
}

MainWindow::~MainWindow() {
	if (_trayIcon) {
		_trayIcon->hide();
	}
	_mgr->RequestStopDepot();
	QVector<Target> analyses;
	for (auto it = _activeOperations.constBegin(); it != _activeOperations.constEnd(); ++it) {
		if (it.value() != "analyze") {
			continue;
		}
		const QStringList parts = it.key().split('\t');
		analyses.push_back({parts.value(0), parts.value(1), parts.value(2)});
	}
	if (!analyses.isEmpty() && _thread->isRunning()) {
		QMetaObject::invokeMethod(_mgr, [this, analyses] { _mgr->StopOperations(analyses); }, Qt::BlockingQueuedConnection);
	}
	_thread->quit();
	// An unbounded wait() here is what leaves the process in Task Manager after Exit: a
	// worker inside a blocking call (a Stop grace window, DepotDownloader, a network
	// fetch) does not see quit() until it returns. Cut it short instead — every
	// persistent write goes through QSaveFile, so no half-written config can survive
	// this, and a zombie is the worse outcome: the single-instance guard would make the
	// next launch silently activate the dead process instead of starting a new one.
	// Not QThread::terminate(): the worker could hold the log mutex, and then the very
	// next log line (including Qt's own during teardown) would deadlock us here.
	if (!_thread->wait(15000)) {
		std::_Exit(0);
	}
}

void MainWindow::closeEvent(QCloseEvent* event) {
	bool sessionEnding = false;
#if QT_CONFIG(sessionmanager)
	sessionEnding = qGuiApp->isSavingSession();
#endif
	if (!_quitting && !sessionEnding && _trayIcon && _trayIcon->isVisible()) {
		SaveUiState();
		hide();
		event->ignore();
		return;
	}
	if (_busy && !_quitting && !sessionEnding) {
		QMessageBox::information(this, "Saving configuration", "Wait for configuration saving to finish before closing the manager.");
		event->ignore();
		return;
	}
	SaveUiState();
	QMainWindow::closeEvent(event);
}

void MainWindow::SetupTray() {
	if (!QSystemTrayIcon::isSystemTrayAvailable()) {
		return;
	}

	_trayIcon = new QSystemTrayIcon(windowIcon(), this);
	_trayIcon->setToolTip(QString("IDA Workbench %1").arg(QCoreApplication::applicationVersion()));

	auto* menu = Ui::Menu(this);
	auto* open = menu->addAction(windowIcon(), "Open IDA Workbench");
	menu->addSeparator();
	auto* exit = menu->addAction(Ui::Icon("logout", Pal::ERROR_COLOR, 18), "Exit");
	open->setIconVisibleInMenu(true);
	exit->setIconVisibleInMenu(true);
	connect(open, &QAction::triggered, this, &MainWindow::ShowFromTray);
	connect(exit, &QAction::triggered, this, &MainWindow::ExitFromTray);
	connect(_trayIcon, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
		if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
			ShowFromTray();
		}
	});
	_trayIcon->setContextMenu(menu);
	_trayIcon->show();
}

void MainWindow::ShowFromTray() {
	showNormal();
	raise();
	activateWindow();
}

void MainWindow::ExitFromTray() {
	if (_busy) {
		ShowFromTray();
		if (!_activeDepotTags.isEmpty()) {
			QMessageBox::information(this, "Depot update in progress", "A depot update is running. Press Stop to cancel it, then exit.");
		} else {
			QMessageBox::information(this, "Saving configuration", "Wait for configuration saving to finish before exiting.");
		}
		return;
	}
	_quitting = true;
	if (_trayIcon) {
		_trayIcon->hide();
	}
	close();
	// Do not lean on quitOnLastWindowClosed: one stray visible dialog would leave the
	// process running with no window left to close it from.
	QCoreApplication::quit();
}

// Persist the log-splitter layout so the log keeps its dragged height next launch.
void MainWindow::SaveUiState() {
	if (!_logSplitter) {
		return;
	}
	StoreUiState("logSplitter", QString::fromLatin1(_logSplitter->saveState().toBase64()));
}

// Offers a new release once per version. "Skip" is remembered in ui-state.json, so that
// version never asks again while the next one still will — a permanent "never check" would
// be a different setting, and nobody asked for one.
void MainWindow::OnUpdateAvailable(const QString& version, const QString& releaseUrl) {
	if (ReadUiState().value("skippedUpdate").toString() == version) {
		OnLog(QString("[update] %1 was skipped earlier — not asking again").arg(version));
		return;
	}
	// Hidden in the tray means the user is not at the window: a modal dialog would ambush
	// them from nowhere. The log keeps the news, and the next launch asks again.
	if (!isVisible()) {
		OnLog(QString("[update] %1 is available — open the window to be asked about it").arg(version));
		return;
	}

	QMessageBox box(this);
	box.setWindowTitle("Update available");
	box.setIcon(QMessageBox::Information);
	box.setText(QString("IDA Workbench %1 is available.").arg(version));
	box.setInformativeText(QString("You are running %1. The release page has the single-file exe;\n"
								   "your configuration and databases are untouched by an update.")
							   .arg(APP_VERSION));
	auto* open = box.addButton("Open release page", QMessageBox::AcceptRole);
	auto* skip = box.addButton(QString("Skip %1").arg(version), QMessageBox::DestructiveRole);
	box.addButton("Later", QMessageBox::RejectRole);
	box.setDefaultButton(open);
	for (QAbstractButton* button : box.buttons()) {
		Ui::ClipRounded(button, 20.0);
	}
	box.exec();

	if (box.clickedButton() == open) {
		QDesktopServices::openUrl(QUrl(releaseUrl));
		OnLog(QString("[update] opened the release page for %1").arg(version));
	} else if (box.clickedButton() == skip) {
		StoreUiState("skippedUpdate", version);
		OnLog(QString("[update] %1 skipped — you will be asked again when a newer one appears").arg(version));
	} else {
		OnLog(QString("[update] %1 postponed until the next launch").arg(version));
	}
}

void MainWindow::RecomputeModel() {
	// Steam tooling appears only once a Steam workspace exists; without one this is a
	// plain binary workbench.
	if (_depotBtn) {
		_depotBtn->setVisible(!_cfg.steamWorkspaces.isEmpty());
	}
	_tags.clear();
	_names.clear();
	for (const Workspace& d : AllWorkspaces(_cfg)) {
		if (!_tags.contains(d.tag)) {
			_tags << d.tag;
		}
	}
	for (const ExtraLib& e : _cfg.extraLibs) {
		if (!_tags.contains(e.tag)) {
			_tags << e.tag;
		}
	}
	for (const Workspace& d : AllWorkspaces(_cfg)) {
		for (const QString& file : d.files) {
			const QString n = QFileInfo(file).completeBaseName();
			if (!n.isEmpty() && !_names.contains(n)) {
				_names << n;
			}
		}
	}
	for (const ExtraLib& e : _cfg.extraLibs) {
		const QString n = QFileInfo(e.path).completeBaseName();
		if (!_names.contains(n)) {
			_names << n;
		}
	}
}

QColor MainWindow::TagColor(const QString& tag) const {
	for (const Workspace& sd : AllWorkspaces(_cfg)) {
		if (sd.tag == tag && !sd.color.trimmed().isEmpty()) {
			return QColor(sd.color.trimmed());
		}
	}
	for (const ExtraLib& e : _cfg.extraLibs) {
		if (e.tag == tag && !e.color.trimmed().isEmpty()) {
			return QColor(e.color.trimmed());
		}
	}
	return Pal::AutoTagBg(tag); // stable colour derived from the tag name
}

bool MainWindow::InstanceExists(const QString& name, const QString& tag) const {
	for (const Workspace& d : AllWorkspaces(_cfg)) {
		if (d.tag == tag) {
			for (const QString& file : d.files) {
				if (QFileInfo(file).completeBaseName() == name) {
					return true;
				}
			}
		}
	}
	for (const ExtraLib& e : _cfg.extraLibs) {
		if (e.tag == tag && QFileInfo(e.path).completeBaseName() == name) {
			return true;
		}
	}
	return false;
}

void MainWindow::BuildTable() {
	// One row per (name, tag) instance, grouped by name so tags sit together.
	_rowOf.clear();
	_table->setRowCount(0); // sorting is handled manually by ApplySort(), never by Qt
	int row = 0;
	for (const QString& name : _names) {
		for (const QString& tag : _tags) {
			if (!InstanceExists(name, tag)) {
				continue;
			}
			_table->insertRow(row);
			auto* sel = new QTableWidgetItem;
			sel->setFlags(Qt::ItemIsUserCheckable | Qt::ItemIsEnabled);
			sel->setTextAlignment(Qt::AlignCenter);
			sel->setCheckState(Qt::Unchecked);
			_table->setItem(row, COL_SEL, sel);
			auto* mod = new QTableWidgetItem(name);
			mod->setIcon(Ui::Icon("deployed_code", Pal::ICON_MUTED, 18));
			mod->setToolTip("Binary: " + name);
			mod->setData(Qt::UserRole, row); // immutable insertion index (sort tiebreak / "off" order)
			_table->setItem(row, COL_MODULE, mod);
			auto* tagIt = new QTableWidgetItem(tag);
			tagIt->setData(Qt::UserRole, TagColor(tag)); // per-tag pill colour
			_table->setItem(row, COL_TAG, tagIt);
			_table->setItem(row, COL_SERVER, new QTableWidgetItem("—"));
			_table->setItem(row, COL_STATUS, new QTableWidgetItem("—"));
			auto* sz = new NumericItem;
			sz->setText("—");
			sz->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
			_table->setItem(row, COL_SIZE, sz);
			auto* sync = new QTableWidgetItem("—");
			sync->setTextAlignment(Qt::AlignCenter);
			sync->setForeground(Pal::ICON_MUTED);
			_table->setItem(row, COL_DELTA, sync);
			auto* ord = new NumericItem; // hidden scratch column for ApplySort()'s rank
			ord->setData(Qt::UserRole, row);
			_table->setItem(row, COL_ORDER, ord);
			_rowOf.insert(RowKey(name, tag), row);
			++row;
		}
	}

	auto* hh = _table->horizontalHeader();
	hh->setSectionResizeMode(COL_SEL, QHeaderView::Fixed);
	hh->setSectionResizeMode(COL_MODULE, QHeaderView::Stretch);
	hh->setSectionResizeMode(COL_TAG, QHeaderView::Fixed);
	hh->setSectionResizeMode(COL_SERVER, QHeaderView::Fixed);
	hh->setSectionResizeMode(COL_STATUS, QHeaderView::Fixed);
	hh->setSectionResizeMode(COL_SIZE, QHeaderView::Fixed);
	hh->setSectionResizeMode(COL_DELTA, QHeaderView::Fixed);
	_table->setColumnWidth(COL_SEL, 56);
	_table->setColumnWidth(COL_TAG, 110);
	_table->setColumnWidth(COL_SERVER, 128);
	_table->setColumnWidth(COL_STATUS, 160);
	_table->setColumnWidth(COL_SIZE, 100);
	_table->setColumnWidth(COL_DELTA, 118); // 104 px content + 14 px overlay scrollbar gutter
	// "Sync" compares each tag's analyzed copy against its own Live source (the same
	// content check that drives "Update available"): in sync / changed / source missing.
	if (auto* dh = _table->horizontalHeaderItem(COL_DELTA)) {
		dh->setText("Sync");
	}

	// Rebuild the bounded workspace dropdown without losing the active tag.
	const QString activeTag = _tagCombo->currentData().toString();
	_tagCombo->blockSignals(true);
	_tagCombo->clear();
	for (const QString& tag : _tags) {
		_tagCombo->addItem(Ui::SwatchIcon(TagColor(tag), 16), tag, tag);
	}
	const int activeIndex = _tagCombo->findData(activeTag);
	_tagCombo->setCurrentIndex(activeIndex >= 0 ? activeIndex : 0);
	_tagCombo->blockSignals(false);
	_table->setColumnHidden(COL_TAG, _view == 1);
	_table->setColumnHidden(COL_ORDER, true); // internal sort-rank scratch column
	_rowState.clear();						  // refilled by the next Refresh (keyed by name/tag)
	ApplySort();							  // re-apply the active column sort to the new rows
	RebuildRowOf();							  // capture positions after the reorder
	UpdateSortHeaders();
	ApplyFilter();
	_table->scrollToTop();
}

// Rebuild the (name,tag) -> visual-row map. Called after a sort (or table rebuild)
// reorders rows so status updates still target the right row.
void MainWindow::RebuildRowOf() {
	_rowOf.clear();
	for (int r = 0; r < _table->rowCount(); ++r) {
		auto* mod = _table->item(r, COL_MODULE);
		auto* tag = _table->item(r, COL_TAG);
		if (mod && tag) {
			_rowOf.insert(RowKey(mod->text(), tag->text()), r);
		}
	}
}

// Header click: cycle one column through off -> ascending -> descending -> off.
// Columns already active stay active, so several can be combined into one sort;
// removing the last one restores the original (insertion) order.
void MainWindow::CycleSort(int column) {
	if (column == COL_SEL || column == COL_ORDER) {
		return; // checkbox / hidden scratch aren't sortable
	}
	int at = -1;
	for (int i = 0; i < _sortKeys.size(); ++i) {
		if (_sortKeys[i].first == column) {
			at = i;
			break;
		}
	}
	if (at < 0) {
		_sortKeys.append({column, Qt::AscendingOrder}); // new key: least-significant (first click stays primary)
	} else if (_sortKeys[at].second == Qt::AscendingOrder) {
		_sortKeys[at].second = Qt::DescendingOrder;
	} else {
		_sortKeys.remove(at); // third click drops this column from the sort
	}
	ApplySort();
	RebuildRowOf();
	UpdateSortHeaders();
	ApplyFilter();
	UpdateActionButtons();
}

// Reorder the rows by the active sort keys (earlier keys win; ties fall back to
// insertion order). The multi-key comparison is done here, then the resulting
// rank is written into the hidden COL_ORDER column and sortItems does the physical
// move so whole rows (checkstate, colours, tooltips) travel together.
void MainWindow::ApplySort() {
	const int n = _table->rowCount();
	if (n == 0) {
		return;
	}
	auto insIdx = [this](int row) {
		const auto* it = _table->item(row, COL_MODULE);
		return it ? it->data(Qt::UserRole).toInt() : row;
	};
	auto cellCmp = [this](int a, int b, int col) -> int {
		const auto* ia = _table->item(a, col);
		const auto* ib = _table->item(b, col);
		if (!ia || !ib) {
			return 0;
		}
		if (col == COL_SIZE) { // numeric columns sort by their UserRole key
			const qlonglong va = ia->data(Qt::UserRole).toLongLong();
			const qlonglong vb = ib->data(Qt::UserRole).toLongLong();
			return va < vb ? -1 : (va > vb ? 1 : 0);
		}
		return QString::compare(ia->text(), ib->text(), Qt::CaseInsensitive);
	};
	QVector<int> order(n);
	std::iota(order.begin(), order.end(), 0);
	std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
		for (const auto& k : _sortKeys) {
			const int c = cellCmp(a, b, k.first);
			if (c != 0) {
				return k.second == Qt::AscendingOrder ? c < 0 : c > 0;
			}
		}
		return insIdx(a) < insIdx(b); // stable fallback: original insertion order
	});
	for (int rank = 0; rank < n; ++rank) {
		_table->item(order[rank], COL_ORDER)->setData(Qt::UserRole, rank);
	}
	_table->sortItems(COL_ORDER, Qt::AscendingOrder);
}

// No sort arrow: the header text tone alone signals each column's state.
void MainWindow::UpdateSortHeaders() {
	for (int col = 0; col < _table->columnCount(); ++col) {
		auto* h = _table->horizontalHeaderItem(col);
		if (!h) {
			continue;
		}
		QColor tone = Pal::SORT_INACTIVE;
		for (const auto& k : _sortKeys) {
			if (k.first == col) {
				tone = (k.second == Qt::AscendingOrder) ? Pal::SORT_ASC : Pal::SORT_DESC;
				break;
			}
		}
		h->setForeground(tone);
	}
}

void MainWindow::UpdateRowSelection(int row) {
	if (row < 0 || row >= _table->rowCount()) {
		return;
	}
	const auto* selector = _table->item(row, COL_SEL);
	const QColor background = selector && selector->checkState() == Qt::Checked ? Pal::ROW_SELECTED : QColor(Qt::transparent);
	for (int col = 0; col < _table->columnCount(); ++col) {
		if (auto* item = _table->item(row, col)) {
			item->setBackground(background);
		}
	}
}

void MainWindow::ShowLibraryContextMenu(const QPoint& position) {
	const QModelIndex index = _table->indexAt(position);
	if (!index.isValid()) {
		return;
	}

	const bool clickedAlreadySelected = _table->item(index.row(), COL_SEL)->checkState() == Qt::Checked;
	if (!clickedAlreadySelected) {
		QSignalBlocker blocker(_table);
		for (int row = 0; row < _table->rowCount(); ++row) {
			if (auto* selector = _table->item(row, COL_SEL)) {
				selector->setCheckState(row == index.row() ? Qt::Checked : Qt::Unchecked);
			}
			UpdateRowSelection(row);
		}
	}
	UpdateActionButtons();

	QMenu* menu = Ui::Menu(this);
	menu->setToolTipsVisible(true); // a greyed command must still be able to say why
	auto addCommand = [menu](const QString& icon, const QString& text, QPushButton* source, auto handler) {
		QAction* action = menu->addAction(Ui::Icon(icon, source->isEnabled() ? Pal::PRIMARY : Pal::ICON_MUTED, 18), text);
		action->setEnabled(source->isEnabled());
		action->setToolTip(source->toolTip());
		QObject::connect(action, &QAction::triggered, menu, handler);
	};
	addCommand("play_arrow", "Open MCP", _startBtn, [this] { DoStart(); });
	addCommand("open_in_new", "Open IDA", _openIdaBtn, [this] { DoOpenIda(); });
	addCommand("autorenew", "Analyze", _analyzeBtn, [this] { DoAnalyze(); });
	addCommand("swap_horiz", "Replace", _replaceBtn, [this] { DoReplace(); });
	if (!_cfg.steamWorkspaces.isEmpty()) {
		addCommand("download", "Depot update", _depotBtn, [this] { DoDepotUpdate(); });
	}
	addCommand("stop", _stopBtn->text(), _stopBtn, [this] { DoStop(); });
	menu->addSeparator();
	{
		QAction* copyPath = menu->addAction(Ui::Icon("content_copy", Pal::ON_SURFACE_VARIANT, 18), "Copy database path");
		QObject::connect(copyPath, &QAction::triggered, menu, [this] {
			const QVector<Workspace> workspaces = AllWorkspaces(_cfg);
			QStringList paths;
			for (const Target& target : SelectedTargets()) {
				if (const auto instance = ResolveInstance(workspaces, _cfg.extraLibs, target)) {
					paths << QDir::toNativeSeparators(QFileInfo(DatabaseInput(instance->binary)).absoluteFilePath());
				}
			}
			if (!paths.isEmpty()) {
				QApplication::clipboard()->setText(paths.join('\n'));
				OnLog(QString("[copy] copied %1 database path(s) to clipboard").arg(paths.size()));
			}
		});
	}
	menu->addSeparator();
	addCommand("delete", "Delete from workbench", _deleteBtn, [this] { DoDelete(); });
	menu->exec(_table->viewport()->mapToGlobal(position));
	menu->deleteLater();
}

void MainWindow::QueueRefresh() {
	if (_busy || _refreshPending) {
		return;
	}
	_refreshPending = true;
	emit RequestRefresh();
}

int MainWindow::RefreshIntervalMs() const {
	// Refresh open and pending databases more often,
	// relaxed when idle.
	return (_anyServerUp || !_startingClocks.isEmpty()) ? 4000 : 15000;
}

// One 60 ms timer both spins the arrow and ticks the elapsed counters; run it iff
// something is animating (Analyzing…, Starting…, or Downloading…), stop it otherwise.
void MainWindow::UpdateSpinTimer() {
	const bool active = !_analyzeClocks.isEmpty() || !_startingClocks.isEmpty() || !_activeDepotTags.isEmpty();
	if (active && !_spinTimer->isActive()) {
		_spinSec = -1; // force the counters to repaint on the next tick
		_spinTimer->start();
	} else if (!active && _spinTimer->isActive()) {
		_spinTimer->stop();
		_table->viewport()->update();
	}
}

void MainWindow::SetView(int mode) {
	if (mode == 0) {
		for (auto it = _versionByTag.begin(); it != _versionByTag.end(); ++it) {
			if (!it.value().isEmpty()) {
				emit RequestStoredVersion(it.key(), QString());
			}
		}
		_versionByTag.clear();
	}
	_view = mode;
	_stack->setCurrentWidget(_mainPage);
	UpdateSegmented(mode);
	_tabsRow->setVisible(mode == 1);
	_table->setColumnHidden(COL_TAG, mode == 1); // tag is redundant inside a per-tag tab
	ApplyFilter();
}

void MainWindow::UpdateSegmented(int active) {
	QPushButton* segs[3] = {_listBtn, _tabsBtn, _settingsBtn};
	const char* names[3] = {"list", "tab", "settings"};
	for (int i = 0; i < 3; ++i) {
		const bool on = (i == active);
		segs[i]->setProperty("variant", on ? "tonal" : "text");
		// active segment shows a check mark (like the M3 mock); others show their own icon
		segs[i]->setIcon(Ui::Icon(on ? "check" : names[i], on ? Pal::SEG_ACTIVE : Pal::SEG_INACTIVE, 18));
		segs[i]->style()->unpolish(segs[i]);
		segs[i]->style()->polish(segs[i]);
	}
}

void MainWindow::ApplyFilter() {
	if (_view == 0) { // list: show everything
		for (int i = 0; i < _table->rowCount(); ++i) {
			_table->setRowHidden(i, false);
		}
		UpdateCompareColumn();
		UpdateActionButtons();
		return;
	}
	const QString tag = _tagCombo->currentData().toString();
	for (int i = 0; i < _table->rowCount(); ++i) {
		_table->setRowHidden(i, _table->item(i, COL_TAG)->text() != tag);
	}
	_table->scrollToTop();
	UpdateVersionSelector();
	UpdateActionButtons();
}

void MainWindow::UpdateVersionSelector() {
	if (!_versionCombo) {
		return;
	}
	if (!_tagCombo->count()) {
		_versionCombo->blockSignals(true);
		_versionCombo->clear();
		_versionCombo->addItem("No workspace", QString());
		_versionCombo->setEnabled(false);
		_versionCombo->blockSignals(false);
		if (_compareCombo) {
			_compareCombo->blockSignals(true);
			_compareCombo->clear();
			_compareCombo->addItem("Off", QStringLiteral("__source__"));
			_compareCombo->setEnabled(false);
			_compareCombo->blockSignals(false);
		}
		if (_labelRevBtn) {
			_labelRevBtn->setEnabled(false);
		}
		return;
	}
	const QString tag = _tagCombo->currentData().toString();
	const Workspace* activeWs = nullptr;
	const QVector<Workspace> allWs = AllWorkspaces(_cfg);
	for (const Workspace& workspace : allWs) {
		if (workspace.tag == tag) {
			activeWs = &workspace;
			break;
		}
	}
	const bool isWorkspace = activeWs != nullptr;
	const bool steam = isWorkspace && activeWs->depot.enabled;
	const QString output = isWorkspace ? activeWs->output : QString();
	const QString currentManifest = steam ? activeWs->depot.manifest : QString();
	const QString versionFile = steam ? DepotLayoutFor(activeWs->depot).versionFile : QString();

	_versionCombo->setEnabled(!_busy && isWorkspace);
	if (_compareCombo) {
		_compareCombo->setEnabled(!_busy && isWorkspace);
	}
	if (_labelRevBtn) {
		_labelRevBtn->setEnabled(!_busy && isWorkspace);
	}
	if (_versionField) {
		_versionField->setTitle(steam ? "Manifest" : "Revision");
	}
	const QString selected = _versionByTag.value(tag);
	// Desired items: Current plus every stored revision or manifest.
	QStringList wanted{QString()};
	if (!output.isEmpty() && steam) {
		QStringList manifests = QDir(output).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed);
		manifests.erase(std::remove_if(manifests.begin(), manifests.end(), [&currentManifest](const QString& name) {
							return name == currentManifest || !QRegularExpression("^[0-9]+$").match(name).hasMatch();
						}),
						manifests.end());
		struct ManifestOrder {
			QVersionNumber patch;
			qlonglong server = -1;
		};
		QHash<QString, ManifestOrder> order;
		for (const QString& manifest : versionFile.isEmpty() ? QStringList{} : manifests) {
			QString patch;
			QString server;
			ReadSteamVersions(QDir(output).filePath(manifest + "/" + versionFile), &patch, &server);
			bool ok = false;
			const qlonglong serverNumber = server.toLongLong(&ok);
			order.insert(manifest, {QVersionNumber::fromString(patch), ok ? serverNumber : -1});
		}
		std::sort(manifests.begin(), manifests.end(), [&order](const QString& a, const QString& b) {
			const ManifestOrder left = order.value(a);
			const ManifestOrder right = order.value(b);
			const int patch = QVersionNumber::compare(left.patch, right.patch);
			if (patch != 0) {
				return patch > 0;
			}
			if (left.server != right.server) {
				return left.server > right.server;
			}
			return a > b;
		});
		wanted += manifests;
	} else if (!output.isEmpty()) {
		QDir dir(QDir(output).filePath("revisions"));
		QStringList revisions = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed);
		wanted += revisions;
	}
	QStringList wantedLabels;
	for (const QString& rev : wanted) {
		wantedLabels << (isWorkspace ? Revisions::PrettyLabel(*activeWs, rev) : QStringLiteral("Current"));
	}
	// OnStatus polls this every refresh; only rebuild when the revision set or labels
	// actually changed, so an open dropdown is not torn down.
	QStringList currentIds;
	QStringList currentLabels;
	for (int i = 0; i < _versionCombo->count(); ++i) {
		currentIds << _versionCombo->itemData(i).toString();
		currentLabels << _versionCombo->itemText(i);
	}
	if (currentIds != wanted || currentLabels != wantedLabels) {
		_versionCombo->blockSignals(true);
		_versionCombo->clear();
		for (int i = 0; i < wanted.size(); ++i) {
			_versionCombo->addItem(wantedLabels[i], wanted[i]);
		}
		_versionCombo->blockSignals(false);
	}
	const int index = _versionCombo->findData(selected);
	if (index != _versionCombo->currentIndex()) {
		_versionCombo->blockSignals(true);
		_versionCombo->setCurrentIndex(index >= 0 ? index : 0);
		_versionCombo->blockSignals(false);
	}

	if (_compareCombo) {
		QStringList cmpIds{QStringLiteral("__source__")};
		QStringList cmpLabels{steam ? QStringLiteral("Off") : QStringLiteral("Live source")};
		for (int i = 0; i < wanted.size(); ++i) {
			cmpIds << (wanted[i].isEmpty() ? QStringLiteral("__current__") : wanted[i]);
			cmpLabels << wantedLabels[i];
		}
		QStringList existingCmpIds;
		QStringList existingCmpLabels;
		for (int i = 0; i < _compareCombo->count(); ++i) {
			existingCmpIds << _compareCombo->itemData(i).toString();
			existingCmpLabels << _compareCombo->itemText(i);
		}
		if (existingCmpIds != cmpIds || existingCmpLabels != cmpLabels) {
			_compareCombo->blockSignals(true);
			_compareCombo->clear();
			for (int i = 0; i < cmpIds.size(); ++i) {
				_compareCombo->addItem(cmpLabels[i], cmpIds[i]);
			}
			_compareCombo->blockSignals(false);
		}
		const QString savedCmp = _compareByTag.value(tag, QStringLiteral("__source__"));
		const int cmpIdx = _compareCombo->findData(savedCmp);
		if (cmpIdx != _compareCombo->currentIndex()) {
			_compareCombo->blockSignals(true);
			_compareCombo->setCurrentIndex(cmpIdx >= 0 ? cmpIdx : 0);
			_compareCombo->blockSignals(false);
		}
	}
	UpdateCompareColumn();
}

void MainWindow::UpdateCompareColumn() {
	if (!_table || !_table->horizontalHeaderItem(COL_DELTA)) {
		return;
	}
	const QString tag = (_view == 1 && _tagCombo && _tagCombo->count() > 0) ? _tagCombo->currentData().toString() : QString();
	const QString cmpSelection = (_view == 1 && _compareCombo && !tag.isEmpty()) ? _compareCombo->currentData().toString() : QStringLiteral("__source__");
	if (tag.isEmpty() || cmpSelection.isEmpty() || cmpSelection == "__source__") {
		_table->horizontalHeaderItem(COL_DELTA)->setText("Sync");
		return;
	}

	const QVector<Workspace> allWs = AllWorkspaces(_cfg);
	const Workspace* ws = nullptr;
	for (const Workspace& candidate : allWs) {
		if (candidate.tag == tag) {
			ws = &candidate;
			break;
		}
	}
	if (!ws) {
		_table->horizontalHeaderItem(COL_DELTA)->setText("Sync");
		return;
	}

	const QString activeRev = ActiveRevision(tag);
	const QString baseRev = (cmpSelection == "__current__") ? QString() : cmpSelection;
	const QString activeLabel = Revisions::PrettyLabel(*ws, activeRev);
	const QString baseLabel = Revisions::PrettyLabel(*ws, baseRev);
	_table->horizontalHeaderItem(COL_DELTA)->setText("Diff");

	int diffCount = 0;
	for (int row = 0; row < _table->rowCount(); ++row) {
		if (_table->item(row, COL_TAG)->text() != tag) {
			continue;
		}
		const QString module = _table->item(row, COL_MODULE)->text();
		const auto curInst = ResolveInstance(allWs, _cfg.extraLibs, {tag, module, activeRev});
		const auto baseInst = ResolveInstance(allWs, _cfg.extraLibs, {tag, module, baseRev});
		auto* deltaItem = _table->item(row, COL_DELTA);
		if (!curInst || !baseInst) {
			deltaItem->setText("—");
			deltaItem->setToolTip(QString());
			continue;
		}
		const bool curExists = QFile::exists(curInst->binary);
		const bool baseExists = QFile::exists(baseInst->binary);
		QString label;
		QStringList tipLines;
		tipLines << QString("%1 @ %2").arg(module, tag);
		tipLines << QString("Viewing: %1").arg(activeLabel);
		tipLines << QString("Compared to: %1").arg(baseLabel);

		if (!curExists && !baseExists) {
			label = "missing";
			tipLines << "Result: binary missing in both revisions.";
		} else if (curExists && !baseExists) {
			label = "added";
			++diffCount;
			tipLines << QString("Result: present only in %1 (%2).").arg(activeLabel, FormatMegabytes(QFileInfo(curInst->binary).size()));
		} else if (!curExists && baseExists) {
			label = "removed";
			++diffCount;
			tipLines << QString("Result: missing here; present in %1 (%2).").arg(baseLabel, FormatMegabytes(QFileInfo(baseInst->binary).size()));
		} else {
			const QString curHash = Revisions::FileSha256(curInst->binary);
			const QString baseHash = Revisions::FileSha256(baseInst->binary);
			const qint64 curSize = QFileInfo(curInst->binary).size();
			const qint64 baseSize = QFileInfo(baseInst->binary).size();
			const qint64 deltaBytes = curSize - baseSize;
			if (curHash == baseHash) {
				label = "unchanged";
				tipLines << QString("Result: identical binary (SHA-256 %1…).").arg(curHash.left(12));
			} else {
				label = "changed";
				++diffCount;
				const QString sign = deltaBytes >= 0 ? "+" : "-";
				tipLines << QString("Result: binary differs (%1%2)").arg(sign, FormatMegabytes(qAbs(deltaBytes)));
				tipLines << QString("Viewing SHA-256: %1… (%2)").arg(curHash.left(12), FormatMegabytes(curSize));
				tipLines << QString("Compare SHA-256: %1… (%2)").arg(baseHash.left(12), FormatMegabytes(baseSize));
			}
			const Revisions::PeMetadata curPe = Revisions::ReadPeMetadata(curInst->binary);
			const Revisions::PeMetadata basePe = Revisions::ReadPeMetadata(baseInst->binary);
			if (!curPe.fileVersion.isEmpty() || !basePe.fileVersion.isEmpty()) {
				tipLines << QString("FileVersion: %1 vs %2")
								.arg(curPe.fileVersion.isEmpty() ? QStringLiteral("—") : curPe.fileVersion,
									 basePe.fileVersion.isEmpty() ? QStringLiteral("—") : basePe.fileVersion);
			}
			if (!curPe.peTimestamp.isEmpty() || !basePe.peTimestamp.isEmpty()) {
				tipLines << QString("Compile time: %1 vs %2")
								.arg(curPe.peTimestamp.isEmpty() ? QStringLiteral("—") : curPe.peTimestamp,
									 basePe.peTimestamp.isEmpty() ? QStringLiteral("—") : basePe.peTimestamp);
			}
		}
		deltaItem->setText(label);
		deltaItem->setToolTip(tipLines.join('\n'));
	}
	if (_statDiffer) {
		_statDiffer->setText(QString("%1 differ vs compare").arg(diffCount));
	}
}

void MainWindow::EditRevisionLabel() {
	if (_busy || _view != 1 || !_tagCombo || !_tagCombo->count()) {
		return;
	}
	const QString tag = _tagCombo->currentData().toString();
	const QString revision = ActiveRevision(tag);
	const QVector<Workspace> allWs = AllWorkspaces(_cfg);
	const Workspace* ws = nullptr;
	for (const Workspace& candidate : allWs) {
		if (candidate.tag == tag) {
			ws = &candidate;
			break;
		}
	}
	if (!ws) {
		return;
	}
	const QString revRoot = Revisions::RootPath(*ws, revision);
	const Revisions::RevisionMeta currentMeta = Revisions::LoadMeta(revRoot);

	QDialog dialog(this);
	dialog.setWindowTitle("Label revision");
	dialog.resize(460, 260);
	auto* root = new QVBoxLayout(&dialog);
	root->setContentsMargins(20, 20, 20, 20);
	root->setSpacing(12);
	root->addWidget(Ui::Hint(QString("Tag: %1 · Revision: %2")
								 .arg(tag, revision.isEmpty() ? (ws->depot.enabled && !ws->depot.manifest.isEmpty() ? ws->depot.manifest : QStringLiteral("Current")) : revision)));
	auto* labelEdit = new QLineEdit(currentMeta.label);
	labelEdit->setPlaceholderText("e.g. v2.4.0 or Pre-update baseline");
	root->addWidget(Ui::Field("Label", labelEdit));
	auto* notesEdit = new QPlainTextEdit(currentMeta.notes);
	notesEdit->setPlaceholderText("Optional notes about changes in this build…");
	notesEdit->setFixedHeight(84);
	root->addWidget(Ui::Field("Notes", notesEdit));
	auto* buttons = new QHBoxLayout;
	buttons->addStretch();
	auto* cancelBtn = Ui::Button("Cancel", "text");
	auto* saveBtn = Ui::Button("Save");
	buttons->addWidget(cancelBtn);
	buttons->addWidget(saveBtn);
	root->addLayout(buttons);
	connect(cancelBtn, &QPushButton::clicked, &dialog, &QDialog::reject);
	connect(saveBtn, &QPushButton::clicked, &dialog, &QDialog::accept);
	if (dialog.exec() == QDialog::Accepted) {
		emit RequestLabelRevision(tag, revision, labelEdit->text(), notesEdit->toPlainText());
	}
}

void MainWindow::OnWorkbenchMcpState(bool enabled, bool running, int port, const QString& error) {
	_workbenchMcpEnabled = enabled;
	_workbenchMcpRunning = running;
	_workbenchMcpPort = port > 0 ? port : WorkbenchMcpServer::DEFAULT_PORT;
	_workbenchMcpError = error;
	if (!_workbenchMcpBtn) {
		return;
	}
	const QString url = WorkbenchMcpServer::UrlForPort(_workbenchMcpPort);
	if (running) {
		_workbenchMcpBtn->setText("MCP · on");
		_workbenchMcpBtn->setIcon(Ui::Icon("check_circle", Pal::OK_GREEN, 18, true));
		_workbenchMcpBtn->setToolTip(QString("Built-in Workbench MCP server is running at %1\nClick to turn off.").arg(url));
	} else if (enabled && !error.isEmpty()) {
		_workbenchMcpBtn->setText("MCP · error");
		_workbenchMcpBtn->setIcon(Ui::Icon("close", Pal::ERROR_COLOR, 18));
		_workbenchMcpBtn->setToolTip(QString("Built-in Workbench MCP failed to listen on %1:\n%2\nClick to turn off, or change the port in Settings.").arg(url, error));
	} else if (enabled) {
		_workbenchMcpBtn->setText("MCP · starting");
		_workbenchMcpBtn->setIcon(Ui::Icon("hub", Pal::PRIMARY, 18));
		_workbenchMcpBtn->setToolTip(QString("Starting built-in Workbench MCP server at %1…").arg(url));
	} else {
		_workbenchMcpBtn->setText("MCP · off");
		_workbenchMcpBtn->setIcon(Ui::Icon("hub", Pal::ICON_MUTED, 18));
		_workbenchMcpBtn->setToolTip(QString("Built-in Workbench MCP server is disabled (%1)\nClick to turn on.").arg(url));
	}
}

void MainWindow::OnStatus(const QVector<LibRow>& rows) {
	_refreshPending = false;
	if (_refreshSpinTimer && _refreshSpinTimer->isActive()) { // Refresh finished
		_refreshSpinTimer->stop();
		_refreshBtn->setIcon(Ui::Icon("refresh", Pal::ON_SURFACE_VARIANT, 20));
	}
	int up = 0;
	int need = 0;
	int diff = 0;
	for (const LibRow& r : rows) {
		for (int t = 0; t < r.cells.size() && t < _tags.size(); ++t) {
			const QString rk = RowKey(r.name, _tags[t]);
			const int i = _rowOf.value(rk, -1);
			if (i < 0) {
				continue;
			}
			const Cell& c = r.cells[t];
			if (c.up) {
				++up;
			}
			if (c.srcDiff) {
				++diff;
			}
			if (c.state == "Not analyzed" || c.state == "Re-analyze" || c.state == "Update available") {
				++need;
			}

			const bool starting = c.opening;
			if (starting && !_startingClocks.contains(rk)) { _startingClocks[rk].start(); }
			if (!starting) { _startingClocks.remove(rk); }
			const Target visibleTarget{_tags[t], r.name, ActiveRevision(_tags[t])};
			const QString operation = _activeOperations.value(TargetKey(visibleTarget));
			const bool analyzing = operation == "analyze" || _analyzeClocks.contains(TargetKey(visibleTarget));
			const bool depotUpdating = _activeDepotTags.contains(_tags[t]);

			_table->item(i, COL_SERVER)->setText(c.present ? (c.owned ? "attached" : c.up ? "shared" :
																							"closed") :
															 "—");
			_table->item(i, COL_SERVER)->setToolTip(c.up ? "IDA Nexus · " + c.backend + " · " + c.instanceId : "No open database");
			auto* stItem = _table->item(i, COL_STATUS);
			if (depotUpdating) {
				stItem->setText("Downloading…");
				stItem->setToolTip(QString("%1\nStatus: DepotDownloader is updating this workspace.").arg(_tags[t]));
			} else if (c.up && c.backend == "gui") {
				stItem->setText("Open in IDA");
				stItem->setToolTip(QString("%1 @ %2\nStatus: Open in IDA - close that window before modifying this database.")
									   .arg(r.name, _tags[t]));
			} else if (analyzing) {
				const qint64 elapsed = _analyzeClocks.contains(TargetKey(visibleTarget)) ?
										   _analyzeClocks[TargetKey(visibleTarget)].elapsed() :
										   0;
				stItem->setText("Analyzing… " + FormatElapsed(elapsed));
				stItem->setToolTip(QString("%1 @ %2\nStatus: Analyzing…").arg(r.name, _tags[t]));
			} else if (starting) {
				stItem->setText(PendingLabel(c.owned, _startingClocks[rk].elapsed()));
				stItem->setToolTip(QString("%1 @ %2\nStatus: %3 — IDA Nexus is %4 this database. "
										   "Large databases can take time; Release detaches when the pending open finishes.")
									   .arg(r.name, _tags[t], c.owned ? "Releasing…" : "Opening…", c.owned ? "releasing" : "opening"));
			} else {
				stItem->setText(c.present ? c.state : "—");
				stItem->setToolTip(c.present ? c.tip : QString());
			}
			const qint64 eff = (c.size >= 0) ? c.size : c.srcSize;
			auto* szItem = _table->item(i, COL_SIZE);
			szItem->setText(eff >= 0 ? FormatMegabytes(eff) : "—");
			szItem->setData(Qt::UserRole, eff >= 0 ? eff : 0); // numeric sort key
			// Sync column: needs both a local copy and a live source to compare.
			const bool comparable = c.size >= 0 && c.srcSize >= 0;
			_table->item(i, COL_DELTA)->setText(!c.sourceConfigured ? QStringLiteral("—") : !comparable ? QStringLiteral("source missing") :
																						c.srcDiff		? QStringLiteral("changed") :
																										  QStringLiteral("in sync"));

			RowState rs;
			rs.present = c.present;
			rs.up = c.up;
			rs.owned = c.owned;
			rs.backend = c.backend;
			rs.hasDb = c.hasDb;
			rs.localBin = (c.size >= 0);
			rs.srcBin = (c.srcSize >= 0);
			rs.starting = starting;
			rs.analyzing = analyzing;
			_rowState[rk] = rs;
		}
	}
	_statServers->setText(QString("%1 databases open").arg(up));
	_statNeed->setText(QString("%1 need re-Analyze").arg(need));
	_statDiffer->setText(QString("%1 differ from source").arg(diff));
	ApplySort();	// re-apply the active sort with the new data
	RebuildRowOf(); // rows may have moved
	// setRowHidden flags are bound to row indices, not items: a sort that moved
	// rows leaves them on the wrong rows, which could hide a selected running row
	// and wrongly disable its actions. Re-apply the per-tag filter (no scroll).
	if (_view == 1) {
		const QString tag = _tagCombo->currentData().toString();
		for (int i = 0; i < _table->rowCount(); ++i) {
			_table->setRowHidden(i, _table->item(i, COL_TAG)->text() != tag);
		}
	}
	UpdateActionButtons();
	if (_view == 1) {
		UpdateVersionSelector(); // reflect newly stored revisions or manifests
	}
	UpdateSpinTimer(); // an Opening… row may have just resolved (attached / failed)

	// While a database is open — or an open/release is pending — we poll briskly so a
	// change (another client's lease, or a user-closed IDA) shows within a few seconds.
	_anyServerUp = (up > 0);
	if (_refreshTimer && !_busy && _stack && _stack->currentWidget() == _mainPage) {
		const int want = RefreshIntervalMs();
		if (_refreshTimer->interval() != want) {
			_refreshTimer->start(want);
		}
	}
}

void MainWindow::OnAnalyzeStarted(const Target& target) {
	const QString key = TargetKey(target);
	_analyzeClocks[key].start();
	const int row = ActiveRevision(target.tag) == target.revision ? _rowOf.value(RowKey(target.name, target.tag), -1) : -1;
	if (row < 0) {
		UpdateSpinTimer();
		return;
	}
	if (auto* it = _table->item(row, COL_STATUS)) {
		it->setText("Analyzing… 0:00");
		it->setToolTip(QString("%1 @ %2\nStatus: Analyzing… — idat is disassembling the binary. "
							   "Large DLLs can take a few minutes; the database cannot be opened until it finishes.")
						   .arg(target.name, target.tag));
	}
	UpdateSpinTimer(); // one timer spins + times every Analyzing… / Opening… cell
	_table->viewport()->update();
}

void MainWindow::OnAnalyzeFinished(const Target& target, bool ok) {
	// Reflect this library immediately; its own Refresh refines the filesystem state.
	_analyzeClocks.remove(TargetKey(target));
	const int row = ActiveRevision(target.tag) == target.revision ? _rowOf.value(RowKey(target.name, target.tag), -1) : -1;
	if (row < 0) {
		return;
	}
	if (auto* it = _table->item(row, COL_STATUS)) {
		it->setText(ok ? "Ready" : "Re-analyze");
		it->setToolTip(QString("%1 @ %2\nStatus: %3").arg(target.name, target.tag, ok ? "Ready — freshly analyzed" : "Analysis failed — see the log"));
	}
	_table->viewport()->update();
}

void MainWindow::OnOperationChanged(const Target& target, const QString& operation, bool active) {
	// Pending opens/releases reach the row through Cell::opening; only analysis needs the
	// row state updated here, before the next status snapshot arrives.
	const QString key = TargetKey(target);
	if (active) {
		_activeOperations.insert(key, operation);
	} else {
		_activeOperations.remove(key);
	}
	if (operation == "analyze" && ActiveRevision(target.tag) == target.revision) {
		_rowState[RowKey(target.name, target.tag)].analyzing = active;
	}
	UpdateActionButtons();
}

void MainWindow::OnWorkspaceOperationChanged(const QString& tag, const QString&, bool active) {
	if (active) {
		_activeDepotTags.insert(tag);
	} else {
		_activeDepotTags.remove(tag);
	}
	if (active) {
		for (int row = 0; row < _table->rowCount(); ++row) {
			if (_table->item(row, COL_TAG)->text() == tag) {
				_table->item(row, COL_STATUS)->setText("Downloading…");
			}
		}
	}
	UpdateSpinTimer();
	// DoDepotUpdate takes the busy lock when it issues the request, and the worker
	// saves the config only when a manifest actually changed — so ConfigSaveFinished
	// cannot be relied on to release it. This signal is the one guaranteed end of the
	// operation: an update that changed nothing must still hand the toolbar back.
	const bool depotFinished = !active && _activeDepotTags.isEmpty();
	OnBusy(depotFinished ? false : _busy); // re-applies the locks; a live depot keeps Stop enabled
}

// Infer a canonical log level from the worker's message prefix so the file reads
// as a proper log (the panel keeps the raw text either way).
static Log::Level InferLogLevel(const QString& m) {
	if (m.startsWith("[fail]") || m.startsWith("[refused]") || m.contains("failed") || m.contains("cannot ") || m.contains("rejected")) {
		return Log::Level::Error;
	}
	if (m.startsWith("[warn]") || m.startsWith("[skip]") || m.startsWith("[stopped]")) {
		return Log::Level::Warn;
	}
	return Log::Level::Info;
}

void MainWindow::OnLog(const QString& msg) {
	Log::Write(InferLogLevel(msg), msg); // everything the panel shows is persisted to the file
	_log->appendPlainText(msg);
}

void MainWindow::OnBusy(bool busy) {
	_busy = busy;
	if (!busy && _spinTimer) {
		UpdateSpinTimer();
	}
	if (busy && _refreshSpinTimer && _refreshSpinTimer->isActive()) { // op preempts a Refresh
		_refreshSpinTimer->stop();
		_refreshBtn->setIcon(Ui::Icon("refresh", Pal::ON_SURFACE_VARIANT, 20));
	}
	if (busy) {
		// Config save/import is transactional and briefly locks the whole editor.
		_startBtn->setEnabled(false);
		_openIdaBtn->setEnabled(false);
		_analyzeBtn->setEnabled(false);
		_replaceBtn->setEnabled(false);
		_depotBtn->setEnabled(false);
		if (_deleteBtn) {
			_deleteBtn->setEnabled(false); // UpdateActionButtons skips while busy
		}
		// A depot update holds the lock for its whole run (minutes), so Stop stays live
		// there — cancelling DepotDownloader is the only way out of a stuck download.
		_stopBtn->setEnabled(!_activeDepotTags.isEmpty());
	}
	if (_refreshBtn) {
		_refreshBtn->setEnabled(!busy);
	}
	if (_addBinBtn) {
		_addBinBtn->setEnabled(!busy);
	}
	if (_versionCombo) {
		_versionCombo->setEnabled(!busy && _tagCombo && _tagCombo->count() > 0);
	}
	if (_compareCombo) {
		_compareCombo->setEnabled(!busy && _tagCombo && _tagCombo->count() > 0);
	}
	if (_labelRevBtn) {
		_labelRevBtn->setEnabled(!busy && _tagCombo && _tagCombo->count() > 0);
	}
	if (_tagCombo) {
		_tagCombo->setEnabled(!busy);
	}
	if (_table) {
		static_cast<SelectHeader*>(_table->horizontalHeader())->SetSelectionEnabled(!busy);
	}
	if (_workbenchMcpBtn) {
		_workbenchMcpBtn->setEnabled(!busy);
	}
	if (_mcpBtn) {
		_mcpBtn->setEnabled(!busy);
	}
	if (_settingsBtn) {
		_settingsBtn->setEnabled(!busy);
	}
	if (_listBtn) {
		_listBtn->setEnabled(!busy);
	}
	if (_tabsBtn) {
		_tabsBtn->setEnabled(!busy);
	}
	if (_refreshTimer) {
		if (busy) {
			_refreshTimer->stop();
		} else if (_stack && _stack->currentWidget() == _mainPage) {
			_refreshTimer->start(RefreshIntervalMs());
		}
	}
	// Last, so it keeps the final word on the widgets it owns (Add binary, Settings):
	// the blanket !busy assignments above would otherwise re-enable them while IDA is
	// still open on a row, leaving buttons that look live but do nothing when clicked.
	if (!busy) {
		UpdateActionButtons(); // selection-aware enable
	}
}

// The configured file list is a wish list, not a promise: a depot may not ship every
// module, a source folder may not hold every binary. So a checked row that an action
// cannot touch is skipped, never a veto over the rest of the selection.
QString MainWindow::ActionBlocker(Action action, const Target& target) const {
	const RowState state = _rowState.value(RowKey(target.name, target.tag));
	const bool depotActive = _activeDepotTags.contains(target.tag);
	// Stop is the mirror image of the others: it wants a row that IS busy.
	if (action == Action::Stop) {
		return (state.owned || state.starting || state.analyzing || depotActive) ? QString() : "nothing running";
	}

	// Depot update is workspace-scoped: the checked row only names the workspace, so what
	// that particular module is doing is beside the point — and a served or opened module
	// anywhere in the workspace is no obstacle either, because the download lands in a
	// fresh <ManifestID> directory. The one case that is refused (replacing a directory
	// that is in use) depends on which manifest Steam answers with, so it cannot be known
	// before the click: the worker reports it as a [skip].
	if (action == Action::Depot) {
		if (depotActive) {
			return "depot update running";
		}
		for (const Workspace& workspace : _cfg.steamWorkspaces) {
			if (workspace.tag == target.tag) {
				return workspace.depot.enabled ? QString() : "depot download is off for this workspace";
			}
		}
		return "not a Steam workspace";
	}

	// Transient conflicts: someone else holds the files. Listed before the permanent
	// properties below because these are the ones the user can clear and retry.
	if (depotActive) {
		return "depot update running";
	}
	if (state.analyzing) { return "analyzing"; }
	if (state.starting) { return "database operation in progress"; }
	if (action == Action::Start && state.owned) { return "already attached in Workbench"; }
	if (state.up && state.backend == "gui" && action != Action::Start) {
		return action == Action::OpenIda ? "already open in IDA GUI" : "open in IDA GUI — close that window before changing files";
	}
	// Headless databases held by Workbench's own MCP lease can be saved & released
	// automatically before Replace, Analyze, Open IDA, or Delete. Databases held ONLY
	// by another client (shared) cannot be revoked by Workbench.
	if (state.up && !state.owned && action != Action::Start && action != Action::Delete) {
		return action == Action::OpenIda ? "open in another client (shared) — release it there before opening the GUI" :
										   "open in another client (shared) — release it there before changing files";
	}

	switch (action) {
		using enum Action;
		case Start:
			return (state.hasDb || state.localBin) ? QString() : "no local binary or database";
		case OpenIda:
			return (state.hasDb || state.localBin) ? QString() : "no database and no binary";
		case Analyze:
			if (!target.revision.isEmpty()) {
				return state.localBin ? QString() : "no binary in this revision";
			}
			return (state.localBin || state.srcBin) ? QString() : "no binary here";
		case Replace:
			if (!state.srcBin) {
				return "no binary in the source folder";
			}
			for (const Workspace& workspace : _cfg.workspaces) {
				if (workspace.tag == target.tag) {
					return {};
				}
			}
			return "not a source-folder workspace";
		// Delete only edits config, but the transient checks above still apply: a
		// Workbench lease must be released first so we never orphan a database whose
		// row we are about to drop.
		case Delete:
		case Depot: // both answered above
		case Stop:
			return {};
	}
	return {};
}

QVector<Target> MainWindow::EligibleTargets(Action action, const QVector<Target>& selection, QStringList* skipped) const {
	QVector<Target> eligible;
	for (const Target& target : selection) {
		const QString blocker = ActionBlocker(action, target);
		if (blocker.isEmpty()) {
			eligible.push_back(target);
		} else if (skipped) {
			*skipped << QString("%1 — %2").arg(target.name, blocker);
		}
	}
	return eligible;
}

void MainWindow::LogSkipped(const QString& action, const QStringList& skipped) {
	if (skipped.isEmpty()) {
		return;
	}
	OnLog(QString("%1: skipping %2 of the checked modules (%3)").arg(action).arg(skipped.size()).arg(skipped.join("; ")));
}

// Bulleted "name — reason" list. Capped so a 200-row selection cannot grow a tooltip
// past the screen; the tail is counted, never silently dropped.
static QString SkipList(const QStringList& skipped, int cap = 6) {
	QStringList lines;
	for (const QString& entry : skipped.mid(0, cap)) {
		lines << QString("  • ") + entry;
	}
	if (skipped.size() > cap) {
		lines << QString("  • …and %1 more").arg(skipped.size() - cap);
	}
	return lines.join('\n');
}

static QString Modules(int count) { return count == 1 ? QStringLiteral("1 module") : QString("%1 modules").arg(count); }

// Standard multi-select semantics: the checked rows are the scope an action may work
// in, not a promise that every one of them fits it. A button lights up when the
// action fits at least one checked row and then runs on exactly that subset. What it
// skips — or why it is dead — is always in the tooltip (and repeated in the
// confirmation dialog and the log), so a grey button is never a mystery.
void MainWindow::UpdateActionButtons() {
	if (_busy) {
		return; // busy state is owned by OnBusy()
	}
	int visible = 0;
	int checked = 0;
	for (int i = 0; i < _table->rowCount(); ++i) {
		if (!_table->isRowHidden(i)) {
			++visible;
			if (_table->item(i, COL_SEL)->checkState() == Qt::Checked) {
				++checked;
			}
		}
	}
	const Qt::CheckState headerState = checked == 0 ? Qt::Unchecked : checked == visible ? Qt::Checked :
																						   Qt::PartiallyChecked;
	static_cast<SelectHeader*>(_table->horizontalHeader())->SetCheckState(headerState);

	const QVector<Target> selection = SelectedTargets();
	const bool archived = _view == 1 && _versionCombo && !_versionCombo->currentData().toString().isEmpty();
	const bool depotRunning = !_activeDepotTags.isEmpty();
	const QString archivedGate = "A stored version is selected — switch the Manifest/Revision back to Current.";
	const QString readyGate = "IDA 9.4+, IDAPython and official Hex-Rays MCP must all be ready (see the chips above).";

	// `gate` is a precondition that has nothing to do with the individual rows: while
	// it holds the button is dead no matter what is checked, and it says why.
	auto apply = [&](QPushButton* button, Action action, const QString& title, const QString& runs, const QString& gate) {
		if (!button) {
			return;
		}
		QStringList skipped;
		const int count = gate.isEmpty() ? EligibleTargets(action, selection, &skipped).size() : 0;
		button->setEnabled(count > 0);
		button->setToolTip(title + "\n" + (!gate.isEmpty() ? gate : selection.isEmpty() ? QStringLiteral("Check at least one module.") :
																count == 0				? QString("Fits none of the %1 checked:\n%2").arg(Modules(selection.size()), SkipList(skipped)) :
																skipped.isEmpty()		? QString("%1 %2.").arg(runs, Modules(count)) :
																						  QString("%1 %2 of the %3 checked — skipping:\n%4").arg(runs).arg(count).arg(Modules(selection.size()), SkipList(skipped))));
	};
	apply(_startBtn, Action::Start, "Open selected databases through Hex-Rays MCP", "Opens", _ready ? QString() : readyGate);
	apply(_openIdaBtn, Action::OpenIda, "Open the .i64 database in IDA, or import the binary when there is none", "Opens", !_ready ? readyGate : selection.size() > 1 ? QStringLiteral("IDA opens one module at a time — check a single row.") :
																																										QString());
	apply(_analyzeBtn, Action::Analyze, "Analyze", "Rebuilds the database of", _ready ? QString() : readyGate);
	apply(_replaceBtn, Action::Replace, "Replace", "Pulls from source for", archived ? archivedGate : QString());
	apply(_deleteBtn, Action::Delete, "Delete from workbench (files on disk are kept)", "Removes", depotRunning ? QStringLiteral("Wait for the depot update to finish.") : archived ? archivedGate :
																																													  QString());
	apply(_stopBtn, Action::Stop, "Save and release Workbench leases, or cancel selected analysis/download tasks. Other clients and GUI windows stay open", "Releases", QString());

	// A depot update is workspace-scoped: the checked rows only pick which workspace,
	// and the download always covers that workspace's whole file list.
	if (_depotBtn) {
		QStringList depotTags;
		QStringList blockers;
		for (const Target& target : selection) {
			const QString blocker = ActionBlocker(Action::Depot, target);
			if (blocker.isEmpty()) {
				if (!depotTags.contains(target.tag)) {
					depotTags << target.tag;
				}
			} else if (!blockers.contains(blocker)) {
				blockers << blocker;
			}
		}
		const QString gate = depotRunning ? QStringLiteral("A depot update is already running.") : archived ? archivedGate :
																											  QString();
		_depotBtn->setEnabled(gate.isEmpty() && depotTags.size() == 1);
		_depotBtn->setToolTip("Depot update\n" + (!gate.isEmpty() ? gate : depotTags.size() > 1 ? QString("One Steam workspace at a time — %1 are checked.").arg(depotTags.join(", ")) :
																	   !depotTags.isEmpty()		? QString("Downloads the whole file list of %1, not only the checked modules.").arg(depotTags.first()) :
																	   selection.isEmpty()		? QStringLiteral("Check a module of a Steam workspace.") :
																								  QString("Not available here: %1.").arg(blockers.join("; "))));
	}
	if (_addBinBtn) {
		_addBinBtn->setEnabled(!depotRunning);
	}
	if (_settingsBtn) {
		const bool configSafe = _activeOperations.isEmpty() && _activeDepotTags.isEmpty();
		_settingsBtn->setEnabled(configSafe);
		_settingsBtn->setToolTip(configSafe ? "Edit configuration" : "Close IDA and finish active analyses before editing paths");
	}
}

void MainWindow::OnReadiness(const Readiness& r) {
	auto setChip = [](QLabel* ic, QLabel* t, const QString& name, bool ok, const QString& tip) {
		const QString col = (ok ? Pal::OK_GREEN : Pal::ERROR_COLOR).name();
		ic->setText(Ui::Sym(ok ? "check_circle" : "close"));
		ic->setStyleSheet(QString("color:%1; background:transparent;").arg(col));
		ic->setToolTip(tip);
		t->setText(name);
		t->setStyleSheet(QString("color:%1; font-size:12px; font-weight:500; background:transparent;").arg(col));
		t->setToolTip(tip);
	};
	setChip(_chipPythonIc, _chipPython, r.pythonLabel.isEmpty() ? "IDAPython" : r.pythonLabel, r.python, r.pythonMsg);
	setChip(_chipIdaIc, _chipIda, "IDA", r.ida, r.idaMsg);
	setChip(_chipMcpIc, _chipMcp, "Hex-Rays MCP", r.mcp, r.mcpMsg);

	_ready = r.Ready();
	_readyMsg->setVisible(!_ready);
	QStringList setup;
	if (!r.ida) { setup << r.idaMsg; }
	if (!r.python) { setup << r.pythonMsg; }
	if (!r.mcp) { setup << r.mcpMsg; }
	_readyMsg->setText(_ready ? QString() : "Finish setup in Settings to enable Open MCP, Open IDA and Analyze.\n" + setup.join("\n\n"));
	OnBusy(_busy);
}

void MainWindow::OnConfigLoaded(const ConfigView& v) {
	_cfg = v;
	RecomputeModel();
	BuildTable();
	OnLog("config reloaded");
}

QVector<Target> MainWindow::SelectedTargets(bool checkedOnly) const {
	QVector<Target> targets;
	for (int i = 0; i < _table->rowCount(); ++i) {
		if (_table->isRowHidden(i)) {
			continue; // only act on what is visible + checked
		}
		if (checkedOnly && _table->item(i, COL_SEL)->checkState() != Qt::Checked) {
			continue;
		}
		const QString tag = _table->item(i, COL_TAG)->text();
		targets.push_back({tag, _table->item(i, COL_MODULE)->text(), ActiveRevision(tag)});
	}
	return targets;
}

QString MainWindow::ActiveRevision(const QString& tag) const {
	if (_view != 1 || !_tagCombo || _tagCombo->currentData().toString() != tag || !_versionCombo) {
		return {};
	}
	return _versionCombo->currentData().toString();
}

void MainWindow::DoOpenIda() {
	if (_busy) {
		return;
	}
	const QVector<Target> selection = SelectedTargets();
	if (selection.size() != 1) {
		OnLog("(check exactly one module to open in IDA)");
		return;
	}
	const QString blocker = ActionBlocker(Action::OpenIda, selection.first());
	if (!blocker.isEmpty()) {
		OnLog(QString("(cannot open %1: %2)").arg(selection.first().name, blocker));
		return;
	}
	emit RequestOpenIda(selection.first());
}

void MainWindow::DoStart() {
	if (_busy) {
		return;
	}
	QStringList skipped;
	const QVector<Target> targets = EligibleTargets(Action::Start, SelectedTargets(), &skipped);
	if (targets.isEmpty()) {
		OnLog(skipped.isEmpty() ? "(check at least one module)" : QString("(nothing to start — %1)").arg(skipped.join("; ")));
		return;
	}
	LogSkipped("start", skipped);
	emit RequestStart(targets); // pending opens come back as Cell::opening in the next status
}
void MainWindow::DoStop() {
	if (_busy && _activeDepotTags.isEmpty()) {
		return; // busy for a config save: nothing to stop
	}
	const QVector<Target> selected = SelectedTargets();
	if (selected.isEmpty()) {
		OnLog("(select at least one row)");
		return;
	}
	QVector<Target> analyses;
	QVector<Target> leases;
	bool stopDepot = false;
	for (const Target& target : selected) {
		// While the depot holds the busy lock only its own cancel is safe to act on.
		if (_activeDepotTags.contains(target.tag)) {
			stopDepot = true;
		} else if (_busy) {
			continue;
		} else if (_activeOperations.value(TargetKey(target)) == "analyze") {
			analyses.push_back(target);
		} else {
			const RowState state = _rowState.value(RowKey(target.name, target.tag));
			if (state.owned || state.starting) {
				leases.push_back(target);
			}
		}
	}
	if (!analyses.isEmpty()) {
		emit RequestStopOperations(analyses);
	}
	if (stopDepot) {
		OnLog("stopping DepotDownloader...");
		_mgr->RequestStopDepot();
	}
	if (!leases.isEmpty()) {
		UpdateSpinTimer();
		emit RequestStop(leases);
	}
}
// Confirmation dialogs spell out the batch the command really runs on and list what
// it leaves behind: partial application is only safe when it is visible before the OK.
void MainWindow::DoAnalyze() {
	if (_busy) {
		return;
	}
	const QVector<Target> selection = SelectedTargets();
	QStringList skipped;
	const QVector<Target> targets = EligibleTargets(Action::Analyze, selection, &skipped);
	if (targets.isEmpty()) {
		OnLog(skipped.isEmpty() ? "(check at least one module)" : QString("(nothing to analyze — %1)").arg(skipped.join("; ")));
		return;
	}
	bool hasAttached = false;
	for (const Target& t : targets) {
		if (_rowState.value(RowKey(t.name, t.tag)).owned) {
			hasAttached = true;
			break;
		}
	}
	QString text = QString("Analyze %1?\nThis overwrites their .i64 (annotations lost) and can take minutes.").arg(Modules(targets.size()));
	if (hasAttached) {
		text += "\n\nActive Workbench MCP leases will be saved and released automatically first.";
	}
	if (!skipped.isEmpty()) {
		text += QString("\n\nSkipping %1 of the %2 checked:\n%3").arg(skipped.size()).arg(Modules(selection.size()), SkipList(skipped, 12));
	}
	if (QMessageBox::warning(this, "Analyze", text, QMessageBox::Ok | QMessageBox::Cancel) == QMessageBox::Ok) {
		LogSkipped("analyze", skipped);
		emit RequestAnalyze(targets, true);
	}
}

void MainWindow::DoReplace() {
	if (_busy) {
		return;
	}
	const QVector<Target> selection = SelectedTargets();
	QStringList skipped;
	const QVector<Target> targets = EligibleTargets(Action::Replace, selection, &skipped);
	if (targets.isEmpty()) {
		OnLog(skipped.isEmpty() ? "(check at least one module)" : QString("(nothing to replace — %1)").arg(skipped.join("; ")));
		return;
	}
	bool hasAttached = false;
	for (const Target& t : targets) {
		if (_rowState.value(RowKey(t.name, t.tag)).owned) {
			hasAttached = true;
			break;
		}
	}
	QString text = QString("Replace %1 from their source folder?\n\n"
						   "• If the source has an IDA database next to the binary, the binary "
						   "and its .i64 are copied over — ready without re-analysis.\n"
						   "• If it doesn't, only the fresh binary is copied and the stale "
						   "database here is removed — press Analyze afterwards.")
					   .arg(Modules(targets.size()));
	if (hasAttached) {
		text += "\n\nActive Workbench MCP leases will be saved and released automatically first.";
	}
	if (!skipped.isEmpty()) {
		text += QString("\n\nSkipping %1 of the %2 checked:\n%3").arg(skipped.size()).arg(Modules(selection.size()), SkipList(skipped, 12));
	}
	if (QMessageBox::warning(this, "Replace binaries", text, QMessageBox::Ok | QMessageBox::Cancel) == QMessageBox::Ok) {
		LogSkipped("replace", skipped);
		emit RequestReplace(targets);
	}
}

void MainWindow::DoDepotUpdate() {
	if (_busy || !_activeDepotTags.isEmpty()) {
		return;
	}
	// The checked rows only pick the workspace here: DepotDownloader then fetches that
	// workspace's whole file list, so nothing is "skipped" by narrowing the selection.
	QStringList blockers;
	QStringList tags;
	for (const Target& target : SelectedTargets()) {
		const QString blocker = ActionBlocker(Action::Depot, target);
		if (blocker.isEmpty()) {
			if (!tags.contains(target.tag)) {
				tags << target.tag;
			}
		} else if (!blockers.contains(blocker)) {
			blockers << blocker;
		}
	}
	if (tags.isEmpty()) {
		OnLog(blockers.isEmpty() ? "(check at least one module of a Steam workspace)" : QString("(no workspace to update — %1)").arg(blockers.join("; ")));
		return;
	}
	if (tags.size() != 1) {
		QMessageBox::information(this, "Download depot", "Select files from one Steam workspace at a time.");
		return;
	}
	const Workspace* workspace = nullptr;
	for (const Workspace& candidate : _cfg.steamWorkspaces) {
		if (candidate.tag == tags.first()) {
			workspace = &candidate;
			break;
		}
	}
	if (!workspace) {
		return;
	}

	QDialog dialog(this);
	dialog.setWindowTitle("Download depot");
	dialog.setMinimumWidth(520);
	auto* layout = new QVBoxLayout(&dialog);
	// The ManifestID mode adds credential fields. Let the top-level dialog follow
	// the layout's size hint in both directions when those fields are shown/hidden.
	layout->setSizeConstraint(QLayout::SetFixedSize);
	bool customMode = false;
	const DepotLayout depotLayout = DepotLayoutFor(workspace->depot);
	const bool accountRequired = depotLayout.accountRequired;
	auto* latest = Ui::Button("Latest", "tonal");
	auto* specific = Ui::Button("ManifestID", "text");
	auto* mode = Ui::SegmentedControl({latest, specific}, 240);
	layout->addWidget(mode, 0, Qt::AlignLeft);
	auto* customId = new QLineEdit;
	customId->setValidator(new QRegularExpressionValidator(QRegularExpression("[0-9]+"), customId));
	auto* customField = new QGroupBox("ManifestID");
	customField->setObjectName("fieldBox");
	auto* customLayout = new QVBoxLayout(customField);
	customLayout->setContentsMargins(10, 2, 10, 2);
	customLayout->addWidget(customId);
	layout->addWidget(customField);
	auto makeField = [&dialog, layout](const QString& title, QLineEdit::EchoMode echo = QLineEdit::Normal) {
		auto* input = new QLineEdit(&dialog);
		input->setEchoMode(echo);
		auto* field = new QGroupBox(title, &dialog);
		field->setObjectName("fieldBox");
		auto* fieldLayout = new QVBoxLayout(field);
		fieldLayout->setContentsMargins(10, 2, 10, 2);
		fieldLayout->addWidget(input);
		layout->addWidget(field);
		return qMakePair(input, field);
	};
	const auto usernameField = makeField("Steam username");
	const auto passwordField = makeField("Steam password", QLineEdit::Password);
	const auto authCodeField = makeField("Steam Guard code (optional)", QLineEdit::Password);
	usernameField.first->setText(qEnvironmentVariable("STEAM_USERNAME"));
	passwordField.first->setText(qEnvironmentVariable("STEAM_PASSWORD"));
	authCodeField.first->setText(qEnvironmentVariable("STEAM_GUARD_CODE"));
	auto* rememberSession = new QCheckBox("Remember Steam session", &dialog);
	layout->addWidget(rememberSession);
	if (accountRequired) {
		auto* accountHint = new QLabel(QString("This depot needs a Steam account that owns app %1.").arg(workspace->depot.appId), &dialog);
		accountHint->setWordWrap(true);
		layout->addWidget(accountHint);
	}
	auto* footer = new QHBoxLayout;
	auto* steamDb = Ui::IconButton("manage_search", QString("SteamDB depot %1 manifests").arg(depotLayout.depotId), "text");
	footer->addWidget(steamDb);
	footer->addStretch();
	auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	buttons->button(QDialogButtonBox::Ok)->setText("Download");
	buttons->button(QDialogButtonBox::Ok)->setIcon(Ui::Icon("download", QColor("#FFFFFF"), 19, true));
	footer->addWidget(buttons);
	layout->addLayout(footer);
	const int depotId = depotLayout.depotId;
	connect(steamDb, &QPushButton::clicked, &dialog, [depotId] {
		QDesktopServices::openUrl(QUrl(QString("https://steamdb.info/depot/%1/manifests/").arg(depotId)));
	});
	auto applyMode = [&customMode, accountRequired, latest, specific, customId, customField, usernameField, passwordField, authCodeField, rememberSession, buttons] {
		latest->setProperty("variant", customMode ? "text" : "tonal");
		specific->setProperty("variant", customMode ? "tonal" : "text");
		for (QPushButton* button : {latest, specific}) {
			button->style()->unpolish(button);
			button->style()->polish(button);
		}
		customField->setVisible(customMode);
		customId->setEnabled(customMode);
		const bool credentialsVisible = customMode || accountRequired;
		for (QGroupBox* field : {usernameField.second, passwordField.second, authCodeField.second}) {
			field->setVisible(credentialsVisible);
		}
		rememberSession->setVisible(credentialsVisible);
		const bool codeHasCredentials = authCodeField.first->text().trimmed().isEmpty() || (!usernameField.first->text().trimmed().isEmpty() && !passwordField.first->text().isEmpty());
		const bool credentialsHaveUser = (passwordField.first->text().isEmpty() && authCodeField.first->text().trimmed().isEmpty()) || !usernameField.first->text().trimmed().isEmpty();
		buttons->button(QDialogButtonBox::Ok)->setEnabled((!customMode || !customId->text().trimmed().isEmpty()) && (!credentialsVisible || (codeHasCredentials && credentialsHaveUser)) && (!accountRequired || !usernameField.first->text().trimmed().isEmpty()));
	};
	connect(latest, &QPushButton::clicked, &dialog, [&customMode, applyMode] { customMode = false; applyMode(); });
	connect(specific, &QPushButton::clicked, &dialog, [&customMode, applyMode, customId] { customMode = true; applyMode(); customId->setFocus(); });
	connect(customId, &QLineEdit::textChanged, &dialog, [applyMode](const QString&) { applyMode(); });
	for (QLineEdit* input : {usernameField.first, passwordField.first, authCodeField.first}) {
		connect(input, &QLineEdit::textChanged, &dialog, [applyMode](const QString&) { applyMode(); });
	}
	connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	applyMode();
	if (dialog.exec() != QDialog::Accepted) {
		return;
	}
	const QString selected = customMode ? customId->text().trimmed() : "latest";
	const bool useCredentials = customMode || accountRequired;
	OnBusy(true);
	emit RequestDepotUpdate(tags, selected, useCredentials ? usernameField.first->text().trimmed() : QString(), useCredentials ? passwordField.first->text() : QString(), useCredentials ? authCodeField.first->text().trimmed() : QString(), useCredentials && rememberSession->isChecked());
}

// Remove the selected libraries from the workbench. This edits config.json only —
// the analyzed .i64 and the binaries on disk are left untouched. Each selected
// (tag, library) entry is removed from its own workspace only.
void MainWindow::DoDelete() {
	if (_busy || !_activeDepotTags.isEmpty()) {
		return;
	}
	const QVector<Target> selection = SelectedTargets();
	QStringList skipped;
	const QVector<Target> targets = EligibleTargets(Action::Delete, selection, &skipped);
	if (targets.isEmpty()) {
		OnLog(skipped.isEmpty() ? "(check at least one module)" : QString("(nothing to remove — %1)").arg(skipped.join("; ")));
		return;
	}

	auto matchesExtra = [](const ExtraLib& e, const QString& tag, const QString& name) {
		return e.tag == tag && QFileInfo(e.path).completeBaseName() == name;
	};
	auto isExtra = [&](const QString& tag, const QString& name) {
		for (const ExtraLib& e : _cfg.extraLibs) {
			if (matchesExtra(e, tag, name)) {
				return true;
			}
		}
		return false;
	};

	QVector<Target> workspaceTargets;
	QVector<QPair<QString, QString>> extras; // (tag, name) extra libraries
	for (const Target& t : targets) {
		if (isExtra(t.tag, t.name)) {
			extras.push_back({t.tag, t.name});
		} else {
			workspaceTargets.push_back(t);
		}
	}

	QStringList lines;
	for (const Target& target : workspaceTargets) {
		lines << QString("  •  %1 @ %2  — workspace file").arg(target.name, target.tag);
	}
	for (const auto& e : extras) {
		lines << QString("  •  %1 @ %2  — extra").arg(e.second, e.first);
	}
	const int count = workspaceTargets.size() + extras.size();

	QString text = QString("Remove %1 from the workbench?\n\n%2\n\nThe analyzed .i64 and binaries on disk are NOT deleted.")
					   .arg(Modules(count), lines.join('\n'));
	if (!skipped.isEmpty()) {
		text += QString("\n\nKeeping %1 of the %2 checked:\n%3").arg(skipped.size()).arg(Modules(selection.size()), SkipList(skipped, 12));
	}
	if (QMessageBox::warning(this, "Delete from workbench", text, QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok) {
		return;
	}
	LogSkipped("delete", skipped);

	QVector<Target> ownedToRelease;
	for (const Target& t : targets) {
		if (_rowState.value(RowKey(t.name, t.tag)).owned) {
			ownedToRelease.push_back(t);
		}
	}
	if (!ownedToRelease.isEmpty()) {
		emit RequestStop(ownedToRelease);
	}

	ConfigView cfg = _cfg;
	// Extra libraries: drop the exact (tag, name) entries.
	for (const auto& e : extras) {
		for (int i = cfg.extraLibs.size() - 1; i >= 0; --i) {
			if (matchesExtra(cfg.extraLibs[i], e.first, e.second)) {
				cfg.extraLibs.remove(i);
			}
		}
	}
	for (const Target& target : workspaceTargets) {
		auto removeFrom = [&target](QVector<Workspace>& workspaces) {
			for (Workspace& workspace : workspaces) {
				if (workspace.tag == target.tag) {
					for (int i = workspace.files.size() - 1; i >= 0; --i) {
						if (QFileInfo(workspace.files[i]).completeBaseName() == target.name) {
							workspace.files.remove(i);
						}
					}
				}
			}
		};
		removeFrom(cfg.workspaces);
		removeFrom(cfg.steamWorkspaces);
	}

	OnLog(QString("delete: removing %1 from the workbench (files on disk kept)").arg(Modules(count)));
	OnBusy(true);
	emit RequestSaveConfig(cfg);
}

void MainWindow::OpenSettings() {
	if (_stack->currentWidget() != _mainPage) {
		return; // already in settings
	}
	if (!_activeOperations.isEmpty() || !_activeDepotTags.isEmpty()) {
		return;
	}
	if (_refreshTimer) {
		_refreshTimer->stop(); // pause auto-Refresh while editing
	}
	_settingsPanel = new SettingsPanel(_cfg, this);
	connect(_settingsPanel, &SettingsPanel::Cancelled, this, &MainWindow::CloseSettings);
	connect(_settingsPanel, &SettingsPanel::Saved, this, [this](const ConfigView& v) {
		_settingsPanel->setEnabled(false);
		OnBusy(true);
		emit RequestSaveConfig(v);
	});
	connect(_settingsPanel, &SettingsPanel::ImportRequested, this, [this](const QString& file) {
		_settingsPanel->setEnabled(false);
		OnBusy(true);
		emit RequestImportConfig(file); // outcome arrives via ConfigSaveFinished
	});
	_stack->addWidget(_settingsPanel);
	_stack->setCurrentWidget(_settingsPanel);
	UpdateSegmented(2);
}

void MainWindow::CloseSettings() {
	_stack->setCurrentWidget(_mainPage);
	if (_settingsPanel) {
		_stack->removeWidget(_settingsPanel);
		_settingsPanel->deleteLater();
		_settingsPanel = nullptr;
	}
	UpdateSegmented(_view);
	if (_refreshTimer) {
		_refreshTimer->start(RefreshIntervalMs());
	}
}

void MainWindow::ToggleAll() {
	if (_busy) {
		return;
	}
	bool anyUnchecked = false;
	for (int i = 0; i < _table->rowCount(); ++i) {
		if (!_table->isRowHidden(i) && _table->item(i, COL_SEL)->checkState() != Qt::Checked) {
			anyUnchecked = true;
			break;
		}
	}
	const Qt::CheckState s = anyUnchecked ? Qt::Checked : Qt::Unchecked;
	for (int i = 0; i < _table->rowCount(); ++i) {
		if (_table->isRowHidden(i)) {
			continue;
		}
		_table->item(i, COL_SEL)->setCheckState(s);
		UpdateRowSelection(i);
	}
	static_cast<SelectHeader*>(_table->horizontalHeader())->SetCheckState(s);
	UpdateActionButtons();
}

// Quick-add a tag-scoped library from the main page: pick a binary file and a tag
// (an "extra library", same as the Settings section). It shows up under that tag
// after the save round-trips through ConfigLoaded -> BuildTable.
void MainWindow::AddBinary() {
	if (_busy || !_activeDepotTags.isEmpty()) {
		return;
	}
	// All files by default: extra libraries are exactly for one-offs whose
	// extension may differ from the configured scan extensions.
	const QString file = QFileDialog::getOpenFileName(
		this, "Add a binary", QString(),
		"All files (*)"
	);
	if (file.isEmpty()) {
		return;
	}

	QStringList tagChoices = _tags; // offer the existing tags; a new one can be typed
	if (tagChoices.isEmpty()) {
		tagChoices << "extra";
	}
	bool ok = false;
	const QString tag = QInputDialog::getItem(
							this, "Add binary", QString("Tag for %1:").arg(QFileInfo(file).completeBaseName()),
							tagChoices, 0, true, &ok
	)
							.trimmed();
	if (!ok || tag.isEmpty()) {
		return;
	}

	const QString name = QFileInfo(file).completeBaseName();
	if (InstanceExists(name, tag)) {
		OnLog(QString("(%1 @ %2 already exists)").arg(name, tag));
		return;
	}
	ConfigView cfg = _cfg;
	ExtraLib e;
	e.tag = tag;
	e.path = QDir::toNativeSeparators(file);
	e.color = Pal::AutoTagBg(tag).name().toUpper();
	cfg.extraLibs << e;
	OnBusy(true);
	emit RequestSaveConfig(cfg);
}

// One-time MCP configuration for AI agents (ida94 + ida-workbench) plus optional agent rules.
void MainWindow::ShowMcpData() {
	QDialog dialog(this);
	dialog.setWindowTitle("Connect agents");
	dialog.resize(860, 620);
	auto* root = new QVBoxLayout(&dialog);
	root->setContentsMargins(24, 24, 24, 24);
	root->setSpacing(12);
	auto* title = new QLabel("Connect AI agents to IDA");
	title->setObjectName("mcpTitle");
	root->addWidget(title);
	root->addWidget(Ui::Hint("Add both servers once and restart your agent: ida-workbench exposes your workspaces, "
							 "managed .i64 paths, revision history and diffs, while ida94 opens and analyzes them in IDA."));
	root->addSpacing(6);
	const QString executable = _cfg.uvx.isEmpty() ? QStringLiteral("uvx") : _cfg.uvx;
	const QString idaDirectory = QFileInfo(_cfg.idaGui).absolutePath();
	const QString workbenchUrl = WorkbenchMcpServer::UrlForPort(_workbenchMcpPort > 0 ? _workbenchMcpPort : _cfg.workbenchMcp.port);
	struct Page {
		QString name, text, file, hint;
		CodeHighlighter::Mode mode;
		bool wrap = false;
	};
	const QVector<Page> pages = {
		{"Antigravity", McpClient::AntigravityConfiguration(executable, idaDirectory, workbenchUrl), "mcp_config.json",
		 "Merge into ~/.gemini/config/mcp_config.json (or Plugins ▸ Installed ▸ MCP Servers ▸ Copy Config File Path), then restart Antigravity.",
		 CodeHighlighter::Json, false},
		{"Codex", McpClient::CodexConfiguration(executable, idaDirectory, workbenchUrl), QString("%1-config.toml").arg(McpClient::SERVER_NAME),
		 "Merge into ~/.codex/config.toml, then restart Codex.",
		 CodeHighlighter::Toml, false},
		{"Claude Code", McpClient::ClaudeConfiguration(executable, idaDirectory, workbenchUrl), ".mcp.json",
		 "Merge into .mcp.json in your project root, then restart Claude Code.",
		 CodeHighlighter::Json, false},
		{"Agent rules", McpClient::AgentInstructions(), "ida-workbench-rules.md",
		 "Optional one-time rules: paste into AGENTS.md, GEMINI.md or CLAUDE.md so your agent always queries ida-workbench before ida94.",
		 CodeHighlighter::Markdown, true},
	};
	auto* tabBar = new QTabBar;
	tabBar->setDrawBase(false);
	tabBar->setExpanding(false);
	tabBar->setUsesScrollButtons(false);
	auto* codeFrame = new QFrame;
	auto* codeFrameLay = new QVBoxLayout(codeFrame);
	codeFrameLay->setContentsMargins(0, 0, 0, 0);
	auto* codeStack = new QStackedWidget;
	codeFrameLay->addWidget(codeStack);
	for (const Page& page : pages) {
		tabBar->addTab(page.name);
		auto* editor = new QPlainTextEdit(page.text);
		editor->setReadOnly(true);
		editor->setFrameShape(QFrame::NoFrame);
		editor->setLineWrapMode(page.wrap ? QPlainTextEdit::WidgetWidth : QPlainTextEdit::NoWrap);
		editor->setObjectName("mcpCode");
		Ui::OverlayVerticalScrollBar(editor);
		new CodeHighlighter(editor->document(), page.mode);
		codeStack->addWidget(editor);
	}
	Ui::RoundedSurface(codeFrame, 14.0, Pal::OUTLINE_VARIANT);
	root->addWidget(tabBar);
	root->addWidget(codeFrame, 1);
	auto* tabHint = Ui::Hint(pages.first().hint);
	tabHint->setTextInteractionFlags(Qt::TextSelectableByMouse);
	root->addWidget(tabHint);
	root->addSpacing(4);
	auto* footer = new QHBoxLayout;
	auto* copy = Ui::IconButton("content_copy", "Copy", nullptr, true);
	auto* save = Ui::IconButton("download", "Save as…", "tonal");
	auto* close = Ui::IconButton("close", "Close", "outlined");
	footer->addWidget(copy);
	footer->addWidget(save);
	footer->addStretch();
	footer->addWidget(close);
	root->addLayout(footer);
	connect(tabBar, &QTabBar::currentChanged, &dialog, [codeStack, copy, tabHint, pages](int idx) {
		codeStack->setCurrentIndex(idx);
		copy->setText("Copy");
		if (idx >= 0 && idx < pages.size()) {
			tabHint->setText(pages[idx].hint);
		}
	});
	connect(copy, &QPushButton::clicked, &dialog, [tabBar, pages, copy] {
		QApplication::clipboard()->setText(pages[tabBar->currentIndex()].text);
		copy->setText("Copied");
	});
	connect(save, &QPushButton::clicked, &dialog, [this, tabBar, pages] {
		const Page& page = pages[tabBar->currentIndex()];
		const QString path = QFileDialog::getSaveFileName(this, "Save connection information", QDir::homePath() + "/" + page.file);
		if (path.isEmpty()) { return; }
		QSaveFile file(path);
		const QByteArray bytes = page.text.toUtf8();
		if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
			QMessageBox::warning(this, "Save failed", file.errorString());
		}
	});
	connect(close, &QPushButton::clicked, &dialog, &QDialog::accept);
	dialog.exec();
}
