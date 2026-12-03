/*
    EDIScope - DAB+/EDI diagnostic player
    Copyright (C) 2025-2026 Yoann Queret

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "ediscope_qt_fig.h"
#include "ediscope_qt_theme.h"

#include <QCloseEvent>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QPainter>
#include <QMessageBox>
#include <QPushButton>
#include <QToolButton>
#include <QSplitter>
#include <QTabWidget>
#include <QVBoxLayout>

#include "tools.h"


static const char *SINCE_START_TIP = "Verdict since the start of the analysis (the audit view: a single long interval keeps it until Reset)";
static const char *LAST_60S_TIP = "Verdict over the last 60 seconds: the intervals ended in that time and the current one "
		"(for the databases: the last ended interval and the current one) - the present state";

static void SetVerdictHeaderTips(QTableWidget *table, int since_start_column) {
	table->horizontalHeaderItem(since_start_column)->setToolTip(SINCE_START_TIP);
	table->horizontalHeaderItem(since_start_column + 1)->setToolTip(LAST_60S_TIP);
}

static QTableWidget* CreateTable(const QStringList& headers, QWidget *parent) {
	QTableWidget *table = new QTableWidget(0, headers.size(), parent);
	table->setHorizontalHeaderLabels(headers);
	table->verticalHeader()->hide();
	table->verticalHeader()->setDefaultSectionSize(22);
	table->setEditTriggers(QAbstractItemView::NoEditTriggers);
	table->setShowGrid(false);
	table->setAlternatingRowColors(true);
	table->setWordWrap(false);
	table->horizontalHeader()->setHighlightSections(false);
	table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
	table->horizontalHeader()->setStretchLastSection(true);
	EDIScopeQtTheme::MakeTableCopyable(table);
	return table;
}

static void SetCell(QTableWidget *table, int row, int column, const QString& text, bool mono = false) {
	QTableWidgetItem *item = new QTableWidgetItem(text);
	if(mono)
		item->setFont(EDIScopeQtTheme::MonoFont());
	table->setItem(row, column, item);
}

// every column (but the last, which stretches) as wide as its content - only ever widened: it
// doesn't jump back and forth as the values change every second, and a column widened by hand stays
static void FitColumns(QTableWidget *table) {
	if(!table->rowCount())
		return;
	for(int column = 0; column < table->columnCount() - 1; column++) {
		int width = table->columnWidth(column);
		table->resizeColumnToContents(column);
		if(table->columnWidth(column) < width)
			table->setColumnWidth(column, width);
	}
}

// the event tables: as FitColumns, with some room between the columns (their cells hold two lines of
// text, without the separation a single short value per cell gives)
static void FitEventColumns(QTableWidget *table) {
	if(!table->rowCount())
		return;
	for(int column = 0; column < table->columnCount() - 1; column++) {
		int width = table->columnWidth(column);
		table->resizeColumnToContents(column);
		table->setColumnWidth(column, std::max(width, table->columnWidth(column) + 20));
	}
}

// the event tables' item data (see FillEvents)
static const int ROLE_EVENT_KEY = Qt::UserRole;
static const int ROLE_NOTE_LINE = Qt::UserRole + 1;	// the note line of an event (not the event's own)

static QString Interval(double ms) {
	return QString::fromStdString(FIGAnalyzer::FormatInterval(ms));
}


// --- EDIScopeQtFIGHistogram -----------------------------------------------------------------
static const int HISTOGRAM_ROW_HEIGHT = 26;

EDIScopeQtFIGHistogram::EDIScopeQtFIGHistogram(QWidget *parent) : QWidget(parent), nominal_ms(0) {
	setMinimumSize(440, 60 + FIGHistogram::classes * HISTOGRAM_ROW_HEIGHT + 30);
	setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
}

void EDIScopeQtFIGHistogram::SetHistogram(const FIGHistogram& histogram, double nominal_ms, const QString& title) {
	this->histogram = histogram;
	this->nominal_ms = nominal_ms;
	this->title = title;
	update();
}

void EDIScopeQtFIGHistogram::Clear() {
	histogram = FIGHistogram();
	nominal_ms = 0;
	title.clear();
	update();
}

void EDIScopeQtFIGHistogram::paintEvent(QPaintEvent* /*event*/) {
	QPainter painter(this);
	painter.setRenderHint(QPainter::Antialiasing, true);

	QFont title_font = font();
	title_font.setBold(true);
	QFont mono = EDIScopeQtTheme::MonoFont();
	QFontMetricsF mono_metrics(mono);

	painter.setPen(EDIScopeQtTheme::text_secondary);
	painter.setFont(title_font);
	painter.drawText(QRectF(0, 0, width(), 20), Qt::AlignLeft | Qt::AlignVCenter, title.isEmpty() ? "Intervals" : title);

	if(nominal_ms <= 0) {
		painter.setFont(font());
		painter.setPen(EDIScopeQtTheme::text_muted);
		painter.drawText(QRectF(0, 28, width(), 40), Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, "Select a requirement to see the distribution of its intervals.");
		return;
	}

	uint64_t total = histogram.Total();
	const double label_width = 150;
	// wide enough for e.g. "123456  100.0 %"
	const double value_width = QFontMetricsF(EDIScopeQtTheme::MonoFont()).horizontalAdvance("123456  100.0 %") + 4;
	const double bar_x = label_width + 6;
	const double bar_width = std::max(20.0, width() - bar_x - value_width - 6);
	double y = 30;

	painter.setFont(mono);
	for(int c = 0; c < FIGHistogram::classes; c++) {
		// zone of the class, as for the verdicts
		FIGVerdict zone = c == 0 ? FIGVerdict::OK : (c <= 3 ? FIGVerdict::DEGRADED : FIGVerdict::FAIL);
		QColor color = EDIScopeQtFIGWindow::VerdictColor(zone);
		const char *mark = zone == FIGVerdict::OK ? "✓" : (zone == FIGVerdict::DEGRADED ? "~" : "✗");

		QString limit;
		if(c < FIGHistogram::classes - 1)
			limit = QString("≤ %1× %2").arg(FIGHistogram::limits[c]).arg(QString::fromStdString(FIGAnalyzer::FormatInterval(FIGHistogram::Limit(c, nominal_ms))));
		else
			limit = QString("> %1× %2").arg(FIGHistogram::limits[c - 1]).arg(QString::fromStdString(FIGAnalyzer::FormatInterval(FIGHistogram::Limit(c - 1, nominal_ms))));

		QRectF row(0, y, width(), HISTOGRAM_ROW_HEIGHT);
		painter.setPen(color);
		painter.drawText(QRectF(row.left(), row.top(), 16, row.height()), Qt::AlignLeft | Qt::AlignVCenter, mark);
		painter.setPen(EDIScopeQtTheme::text_secondary);
		painter.drawText(QRectF(row.left() + 16, row.top(), label_width - 16, row.height()), Qt::AlignLeft | Qt::AlignVCenter, limit);

		// bar track, and the bar proportional to the share of all intervals (at least visible if not empty)
		QRectF track(bar_x, row.top() + 6, bar_width, row.height() - 12);
		painter.setPen(Qt::NoPen);
		painter.setBrush(EDIScopeQtTheme::input_bg);
		painter.drawRoundedRect(track, 3, 3);
		uint64_t count = histogram.counts[c];
		if(count) {
			double share = (double) count / total;
			QRectF bar(track.left(), track.top(), std::max(3.0, track.width() * share), track.height());
			painter.setBrush(color);
			painter.drawRoundedRect(bar, 3, 3);
		}

		painter.setPen(count ? EDIScopeQtTheme::text : EDIScopeQtTheme::text_disabled);
		QString value = count ? QString("%1  %2 %").arg(count).arg(100.0 * count / total, 0, 'f', count * 1000 < total ? 2 : 1) : QString("0");
		painter.drawText(QRectF(bar_x + bar_width + 6, row.top(), value_width, row.height()), Qt::AlignRight | Qt::AlignVCenter, value);

		y += HISTOGRAM_ROW_HEIGHT;
	}

	painter.setFont(font());
	painter.setPen(EDIScopeQtTheme::text_muted);
	painter.drawText(QRectF(0, y + 4, width(), 40), Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap,
			QString("%1 interval(s) between repetitions; the current one (since the last repetition) is not counted.").arg(total));
}


// --- EDIScopeQtFIGWindow -----------------------------------------------------------------
EDIScopeQtFIGWindow::EDIScopeQtFIGWindow(QWidget *parent, SnapshotProvider snapshot_provider) :
		QWidget(nullptr, Qt::Window), snapshot_provider(snapshot_provider), positioned(false) {
	main_window = parent;
	setWindowTitle("FIG Analysis");
	resize(1100, 760);

	QVBoxLayout *layout = new QVBoxLayout(this);
	layout->setContentsMargins(10, 10, 10, 10);
	layout->setSpacing(8);

	// --- summary ---
	QHBoxLayout *header = new QHBoxLayout();
	summary_label = new QLabel(this);
	summary_label->setFont(EDIScopeQtTheme::MonoFont());
	summary_label->setTextFormat(Qt::RichText);
	summary_label->setToolTip("Frames are dated by the frame counter carried with each FIC (EDI: DLFC; ETI: FCT and FP), so lost frames "
			"are counted in the observed time, and duplicates and frames out of order are dropped.\n"
			"Lost frames and FIBs with a CRC error are missing data: an interval spanning it is judged on its parts certainly free of it.");
	header->addWidget(summary_label, 1);
	QPushButton *reset_button = new QPushButton("Reset", this);
	reset_button->setToolTip("Start the measurement again from now");
	connect(reset_button, &QPushButton::clicked, this, [this]() {
		emit ResetRequested();
		Refresh();
	});
	header->addWidget(reset_button);
	QToolButton *standards_button = new QToolButton(this);
	standards_button->setText("ⓘ");
	standards_button->setToolTip("The standards followed by the analysis, and their versions");
	connect(standards_button, &QToolButton::clicked, this, &EDIScopeQtFIGWindow::ShowStandards);
	header->addWidget(standards_button);
	layout->addLayout(header);

	capacity_label = new QLabel(this);
	capacity_label->setWordWrap(true);
	EDIScopeQtTheme::SetRole(capacity_label, "muted");
	layout->addWidget(capacity_label);

	QTabWidget *tabs = new QTabWidget(this);
	layout->addWidget(tabs, 1);

	// --- "Repetition (ETSI)" tab ---
	QSplitter *splitter = new QSplitter(Qt::Vertical, tabs);
	splitter->setChildrenCollapsible(false);

	checks_view = CreateTable({"FIG", "Usage", "Requirement (ETSI)", "Measured", "Worst interval", "Since start", "Last 60 s"}, splitter);
	SetVerdictHeaderTips(checks_view, 5);
	checks_view->setSelectionMode(QAbstractItemView::SingleSelection);
	checks_view->setSelectionBehavior(QAbstractItemView::SelectRows);
	connect(checks_view, &QTableWidget::itemSelectionChanged, this, [this]() {
		QList<QTableWidgetItem*> items = checks_view->selectedItems();
		if(!items.isEmpty()) {
			int row = items.first()->row();
			QString check = checks_view->item(row, 0)->text() + "|" + checks_view->item(row, 1)->text();
			if(check != selected_check)
				selected_entity.clear();
			selected_check = check;
		}
		RefreshDetail();
	});
	splitter->addWidget(checks_view);

	QWidget *detail = new QWidget(splitter);
	QVBoxLayout *detail_layout = new QVBoxLayout(detail);
	detail_layout->setContentsMargins(0, 6, 0, 0);
	detail_layout->setSpacing(6);
	detail_title = new QLabel("Select a requirement above to see its measurement in detail.", detail);
	EDIScopeQtTheme::SetRole(detail_title, "subtitle");
	detail_layout->addWidget(detail_title);
	QHBoxLayout *detail_row = new QHBoxLayout();
	detail_row->setSpacing(14);
	detail_stack = new QStackedWidget(detail);
	entities_view = CreateTable({"Entity", "Repetitions", "Min interval", "Avg interval", "Max interval", "Since last", "Not measurable", "Since start", "Last 60 s", "State"}, detail_stack);
	SetVerdictHeaderTips(entities_view, 7);
	entities_view->horizontalHeaderItem(9)->setToolTip("No start of database: a database key only seen in continuations (C/N = 1)\n"
			"No longer signalled: not seen for 10 nominal intervals (at least 10 s) - left out of the verdicts of the requirement, judged again if it comes back");
	entities_view->horizontalHeaderItem(6)->setToolTip("Intervals not judged: they span missing data (lost frames, FIBs with a CRC error) "
			"and none of their parts certainly free of it exceeds the limit");
	entities_view->setSelectionMode(QAbstractItemView::SingleSelection);
	entities_view->setSelectionBehavior(QAbstractItemView::SelectRows);
	detail_stack->addWidget(entities_view);
	check_events_view = CreateEventsTable(detail_stack);
	detail_stack->addWidget(check_events_view);
	detail_row->addWidget(detail_stack, 1);

	histogram_view = new EDIScopeQtFIGHistogram(detail);
	detail_row->addWidget(histogram_view, 0, Qt::AlignTop);
	detail_layout->addLayout(detail_row, 1);

	// selecting an entity (or an event) shows its own histogram, instead of the requirement's
	connect(entities_view, &QTableWidget::itemSelectionChanged, this, [this]() {
		QList<QTableWidgetItem*> items = entities_view->selectedItems();
		selected_entity = items.isEmpty() ? QString() : entities_view->item(items.first()->row(), 0)->text();
		RefreshHistogram();
	});
	connect(check_events_view, &QTableWidget::itemSelectionChanged, this, [this]() {
		QList<QTableWidgetItem*> items = check_events_view->selectedItems();
		selected_entity = items.isEmpty() ? QString() : items.first()->data(ROLE_EVENT_KEY).toString();
		RefreshHistogram();
	});
	splitter->addWidget(detail);
	splitter->setSizes({330, 330});

	tabs->addTab(splitter, "Repetition (ETSI)");

	// --- "Conformity (ETSI)" tab: the rules that aren't repetition rates (doc sections 5.4 to 5.6) ---
	QSplitter *conformity_splitter = new QSplitter(Qt::Vertical, tabs);
	conformity_splitter->setChildrenCollapsible(false);
	conformity_view = CreateTable({"FIG", "Usage", "Requirement (ETSI)", "Events", "Since start", "Last 60 s"}, conformity_splitter);
	SetVerdictHeaderTips(conformity_view, 4);
	conformity_view->horizontalHeaderItem(3)->setToolTip("Findings (each one an event, a series of the same finding within 10 s) - or, for the multiplex reconfiguration, reconfigurations");
	conformity_view->setSelectionMode(QAbstractItemView::SingleSelection);
	conformity_view->setSelectionBehavior(QAbstractItemView::SelectRows);
	connect(conformity_view, &QTableWidget::itemSelectionChanged, this, [this]() {
		QList<QTableWidgetItem*> items = conformity_view->selectedItems();
		if(!items.isEmpty()) {
			int row = items.first()->row();
			selected_conformity = conformity_view->item(row, 0)->text() + "|" + conformity_view->item(row, 1)->text();
		}
		RefreshConformity();
	});
	conformity_splitter->addWidget(conformity_view);
	QWidget *conformity_detail = new QWidget(conformity_splitter);
	QVBoxLayout *conformity_layout = new QVBoxLayout(conformity_detail);
	conformity_layout->setContentsMargins(0, 6, 0, 0);
	conformity_layout->setSpacing(6);
	conformity_title = new QLabel(conformity_detail);
	conformity_title->setWordWrap(true);
	EDIScopeQtTheme::SetRole(conformity_title, "subtitle");
	conformity_layout->addWidget(conformity_title);
	conformity_events_view = CreateEventsTable(conformity_detail);
	conformity_layout->addWidget(conformity_events_view, 1);
	conformity_splitter->addWidget(conformity_detail);
	conformity_splitter->setSizes({330, 330});
	tabs->addTab(conformity_splitter, "Conformity (ETSI)");

	// --- "FIGs" tab ---
	figs_view = CreateTable({"FIG", "Description", "Count", "Rate", "Bytes", "Max interval", "Since start", "Last 60 s"}, tabs);
	SetVerdictHeaderTips(figs_view, 6);
	figs_view->setSelectionMode(QAbstractItemView::SingleSelection);
	figs_view->setSelectionBehavior(QAbstractItemView::SelectRows);
	// first: the overview of the FIC (every FIG, with the verdict of its checks)
	tabs->insertTab(0, figs_view, "FIGs");
	tabs->setCurrentIndex(0);

	// --- "Events" tab ---
	events_view = CreateEventsTable(tabs);
	tabs->addTab(events_view, "Events");

	// --- "Anomalies" tab ---
	anomalies_view = CreateTable({"Time", "Observed", "Anomaly", "Count", "Until", "Detail"}, tabs);
	anomalies_view->setSelectionMode(QAbstractItemView::SingleSelection);
	anomalies_view->setSelectionBehavior(QAbstractItemView::SelectRows);
	anomalies_view->horizontalHeaderItem(1)->setToolTip("Observation time of the first one, from the frame index (for a file: its position in the file)");
	anomalies_view->horizontalHeaderItem(2)->setToolTip("Each row is a series: anomalies of the same kind (and FIG, for malformed fields) less than 10 s apart;\n"
			"FIG 0/0 CIF count mismatches: consecutive FIG 0/0 mismatching by the same offset.\n"
			"The last 100 series of each kind are kept, most recent first.");
	anomalies_view->horizontalHeaderItem(4)->setToolTip("Time of the last one of the series");
	anomalies_view->horizontalHeaderItem(5)->setToolTip("Frames by their frame index: EDI DLFC; ETI CIF count modulo 1000 from FCT and FP, or FCT alone.\n"
			"FIBs numbered from 0 in their frame; the bytes of a FIG counted from its header (byte 0).");
	tabs->addTab(anomalies_view, "Anomalies");

	refresh_timer.setInterval(1000);
	connect(&refresh_timer, &QTimer::timeout, this, &EDIScopeQtFIGWindow::Refresh);
}

void EDIScopeQtFIGWindow::closeEvent(QCloseEvent *event) {
	// the application is quitting (the main window is gone): let it close for real
	if(!main_window || !main_window->isVisible()) {
		event->accept();
		return;
	}

	// just hidden; the main window un-toggles its button
	hide();
	event->ignore();
	emit Closed();
}

void EDIScopeQtFIGWindow::showEvent(QShowEvent *event) {
	Refresh();
	refresh_timer.start();
	QWidget::showEvent(event);
}

void EDIScopeQtFIGWindow::hideEvent(QHideEvent *event) {
	refresh_timer.stop();
	QWidget::hideEvent(event);
}

void EDIScopeQtFIGWindow::AlignToParent() {
	if(positioned || !main_window)
		return;
	positioned = true;

	// the size of the main window: room for the tables (the entities with their two verdicts and
	// state, next to the histogram) as much as the main window has
	resize(main_window->size());
	EDIScopeQtTheme::CenterOnWindow(this, main_window);
}

QString EDIScopeQtFIGWindow::EventKey(const FIG_ANALYSIS_EVENT& e) {
	return QString::number(e.t_ms) + "|" + QString::fromStdString(e.entity + "|" + e.event);
}

QString EDIScopeQtFIGWindow::VerdictText(FIGVerdict verdict) {
	// a symbol as well as a colour, so the verdicts never rely on colour alone
	switch(verdict) {
	case FIGVerdict::OK:		return "✓ OK";
	case FIGVerdict::DEGRADED:	return "~ Degraded";
	case FIGVerdict::FAIL:		return "✗ Not compliant";
	case FIGVerdict::OBSERVING:	return "… Observing";
	default:					return "—";
	}
}

QColor EDIScopeQtFIGWindow::VerdictColor(FIGVerdict verdict) {
	switch(verdict) {
	case FIGVerdict::OK:		return EDIScopeQtTheme::ok;
	case FIGVerdict::DEGRADED:	return EDIScopeQtTheme::warning;
	case FIGVerdict::FAIL:		return EDIScopeQtTheme::error;
	default:					return EDIScopeQtTheme::text_muted;
	}
}

void EDIScopeQtFIGWindow::SetVerdictCell(QTableWidget *table, int row, int column, FIGVerdict verdict) {
	QTableWidgetItem *item = new QTableWidgetItem(VerdictText(verdict));
	item->setForeground(VerdictColor(verdict));
	if(verdict == FIGVerdict::FAIL || verdict == FIGVerdict::DEGRADED) {
		QFont font = item->font();
		font.setBold(true);
		item->setFont(font);
	}
	item->setData(Qt::UserRole, (int) verdict);	// sorts by severity
	table->setItem(row, column, item);
}

// the events: a few columns, each event on two lines (time over FIG, event over entity, figures),
// its note on a line of its own underneath, over the whole width - instead of a dozen columns
QTableWidget* EDIScopeQtFIGWindow::CreateEventsTable(QWidget *parent) {
	QTableWidget *table = CreateTable({"Time / FIG", "Event", "Measured", "Verdict"}, parent);
	table->setSelectionMode(QAbstractItemView::SingleSelection);
	table->setSelectionBehavior(QAbstractItemView::SelectRows);
	// one background per event (its lines together), alternating from one event to the next
	table->setAlternatingRowColors(false);
	table->setWordWrap(true);
	return table;
}

void EDIScopeQtFIGWindow::FillEvents(QTableWidget *table, const std::vector<FIG_ANALYSIS_EVENT>& events, bool full) {
	table->clearSpans();
	table->setRowCount(0);
	QBrush alternate = table->palette().alternateBase();
	for(size_t i = 0; i < events.size(); i++) {
		const FIG_ANALYSIS_EVENT& e = events[i];
		QString key = EventKey(e);
		int row = table->rowCount();
		table->insertRow(row);

		QString time_fig = QDateTime::fromSecsSinceEpoch(e.time).toString("HH:mm:ss") + "\n" + QString::fromStdString(e.fig);
		QString event = QString::fromStdString(e.event) + "\n" + QString::fromStdString(e.entity) +
				(full && !e.requirement.empty() ? " - " + QString::fromStdString(e.requirement) : QString());
		// (not a burst, e.g. a reconfiguration: no repetitions nor intervals)
		QString measured;
		if(e.finding) {
			measured = e.lasting ? "during " + Interval(e.span_ms + 96) : QString("%1 time(s) in %2").arg(e.repetitions).arg(Interval(e.span_ms));
		} else if(!e.fixed) {
			measured = QString("%1 rep. in %2").arg(e.repetitions).arg(Interval(e.span_ms));
			if(e.max_gap_ms > 0)
				measured += "\nlongest " + Interval(e.max_gap_ms);
		}
		SetCell(table, row, 0, time_fig, true);
		SetCell(table, row, 1, event);
		SetCell(table, row, 2, measured, true);
		SetVerdictCell(table, row, 3, e.complete || e.verdict == FIGVerdict::FAIL ? e.verdict : FIGVerdict::OBSERVING);
		for(int column = 0; column < table->columnCount(); column++) {
			table->item(row, column)->setTextAlignment(Qt::AlignLeft | Qt::AlignTop);
			table->item(row, column)->setData(ROLE_EVENT_KEY, key);
			if(i % 2)
				table->item(row, column)->setBackground(alternate);
		}
		table->resizeRowToContents(row);
		table->setRowHeight(row, table->rowHeight(row) + 4);

		QString note = QString::fromStdString(e.note.empty() ? (e.complete ? "" : "burst in progress") : e.note);
		if(note.isEmpty())
			continue;
		int note_row = table->rowCount();
		table->insertRow(note_row);
		QTableWidgetItem *item = new QTableWidgetItem("↳ " + note);
		item->setForeground(EDIScopeQtTheme::text_secondary);
		item->setTextAlignment(Qt::AlignLeft | Qt::AlignTop);
		item->setData(ROLE_EVENT_KEY, key);
		item->setData(ROLE_NOTE_LINE, true);
		item->setData(Qt::SizeHintRole, QSize(1, 1));	// no say in the width of the first column
		if(i % 2)
			item->setBackground(alternate);
		table->setItem(note_row, 0, item);
		table->setSpan(note_row, 0, 1, table->columnCount());
		// its height: the note wrapped over the whole width
		QRect bounds = QFontMetrics(item->font()).boundingRect(QRect(0, 0, std::max(200, table->viewport()->width() - 12), 10000),
				Qt::TextWordWrap, item->text());
		table->setRowHeight(note_row, bounds.height() + 8);
	}
}

// the event with that key selected (its own line, not its note's)
void EDIScopeQtFIGWindow::SelectEvent(QTableWidget *table, const QString& key) {
	table->clearSelection();
	if(key.isEmpty())
		return;
	for(int row = 0; row < table->rowCount(); row++) {
		QTableWidgetItem *item = table->item(row, 0);
		if(item && !item->data(ROLE_NOTE_LINE).toBool() && item->data(ROLE_EVENT_KEY).toString() == key) {
			table->selectRow(row);
			return;
		}
	}
}

void EDIScopeQtFIGWindow::Refresh() {
	if(!snapshot_provider)
		return;
	snapshot = snapshot_provider();

	// --- summary ---
	// a count of problems: in bold and the warning colour when not zero
	auto problems = [](uint64_t count) {
		QString text = QString::number(count);
		return count ? "<b style=\"color: " + EDIScopeQtTheme::warning.name() + ";\">" + text + "</b>" : text;
	};
	QString mismatches;
	if(snapshot.index_mismatches)
		mismatches = " &nbsp;·&nbsp; FIG 0/0 CIF count mismatches: " + problems(snapshot.index_mismatches);
	QString malformed;
	if(snapshot.malformed_fields)
		malformed = " &nbsp;·&nbsp; Malformed fields: " + problems(snapshot.malformed_fields);
	summary_label->setText(QString("Observed: <b>%1</b> &nbsp;·&nbsp; Frames: %2 (lost: %3, duplicates: %4, out of order: %5, discontinuities: %6)%7<br>"
			"FIBs: %8 (CRC errors: %9)%13 &nbsp;·&nbsp; FIC load: %10 % &nbsp;·&nbsp; Services: %11, components: %12")
			.arg(QString::fromStdString(StringTools::MsToTimecode((long int) snapshot.observed_ms)))
			.arg(snapshot.frames).arg(problems(snapshot.frames_lost)).arg(problems(snapshot.duplicates))
			.arg(problems(snapshot.out_of_order)).arg(problems(snapshot.discontinuities)).arg(mismatches)
			.arg(snapshot.fibs).arg(problems(snapshot.fib_crc_errors))
			.arg(snapshot.fic_load * 100, 0, 'f', 1)
			.arg(snapshot.services).arg(snapshot.components).arg(malformed));

	// ETSI TS 103 176 clause 4: what the FIC capacity allows
	QString capacity;
	if(snapshot.components <= 20)
		capacity = "the nominal repetition rates are achievable (up to 20 DAB+ services)";
	else if(snapshot.components < 40)
		capacity = "the repetition rates can be expected to decline towards half of the nominal rates (around 40 components)";
	else if(snapshot.components < 60)
		capacity = "the repetition rates can be expected to be about half of the nominal rates, declining towards one third (around 60 components)";
	else
		capacity = "the repetition rates can be expected to be about one third of the nominal rates - the minimum allowed";
	// (the standards and the meaning of the verdicts: the ⓘ button, ShowStandards)
	capacity_label->setText("With " + QString::number(snapshot.components) + " service components, " + capacity + " - ETSI TS 103 176 clause 4.");

	// --- checks: repetition (the conformity ones in their own tab, see RefreshConformity) ---
	int repetition_checks = 0;
	for(const FIG_ANALYSIS_CHECK& c : snapshot.checks)
		if(!c.conformity)
			repetition_checks++;
	checks_view->setRowCount(repetition_checks);
	int select_row = -1;
	int row = -1;
	for(size_t i = 0; i < snapshot.checks.size(); i++) {
		const FIG_ANALYSIS_CHECK& c = snapshot.checks[i];
		if(c.conformity)
			continue;
		row++;
		SetCell(checks_view, row, 0, QString::fromStdString(c.fig), true);
		SetCell(checks_view, row, 1, QString::fromStdString(c.usage));
		SetCell(checks_view, row, 2, QString::fromStdString(c.requirement));
		QString measured = c.burst ? QString("%1 event(s)").arg(c.events) : QString("%1 entit%2").arg(c.entities.size()).arg(c.entities.size() == 1 ? "y" : "ies");
		if(c.no_longer_signalled)
			measured += QString(" (%1 no longer signalled)").arg(c.no_longer_signalled);
		SetCell(checks_view, row, 3, measured);
		SetCell(checks_view, row, 4, c.worst_gap_ms > 0 ? Interval(c.worst_gap_ms) : QString(), true);
		SetVerdictCell(checks_view, row, 5, c.verdict);
		SetVerdictCell(checks_view, row, 6, c.verdict_60s);
		if(QString::fromStdString(c.fig) + "|" + QString::fromStdString(c.usage) == selected_check)
			select_row = row;
	}
	checks_view->blockSignals(true);
	if(select_row != -1)
		checks_view->selectRow(select_row);
	else
		checks_view->clearSelection();
	checks_view->blockSignals(false);
	FitColumns(checks_view);
	RefreshDetail();
	RefreshConformity();

	// --- FIGs ---
	figs_view->setRowCount((int) snapshot.figs.size());
	for(size_t i = 0; i < snapshot.figs.size(); i++) {
		const FIG_ANALYSIS_FIG& f = snapshot.figs[i];
		int row = (int) i;
		SetCell(figs_view, row, 0, QString::fromStdString(f.fig), true);
		SetCell(figs_view, row, 1, QString::fromStdString(f.description));
		SetCell(figs_view, row, 2, QString::number(f.count), true);
		SetCell(figs_view, row, 3, f.rate_per_s >= 1 ? QString::number(f.rate_per_s, 'f', 1) + " /s" : QString::number(f.rate_per_s * 60, 'f', 1) + " /min", true);
		SetCell(figs_view, row, 4, QString::fromStdString(StringTools::FormatByteSize(f.bytes)), true);
		SetCell(figs_view, row, 5, Interval(f.max_gap_ms), true);
		SetVerdictCell(figs_view, row, 6, f.verdict);
		SetVerdictCell(figs_view, row, 7, f.verdict_60s);
	}
	FitColumns(figs_view);

	// --- events ---
	QList<QTableWidgetItem*> selected_events = events_view->selectedItems();
	QString selected_event = selected_events.isEmpty() ? QString() : selected_events.first()->data(ROLE_EVENT_KEY).toString();
	events_view->blockSignals(true);
	FillEvents(events_view, snapshot.events, true);
	FitEventColumns(events_view);
	SelectEvent(events_view, selected_event);
	events_view->blockSignals(false);

	RefreshAnomalies();
}

// the anomalies of the input, a series per row, most recent first - the selected one kept selected
void EDIScopeQtFIGWindow::RefreshAnomalies() {
	QList<QTableWidgetItem*> selected = anomalies_view->selectedItems();
	QVariant selected_id = selected.isEmpty() ? QVariant() : anomalies_view->item(selected.first()->row(), 0)->data(Qt::UserRole);

	anomalies_view->blockSignals(true);
	anomalies_view->clearSelection();
	anomalies_view->setRowCount((int) snapshot.anomalies.size());
	for(size_t i = 0; i < snapshot.anomalies.size(); i++) {
		const FIG_ANALYSIS_ANOMALY& a = snapshot.anomalies[i];
		int row = (int) i;
		SetCell(anomalies_view, row, 0, QDateTime::fromSecsSinceEpoch(a.time).toString("HH:mm:ss"), true);
		anomalies_view->item(row, 0)->setData(Qt::UserRole, QVariant::fromValue<qulonglong>(a.id));
		SetCell(anomalies_view, row, 1, QString::fromStdString(StringTools::MsToTimecode((long int) a.t_ms)), true);
		SetCell(anomalies_view, row, 2, QString::fromStdString(a.kind));
		SetCell(anomalies_view, row, 3, QString::number(a.count), true);
		SetCell(anomalies_view, row, 4, a.last_ms > a.t_ms ? QDateTime::fromSecsSinceEpoch(a.last_time).toString("HH:mm:ss") : QString(), true);
		// (in full as a tooltip: e.g. a malformed FIG's bytes may not fit)
		SetCell(anomalies_view, row, 5, QString::fromStdString(a.detail), true);
		anomalies_view->item(row, 5)->setToolTip(QString::fromStdString(a.detail));
		if(selected_id.isValid() && selected_id.toULongLong() == a.id)
			anomalies_view->selectRow(row);
	}
	anomalies_view->blockSignals(false);
	FitColumns(anomalies_view);
}

// the standards the analysis follows (doc/fig-analysis.md section 1)
void EDIScopeQtFIGWindow::ShowStandards() {
	QDialog dialog(this);
	dialog.setWindowTitle("FIG Analysis - standards and verdicts");
	QVBoxLayout *layout = new QVBoxLayout(&dialog);
	layout->setContentsMargins(22, 18, 22, 16);
	layout->setSpacing(14);

	// one row per standard: its name and version on the left, what it is used for on the right
	auto standard = [](const char *name, const char *version, const char *use) {
		return QString("<tr><td style=\"padding: 6px 18px 6px 0; white-space: nowrap;\" valign=\"top\"><b>%1</b><br>%2</td>"
				"<td style=\"padding: 6px 0;\" valign=\"top\">%3</td></tr>").arg(name, version, use);
	};
	// one row per verdict: its symbol, then what it means
	auto verdict = [](const char *symbol, const char *meaning) {
		return QString("<tr><td style=\"padding: 3px 14px 3px 0;\" valign=\"top\" align=\"center\"><b>%1</b></td>"
				"<td style=\"padding: 3px 0;\" valign=\"top\">%2</td></tr>").arg(symbol, meaning);
	};

	QString html =
			"<h3 style=\"margin-top: 0;\">Standards followed</h3>"
			"<table cellspacing=\"0\">" +
			standard("ETSI EN&nbsp;300&nbsp;401", "V2.2.1 (2026-06)", "DAB system: FIB and FIG structure, transmission frames (clauses 5.1, 5.2); "
					"MCI every 96 ms, also during a reconfiguration (6.1); FIG 0/0 and 0/7 (6.4); multiplex reconfiguration (6.5); syntax of each FIG (6, 8)") +
			standard("ETSI TS&nbsp;103&nbsp;176", "V2.6.1 (2026-07)", "Rules of implementation of the service information: nominal repetition rates "
					"and their \"one third\" minimum (clause 4, table 1), databases and CEI (5), announcements (7)") +
			standard("ETSI TS&nbsp;101&nbsp;756", "V2.5.1 (2025-06)", "Registered tables; FIC coding rules: FIG 0/0 and 0/7 positions, FIG 0/14, labels, "
					"coding of the SI FIGs, deprecated FIGs (annex D)") +
			standard("ETSI TS&nbsp;104&nbsp;089", "V1.1.1 (2024-09)", "Emergency warning system: FIG 0/15 repetition (clause 6.6)") +
			standard("ETSI TS&nbsp;102&nbsp;693", "V1.1.2 (2009-11)", "EDI: <i>deti</i> TAG item, frame counter (DLFC)") +
			standard("ETS&nbsp;300&nbsp;799", "1997-09", "ETI: frame characterization (FCT, FP)") +
			"</table>"

			"<h3>Repetition (ETSI)</h3>"
			"<p>A repetition rate is read as the longest interval allowed between two occurrences of each entity (any window that "
			"long holds at least one), in whole 96 ms transmission frames.</p>"
			"<table cellspacing=\"0\">" +
			verdict("✓", "at the nominal rate") +
			verdict("~", "slower, but not below one third of it - the minimum allowed (no such tolerance for FIG 0/0 and FIG 0/7)") +
			verdict("✗", "below one third of the nominal rate") +
			"</table>"

			"<h3>Conformity (ETSI)</h3>"
			"<table cellspacing=\"0\">" +
			verdict("✓", "the rule is met") +
			verdict("~", "a recommendation (\"should\") isn't followed") +
			verdict("✗", "the rule (\"shall\") isn't met") +
			"</table>"

			"<p>In both tabs: <b>…</b> not enough data yet, <b>—</b> nothing to judge.</p>"
			"<p>The rules and their interpretations: "
			"<a href=\"https://github.com/YoannQueret/ediscope/blob/master/doc/fig-analysis.md\">doc/fig-analysis.md</a></p>";

	QLabel *text = new QLabel(html, &dialog);
	text->setTextFormat(Qt::RichText);
	text->setWordWrap(true);
	text->setOpenExternalLinks(true);
	text->setTextInteractionFlags(Qt::TextBrowserInteraction);
	// a fixed width and the height that goes with it: a word-wrapped rich text label is otherwise given
	// too little height, its end cut off
	text->setFixedWidth(660);
	text->setMinimumHeight(text->heightForWidth(660));
	layout->addWidget(text);

	QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	layout->addWidget(buttons);
	dialog.exec();
}

// the conformity checks and the events of the selected one
void EDIScopeQtFIGWindow::RefreshConformity() {
	int rows = 0;
	for(const FIG_ANALYSIS_CHECK& c : snapshot.checks)
		if(c.conformity)
			rows++;
	conformity_view->blockSignals(true);
	conformity_view->setRowCount(rows);
	int row = -1;
	int select_row = -1;
	const FIG_ANALYSIS_CHECK *selected = nullptr;
	for(const FIG_ANALYSIS_CHECK& c : snapshot.checks) {
		if(!c.conformity)
			continue;
		row++;
		SetCell(conformity_view, row, 0, QString::fromStdString(c.fig), true);
		SetCell(conformity_view, row, 1, QString::fromStdString(c.usage));
		SetCell(conformity_view, row, 2, QString::fromStdString(c.requirement));
		SetCell(conformity_view, row, 3, QString::number(c.events), true);
		SetVerdictCell(conformity_view, row, 4, c.verdict);
		SetVerdictCell(conformity_view, row, 5, c.verdict_60s);
		if(QString::fromStdString(c.fig) + "|" + QString::fromStdString(c.usage) == selected_conformity) {
			select_row = row;
			selected = &c;
		}
	}
	if(select_row != -1)
		conformity_view->selectRow(select_row);
	else
		conformity_view->clearSelection();
	conformity_view->blockSignals(false);
	FitColumns(conformity_view);

	if(!selected) {
		conformity_title->setText("Select a requirement above to see its events: each finding (a series of the same one within 10 s), "
				"or each reconfiguration. A requirement listed without any event is met.");
		conformity_events_view->setRowCount(0);
		return;
	}
	conformity_title->setText(QString::fromStdString(selected->fig + " - " + selected->usage + ": " + selected->requirement));
	std::vector<FIG_ANALYSIS_EVENT> events;
	for(const FIG_ANALYSIS_EVENT& e : snapshot.events)
		if(e.fig == selected->fig && e.requirement == selected->requirement)
			events.push_back(e);
	conformity_events_view->blockSignals(true);
	FillEvents(conformity_events_view, events, false);
	FitEventColumns(conformity_events_view);
	conformity_events_view->blockSignals(false);
}

void EDIScopeQtFIGWindow::RefreshDetail() {
	const FIG_ANALYSIS_CHECK *check = nullptr;
	for(const FIG_ANALYSIS_CHECK& c : snapshot.checks)
		if(QString::fromStdString(c.fig) + "|" + QString::fromStdString(c.usage) == selected_check)
			check = &c;

	if(!check) {
		detail_title->setText("Select a requirement above to see its measurement in detail.");
		entities_view->setRowCount(0);
		check_events_view->setRowCount(0);
		histogram_view->Clear();
		return;
	}

	detail_title->setText(QString::fromStdString(check->fig + " - " + check->usage + ": " + check->requirement) +
			(check->burst ? "  (each event is judged on its own burst)" : "  (interval between two repetitions of each entity)"));

	if(check->burst) {
		detail_stack->setCurrentIndex(1);
		std::vector<FIG_ANALYSIS_EVENT> events;
		for(const FIG_ANALYSIS_EVENT& e : snapshot.events)
			if(e.fig == check->fig && e.requirement == check->requirement)
				events.push_back(e);
		check_events_view->blockSignals(true);
		FillEvents(check_events_view, events, false);
		FitEventColumns(check_events_view);
		SelectEvent(check_events_view, selected_entity);
		check_events_view->blockSignals(false);
		RefreshHistogram();
		return;
	}

	detail_stack->setCurrentIndex(0);
	entities_view->blockSignals(true);
	entities_view->setRowCount((int) check->entities.size());
	for(size_t i = 0; i < check->entities.size(); i++) {
		const FIG_ANALYSIS_ENTITY& e = check->entities[i];
		int row = (int) i;
		SetCell(entities_view, row, 0, QString::fromStdString(e.name), true);
		SetCell(entities_view, row, 1, QString::number(e.count), true);
		SetCell(entities_view, row, 2, e.intervals ? Interval(e.min_gap_ms) : QString(), true);
		SetCell(entities_view, row, 3, e.intervals ? Interval(e.avg_gap_ms) : QString(), true);
		SetCell(entities_view, row, 4, Interval(e.max_gap_ms), true);
		SetCell(entities_view, row, 5, e.count ? Interval(e.since_last_ms) : QString(), true);
		SetCell(entities_view, row, 6, e.unmeasurable ? QString::number(e.unmeasurable) : QString(), true);
		SetVerdictCell(entities_view, row, 7, e.verdict);
		SetVerdictCell(entities_view, row, 8, e.verdict_60s);
		QString state = QString::fromStdString(e.state);
		if(e.no_longer_signalled && e.last_seen)
			state += ", last seen " + QDateTime::fromSecsSinceEpoch(e.last_seen).toString("HH:mm:ss");
		SetCell(entities_view, row, 9, state);
	}
	entities_view->clearSelection();
	for(int row = 0; row < entities_view->rowCount(); row++)
		if(entities_view->item(row, 0)->text() == selected_entity)
			entities_view->selectRow(row);
	entities_view->blockSignals(false);
	RefreshHistogram();
	FitColumns(entities_view);
}

void EDIScopeQtFIGWindow::RefreshHistogram() {
	const FIG_ANALYSIS_CHECK *check = nullptr;
	for(const FIG_ANALYSIS_CHECK& c : snapshot.checks)
		if(QString::fromStdString(c.fig) + "|" + QString::fromStdString(c.usage) == selected_check)
			check = &c;
	if(!check) {
		histogram_view->Clear();
		return;
	}

	QString check_name = QString::fromStdString(check->fig + " - " + check->usage);
	if(!selected_entity.isEmpty()) {
		if(check->burst) {
			for(const FIG_ANALYSIS_EVENT& e : snapshot.events)
				if(EventKey(e) == selected_entity) {
					histogram_view->SetHistogram(e.histogram, e.nominal_ms, "Intervals - " + QString::fromStdString(e.entity + ", " + e.event));
					return;
				}
		} else {
			for(const FIG_ANALYSIS_ENTITY& e : check->entities)
				if(QString::fromStdString(e.name) == selected_entity) {
					histogram_view->SetHistogram(e.histogram, check->nominal_ms, "Intervals - " + QString::fromStdString(e.name));
					return;
				}
		}
	}
	histogram_view->SetHistogram(check->histogram, check->nominal_ms, "Intervals - " + check_name + (check->burst ? " (all events)" : " (all entities)"));
}
