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

#include "ediscope_qt_pad.h"
#include "ediscope_qt_history_axis.h"
#include "ediscope_qt_theme.h"
#include "tools.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

#include <QCursor>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QEvent>
#include <QHBoxLayout>
#include <QPainter>
#include <QPainterPath>
#include <QVBoxLayout>


// each history value: the PAD over this long before it (see StationsMonitor::PAD_SHORT_FRAMES)
static const int64_t SAMPLE_MS = 960;
// values further apart than this: a gap, the capacity line is interrupted
static const int64_t GAP_MS = 2500;

static int64_t SteadyNowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static QString Kbps(double value) {
	return QString::number(value, 'f', 1) + " kBit/s";
}

// --- EDIScopeQtPADIssues -----------------------------------------------------------------
QString EDIScopeQtPADIssues::Summary(const PAD_ISSUES& issues) {
	QStringList lines;
	if(issues.ci_omitted)
		lines << "PAD not conformant: X-PAD continued without contents indicators, though its length changed (ETSI EN 300 401, 7.4.2.1) "
				"- what it carries is lost for a conformant receiver";
	if(issues.length_mismatch)
		lines << "PAD not conformant: X-PAD length other than its contents indicators announce (ETSI TS 102 563, 5.4.3) "
				"- a conformant receiver discards the X-PAD";
	return lines.join("\n");
}

// how long ago, e.g. "12 s ago", "3 min 05 s ago"
static QString Ago(int64_t ms) {
	int s = (int) std::max<int64_t>(0, ms / 1000);
	if(s < 60)
		return QString("%1 s ago").arg(s);
	return QString("%1 min %2 s ago").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
}


// a "nice" step (1, 2 or 5 times a power of ten) for about the given number of ticks over a range
static double NiceStep(double range, int ticks) {
	double raw = range / std::max(1, ticks);
	double magnitude = std::pow(10, std::floor(std::log10(raw)));
	double fraction = raw / magnitude;
	return (fraction <= 1 ? 1 : fraction <= 2 ? 2 : fraction <= 5 ? 5 : 10) * magnitude;
}

// what the PAD carries, stacked in this order from the bottom - told apart by colour-blind people
// too: colours of the Okabe-Ito palette, far apart in lightness as well, and "other" hatched
struct LAYER {
	const char *name;
	float PAD_RATES::*value;
	QColor (*color)();
	bool hatched;
};
static const LAYER LAYERS[] = {
	{"DLS", &PAD_RATES::dls, []() {return QColor(0xCC, 0x79, 0xA7);}, false},	// reddish purple
	{"MOT", &PAD_RATES::mot, []() {	// blue - lighter on a dark background
		return EDIScopeQtTheme::CurrentEffective() == EDIScopeQtTheme::Theme::DARK ? QColor(0x56, 0xB4, 0xE9) : QColor(0x00, 0x72, 0xB2);}, false},
	{"Other", &PAD_RATES::other, []() {return EDIScopeQtTheme::text_secondary;}, true},	// grey, hatched
};

// a reception marker: a Dynamic Label message a circle, a slide a square - in the colour of what
// carries it (see LAYERS), outlined
static void DrawMarker(QPainter& painter, const QPointF& center, bool slide, double size) {
	painter.setRenderHint(QPainter::Antialiasing, true);
	painter.setPen(QPen(EDIScopeQtTheme::text_strong, 1));
	painter.setBrush(slide ? LAYERS[1].color() : LAYERS[0].color());
	QRectF rect(center.x() - size / 2, center.y() - size / 2, size, size);
	if(slide)
		painter.drawRect(rect);
	else
		painter.drawEllipse(rect);
	painter.setBrush(Qt::NoBrush);
	painter.setRenderHint(QPainter::Antialiasing, false);
}

static void FillLayer(QPainter& painter, const QRectF& rect, const LAYER& layer) {
	QColor c = layer.color();
	if(!layer.hatched) {
		painter.fillRect(rect, c);
		return;
	}
	QColor background = c;
	background.setAlpha(60);
	painter.fillRect(rect, background);
	painter.fillRect(rect, QBrush(c, Qt::BDiagPattern));
}


// --- EDIScopeQtPADGraph -----------------------------------------------------------------
// the header above the graph: its top; then the lane of the reception markers, above the plot
static const int HEADER_TOP = 8;
static const int MARKER_LANE = 18;
static const double MARKER_SIZE = 9;
static const double MARKER_SIZE_HIGHLIGHTED = 13;

EDIScopeQtPADGraph::EDIScopeQtPADGraph(QWidget *parent) : QWidget(parent), now_ms(0), now_known(false), header(nullptr), highlighted(-1) {
	setMinimumSize(900, 460);
}

void EDIScopeQtPADGraph::SetData(const pad_history_t& history, int64_t now_ms, bool now_known, const PAD_RATES& now, const QString& empty_text) {
	this->history = history;
	this->now_ms = now_ms;
	this->now_known = now_known;
	this->now = now;
	this->empty_text = empty_text;
	PlaceHeader();	// its height may have changed (e.g. the theme's font)
	update();
}

void EDIScopeQtPADGraph::SetHeader(QWidget *header) {
	this->header = header;
	header->setParent(this);
	PlaceHeader();
	header->show();
}

void EDIScopeQtPADGraph::SetMarkers(const std::vector<MARKER>& markers, int highlighted) {
	this->markers = markers;
	this->highlighted = highlighted;
	update();
}

QRect EDIScopeQtPADGraph::PlotRect(int& live_width) const {
	QFont mono = EDIScopeQtTheme::MonoFont();
	QFontMetrics metrics(mono);
	QFont big = mono;
	big.setPointSizeF(mono.pointSizeF() * 2.2);
	big.setBold(true);
	QFontMetrics big_metrics(big);

	live_width = std::max(big_metrics.horizontalAdvance("00.0 kBit/s"), metrics.horizontalAdvance("— Capacity  00.0")) + 24;
	const int axis_width = metrics.horizontalAdvance("00.0 kBit/s") + 10;
	const int top = header ? HEADER_TOP + header->sizeHint().height() + MARKER_LANE : metrics.height() + 12;
	const int bottom = metrics.height() + 10, right = 12;
	return QRect(live_width + axis_width, top, std::max(50, width() - live_width - axis_width - right), std::max(50, height() - top - bottom));
}

void EDIScopeQtPADGraph::PlaceHeader() {
	if(!header)
		return;
	int live_width;
	QRect plot = PlotRect(live_width);
	header->setGeometry(plot.left(), HEADER_TOP, plot.width(), header->sizeHint().height());
}

void EDIScopeQtPADGraph::resizeEvent(QResizeEvent *event) {
	PlaceHeader();
	QWidget::resizeEvent(event);
}

void EDIScopeQtPADGraph::paintEvent(QPaintEvent* /*event*/) {
	QPainter painter(this);
	painter.fillRect(rect(), EDIScopeQtTheme::input_bg);

	QFont mono = EDIScopeQtTheme::MonoFont();
	QFontMetrics metrics(mono);
	QFont big = mono;
	big.setPointSizeF(mono.pointSizeF() * 2.2);
	big.setBold(true);
	QFontMetrics big_metrics(big);

	int live_width;
	const QRect plot = PlotRect(live_width);

	// --- the live value and the legend (with each layer's live value), left of the graph, over
	// the whole height ---
	const int line_height = metrics.height() + 4;
	const int column_height = big_metrics.height() + 4 + line_height + 8 + 5 * line_height + 8 + 2 * line_height;
	int y = (height() - column_height) / 2;
	painter.setFont(big);
	painter.setPen(now_known ? EDIScopeQtTheme::text_strong : EDIScopeQtTheme::text_muted);
	painter.drawText(QRect(0, y, live_width, big_metrics.height()), Qt::AlignCenter, now_known ? Kbps(now.total) : QString("—"));
	y += big_metrics.height() + 4;
	painter.setFont(mono);
	painter.setPen(EDIScopeQtTheme::text_muted);
	painter.drawText(QRect(0, y, live_width, metrics.height()), Qt::AlignCenter, "PAD now");
	y += line_height + 8;

	// legend: a swatch (the capacity: a line), the name, the live value - top to bottom as stacked
	const int legend_left = 14, swatch = metrics.height() - 4;
	auto legend_value = [this](float value) {return now_known ? QString::number(value, 'f', 1) : QString("—");};
	auto legend_row = [&](const QString& name, const QString& value) {
		painter.setPen(EDIScopeQtTheme::text);
		painter.drawText(QRect(legend_left + swatch + 8, y, live_width - legend_left - swatch - 8 - 10, metrics.height()), Qt::AlignLeft | Qt::AlignVCenter, name);
		painter.drawText(QRect(legend_left + swatch + 8, y, live_width - legend_left - swatch - 8 - 10, metrics.height()), Qt::AlignRight | Qt::AlignVCenter, value);
		y += line_height;
	};
	painter.setPen(QPen(EDIScopeQtTheme::text_strong, 2));
	painter.drawLine(QPointF(legend_left, y + metrics.height() / 2.0), QPointF(legend_left + swatch, y + metrics.height() / 2.0));
	legend_row("Capacity", legend_value(now.total));
	for(int i = (int) (sizeof(LAYERS) / sizeof(LAYERS[0])) - 1; i >= 0; i--) {
		FillLayer(painter, QRectF(legend_left, y + 2, swatch, swatch), LAYERS[i]);
		legend_row(LAYERS[i].name, legend_value(now.*LAYERS[i].value));
	}
	painter.setPen(EDIScopeQtTheme::text_muted);
	painter.drawText(QRect(legend_left, y, live_width - legend_left - 10, metrics.height()), Qt::AlignRight | Qt::AlignVCenter, "kBit/s");
	y += line_height + 8;

	// the reception markers
	DrawMarker(painter, QPointF(legend_left + swatch / 2.0, y + metrics.height() / 2.0), false, MARKER_SIZE);
	legend_row("New DLS", QString());
	DrawMarker(painter, QPointF(legend_left + swatch / 2.0, y + metrics.height() / 2.0), true, MARKER_SIZE);
	legend_row("Slide", QString());

	// --- plot area ---
	EDIScopeQtHistoryAxis axis(plot, EDIScopeQtHistoryAxis::FIVE_MINUTES);

	// the reception markers, in their lane above the plot - the highlighted one last (on top), a
	// line across the plot down from it
	auto draw_markers = [&]() {
		const double lane_y = plot.top() - MARKER_LANE / 2.0;
		for(int pass = 0; pass < 2; pass++)
			for(size_t i = 0; i < markers.size(); i++) {
				bool is_highlighted = (int) i == highlighted;
				if(is_highlighted != (pass == 1))
					continue;
				double mx = axis.XForAge(markers[i].age_ms);
				if(is_highlighted) {
					painter.setPen(QPen(EDIScopeQtTheme::text_strong, 1.5, Qt::DashLine));
					painter.drawLine(QPointF(mx, lane_y), QPointF(mx, plot.bottom()));
				}
				DrawMarker(painter, QPointF(mx, lane_y), markers[i].slide, is_highlighted ? MARKER_SIZE_HIGHLIGHTED : MARKER_SIZE);
			}
	};

	// --- data: every value shown ---
	struct PERIOD {
		int64_t start;		// steady clock ms
		int64_t end;
		PAD_RATES rates;
	};
	std::vector<PERIOD> periods;
	double max_v = 0;
	for(const std::pair<int64_t, PAD_RATES>& sample : history)
		if(now_ms - sample.first <= EDIScopeQtHistoryAxis::FIVE_MINUTES.span_ms) {
			periods.push_back({sample.first - SAMPLE_MS, sample.first, sample.second});
			max_v = std::max(max_v, (double) sample.second.total);
		}

	painter.setFont(mono);
	if(history.empty()) {
		painter.setPen(EDIScopeQtTheme::text_muted);
		painter.drawText(plot, Qt::AlignCenter, empty_text);
		draw_markers();
		return;
	}

	// vertical scale: from 0 to the highest capacity shown, with a bit of room
	double step = NiceStep(std::max(1.0, max_v * 1.1), 5);
	max_v = std::max(step, std::ceil(max_v * 1.1 / step) * step);
	auto y_for = [&](double v) {return plot.bottom() - v / max_v * plot.height();};

	// grid, value labels
	for(double v = 0; v <= max_v + step / 2; v += step) {
		double gy = y_for(v);
		painter.setPen(EDIScopeQtTheme::border);
		painter.drawLine(QPointF(plot.left(), gy), QPointF(plot.right(), gy));
		painter.setPen(EDIScopeQtTheme::text_muted);
		painter.drawText(QRectF(live_width, gy - metrics.height() / 2.0, plot.left() - live_width - 6, metrics.height()), Qt::AlignRight | Qt::AlignVCenter,
				QString::number(v, 'f', step < 1 ? 1 : 0) + " kBit/s");
	}

	axis.Draw(painter, metrics, width());

	// --- each period: its layers stacked (not antialiased: no seam between two values, the hatching
	// continuous), its capacity a step of the line ---
	QPainterPath capacity;
	bool first = true;
	int64_t prev_end = 0;
	for(const PERIOD& p : periods) {
		double x_new = axis.XForAge(now_ms - p.end), x_old = axis.XForAge(now_ms - p.start);
		if(x_old - x_new < 0.1)
			continue;
		double base = 0;
		for(const LAYER& layer : LAYERS) {
			double value = p.rates.*layer.value;
			if(value > 0)
				FillLayer(painter, QRectF(QPointF(x_new, y_for(base + value)), QPointF(x_old, y_for(base))), layer);
			base += value;
		}

		// from the older side (right) to the newer one, joined to the next (newer) value unless apart
		QPointF older(x_old, y_for(p.rates.total)), newer(x_new, y_for(p.rates.total));
		if(first || p.start - prev_end > GAP_MS)
			capacity.moveTo(older);
		else
			capacity.lineTo(older);
		capacity.lineTo(newer);
		prev_end = p.end;
		first = false;
	}
	painter.setRenderHint(QPainter::Antialiasing, true);
	painter.setPen(QPen(EDIScopeQtTheme::text_strong, 1.6));
	painter.drawPath(capacity);

	painter.setRenderHint(QPainter::Antialiasing, false);
	painter.setPen(EDIScopeQtTheme::border);
	painter.setBrush(Qt::NoBrush);
	painter.drawRect(plot);

	draw_markers();
}


// --- EDIScopeQtPADBlock -----------------------------------------------------------------
EDIScopeQtPADBlock::EDIScopeQtPADBlock(QWidget *parent) : QWidget(parent) {
	QVBoxLayout *layout = new QVBoxLayout(this);
	layout->setContentsMargins(10, 6, 10, 8);
	layout->setSpacing(4);
	title = new QLabel(this);
	EDIScopeQtTheme::SetRole(title, "caption");
	layout->addWidget(title);
	body = new QVBoxLayout();
	body->setContentsMargins(0, 0, 0, 0);
	body->setSpacing(2);
	layout->addLayout(body, 1);
}

void EDIScopeQtPADBlock::paintEvent(QPaintEvent* /*event*/) {
	// the theme's colours at paint time: follows a theme change
	QPainter painter(this);
	painter.setRenderHint(QPainter::Antialiasing, true);
	painter.setPen(EDIScopeQtTheme::border);
	painter.setBrush(Qt::NoBrush);
	painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 4, 4);
}


// the time of a reception and how long ago, as on the graph's time axis: "14:32:05 · -1:12"
static QString ReceptionTime(int64_t received_ms, int64_t system_now_ms) {
	int s = (int) std::max<int64_t>(0, (system_now_ms - received_ms) / 1000);
	return QDateTime::fromMSecsSinceEpoch(received_ms).toString("HH:mm:ss")
			+ QString(" · -%1:%2").arg(s / 60).arg(s % 60, 2, 10, QChar('0'));
}

static int64_t ToMs(const std::chrono::system_clock::time_point& time) {
	return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
}

// a Dynamic Label message's text - empty: the display cleared (see PADDecoder)
static QString DynamicLabelText(const DL_STATE& dl, QString& charset_name) {
	charset_name.clear();
	if(dl.charset == -1 || dl.raw.empty())
		return QString();
	std::string name;
	std::string label = CharsetTools::ConvertTextToUTF8(&dl.raw[0], dl.raw.size(), dl.charset, false, &name);
	if(name.empty())
		return QString("(unsupported charset %1)").arg(dl.charset);
	charset_name = QString::fromStdString(name);
	return QString::fromStdString(label);
}

// the slide thumbnails (4:3, as a slide is 320x240 at most) at most this large - smaller if the
// window is narrow, but never narrower than their time
static const int THUMB_WIDTH = 80;
static const int THUMB_HEIGHT = 60;


// --- EDIScopeQtPADWindow -----------------------------------------------------------------
EDIScopeQtPADWindow::EDIScopeQtPADWindow(QWidget *main_window, StationsMonitor *monitor) :
		EDIScopeQtToolWindow(main_window), monitor(monitor), subchid(AUDIO_SERVICE::subchid_none), bitrate_kbps(0),
		hovered_kind(0), hovered_index(0) {
	setWindowTitle("PAD");
	resize(1250, 780);
	QVBoxLayout *layout = new QVBoxLayout(this);

	stats = new QLabel(this);
	stats->setFont(EDIScopeQtTheme::MonoFont());
	stats->setTextFormat(Qt::RichText);
	stats->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(stats);

	QLabel *note = new QLabel("The PAD (Programme Associated Data) of the selected service, taken from its audio bit rate: its capacity "
			"(F-PAD included), and what it carries - Dynamic Label (DL Plus included), MOT (slideshow, with its data group length "
			"indicators) and other (F-PAD, contents indicators, other applications); the rest up to the capacity is padding. Each "
			"value is the average over about 1 s. For an MP2 service the room an encoder reserves can't be told apart from the "
			"audio: only what is announced counts. The last 5 minutes, recorded for every service. Above the graph, the last Dynamic "
			"Label messages and slides received (hover one to highlight its marker); on the graph, a marker for every new Dynamic Label "
			"message and slide of the last 5 minutes.", this);
	note->setWordWrap(true);
	EDIScopeQtTheme::SetRole(note, "muted");
	layout->addWidget(note);

	issues_box = new QWidget(this);
	QHBoxLayout *issues_layout = new QHBoxLayout(issues_box);
	issues_layout->setContentsMargins(0, 4, 0, 4);
	issues_layout->setSpacing(8);
	issues_icon = new QLabel(issues_box);
	issues_layout->addWidget(issues_icon, 0, Qt::AlignTop);
	issues_text = new QLabel(issues_box);
	issues_text->setTextFormat(Qt::RichText);
	issues_text->setWordWrap(true);
	issues_text->setTextInteractionFlags(Qt::TextSelectableByMouse);
	issues_layout->addWidget(issues_text, 1);
	issues_box->hide();
	layout->addWidget(issues_box);

	graph = new EDIScopeQtPADGraph(this);
	layout->addWidget(graph, 1);

	// --- above the graph: the last Dynamic Label messages and slides ---
	header = new QWidget();
	QHBoxLayout *header_layout = new QHBoxLayout(header);
	header_layout->setContentsMargins(0, 0, 0, 0);
	header_layout->setSpacing(8);
	QFont mono = EDIScopeQtTheme::MonoFont();

	dl_block = new EDIScopeQtPADBlock(header);
	for(size_t i = 0; i < StationsMonitor::DLS_KEPT; i++) {
		DL_ROW& r = dl_rows[i];
		r.row = new QWidget(dl_block);
		QHBoxLayout *row_layout = new QHBoxLayout(r.row);
		row_layout->setContentsMargins(0, 0, 0, 0);
		row_layout->setSpacing(10);
		r.time = new QLabel(r.row);
		r.time->setFont(mono);
		r.time->setFixedWidth(QFontMetrics(mono).horizontalAdvance("00:00:00 · -00:00") + 4);
		EDIScopeQtTheme::SetRole(r.time, "muted");
		row_layout->addWidget(r.time);
		r.text = new QLabel(r.row);
		r.text->setTextFormat(Qt::PlainText);
		r.text->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);	// elided to the room left
		row_layout->addWidget(r.text, 1);
		r.row->installEventFilter(this);	// hovering highlights its marker on the graph
		dl_block->Body()->addWidget(r.row);
	}
	dl_block->Body()->addStretch(1);
	header_layout->addWidget(dl_block, 1);

	slides_block = new EDIScopeQtPADBlock(header);
	QHBoxLayout *cells_layout = new QHBoxLayout();
	cells_layout->setContentsMargins(0, 2, 0, 0);
	cells_layout->setSpacing(8);
	for(size_t i = 0; i < StationsMonitor::SLIDES_KEPT; i++) {
		SLIDE_CELL& c = slide_cells[i];
		QVBoxLayout *cell_layout = new QVBoxLayout();
		cell_layout->setContentsMargins(0, 0, 0, 0);
		cell_layout->setSpacing(1);
		c.image = new QLabel(slides_block);
		c.image->setFixedSize(THUMB_WIDTH, THUMB_HEIGHT);	// see FitSlideCells
		c.image->setAlignment(Qt::AlignCenter);
		c.image->setContextMenuPolicy(Qt::CustomContextMenu);
		c.image->installEventFilter(this);	// hovering shows the slide's popup, and highlights its marker
		c.image->setMouseTracking(true);	// so the popup follows the pointer
		connect(c.image, &QLabel::customContextMenuRequested, this, [this, i](const QPoint& pos) {
			if(i < slides.size() && !slides[i].image.isNull()) {
				popup->hide();
				EDIScopeQtSlideshow::ShowSlideMenu(this, slides[i].file, slides[i].image, slide_cells[i].image->mapToGlobal(pos), true);
			}
		});
		cell_layout->addWidget(c.image);
		for(QLabel **label : {&c.time, &c.age}) {
			*label = new QLabel(slides_block);
			(*label)->setFont(mono);
			(*label)->setAlignment(Qt::AlignCenter);
			(*label)->setFixedWidth(THUMB_WIDTH);
			EDIScopeQtTheme::SetRole(*label, "muted");
			cell_layout->addWidget(*label);
		}
		cells_layout->addLayout(cell_layout);
	}
	slides_block->Body()->addLayout(cells_layout);
	slides_block->Body()->addStretch(1);
	slides_block->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
	header_layout->addWidget(slides_block);

	graph->SetHeader(header);
	header->installEventFilter(this);	// resized: the thumbnails fitted again
	popup = new EDIScopeQtImagePopup(this);
	popup->hide();
	ClearReceptions("Dynamic Label", "Slideshow");

	QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
	connect(buttons, &QDialogButtonBox::rejected, this, &EDIScopeQtToolWindow::Dismiss);
	layout->addWidget(buttons);
	AddBackButton(layout);

	refresh_timer.setInterval(500);
	connect(&refresh_timer, &QTimer::timeout, this, &EDIScopeQtPADWindow::Refresh);
}

void EDIScopeQtPADWindow::showEvent(QShowEvent *event) {
	Refresh();
	refresh_timer.start();
	QWidget::showEvent(event);
}

void EDIScopeQtPADWindow::hideEvent(QHideEvent *event) {
	refresh_timer.stop();
	popup->hide();
	hovered_kind = 0;
	QWidget::hideEvent(event);
}

void EDIScopeQtPADWindow::resizeEvent(QResizeEvent *event) {
	EDIScopeQtToolWindow::resizeEvent(event);
	ElideDynamicLabels();
}

void EDIScopeQtPADWindow::SetService(int subchid, const QString& label, int bitrate_kbps) {
	this->subchid = subchid;
	this->label = label;
	this->bitrate_kbps = bitrate_kbps;
	popup->hide();
	hovered_kind = 0;
	setWindowTitle(subchid == AUDIO_SERVICE::subchid_none ? QString("PAD") : "PAD - " + label);
	if(isVisible())
		Refresh();
}

void EDIScopeQtPADWindow::Refresh() {
	pad_history_t history;
	bool now_known = false;
	PAD_RATES now;
	int64_t now_ms = SteadyNowMs();

	if(subchid == AUDIO_SERVICE::subchid_none) {
		issues_box->hide();
		ClearReceptions("Dynamic Label", "Slideshow");
		stats->setText("No service selected.");
		graph->SetData(history, now_ms, false, now, "No service selected - pick one in the services list.");
		return;
	}
	if(!monitor->GetPADHistory(subchid, history, now_known, now)) {
		issues_box->hide();
		ClearReceptions("Dynamic Label", "Slideshow");
		stats->setText("<b>" + label.toHtmlEscaped() + "</b>");
		graph->SetData(history, now_ms, false, now, "No PAD recorded for this service.");
		return;
	}
	graph->SetData(history, now_ms, now_known, now, "No PAD yet.");
	ShowIssues(history, now_ms);
	RefreshReceptions();

	// averages over the last 1 and 5 minutes, the highest value over everything kept (5 minutes at most)
	auto average = [&history, now_ms](int64_t span_ms, bool& found) {
		double sum = 0;
		size_t count = 0;
		for(const std::pair<int64_t, PAD_RATES>& sample : history)
			if(now_ms - sample.first <= span_ms) {
				sum += sample.second.total;
				count++;
			}
		found = count > 0;
		return found ? sum / count : 0;
	};
	QString text = "<b>" + label.toHtmlEscaped() + "</b> &nbsp;·&nbsp; Now: <b>" + (now_known ? Kbps(now.total) : QString("—")) + "</b>";
	if(now_known && bitrate_kbps > 0)
		text += QString(" (%1 % of %2 kBit/s)").arg(100.0 * now.total / bitrate_kbps, 0, 'f', 1).arg(bitrate_kbps);
	if(!history.empty()) {
		bool found_1, found_5;
		double avg_1 = average(60 * 1000, found_1), avg_5 = average(5 * 60 * 1000, found_5);
		double max_v = 0;
		for(const std::pair<int64_t, PAD_RATES>& sample : history)
			max_v = std::max(max_v, (double) sample.second.total);
		double kept_min = (now_ms - history.front().first) / 60000.0;
		text += QString(" &nbsp;·&nbsp; Average 1 min: %1 &nbsp;·&nbsp; 5 min: %2 &nbsp;·&nbsp; Max over %3 min: %4")
				.arg(found_1 ? Kbps(avg_1) : QString("—")).arg(found_5 ? Kbps(avg_5) : QString("—"))
				.arg((int) std::ceil(kept_min)).arg(Kbps(max_v));
	}
	stats->setText(text);
}

void EDIScopeQtPADWindow::ShowIssues(const pad_history_t& history, int64_t now_ms) {
	// each fault: how often over the history (5 minutes), and when last
	PAD_ISSUES sum;
	int64_t last_ci_omitted = -1, last_length_mismatch = -1;
	for(const std::pair<int64_t, PAD_RATES>& sample : history) {
		sum.Add(sample.second.issues);
		if(sample.second.issues.ci_omitted)
			last_ci_omitted = sample.first;
		if(sample.second.issues.length_mismatch)
			last_length_mismatch = sample.first;
	}
	if(!sum.Any()) {
		issues_box->hide();
		return;
	}

	auto quote = [](const QString& text) {return "<i>\u201C" + text.toHtmlEscaped() + "\u201D</i>";};
	auto times = [now_ms](size_t count, int64_t last) {
		return QString("%1 time%2 over the last 5 minutes, last %3").arg(count).arg(count == 1 ? "" : "s").arg(Ago(now_ms - last));
	};
	const QString warning = EDIScopeQtTheme::warning.name();
	QStringList parts;
	parts << "<b style=\"color: " + warning + ";\">PAD not conformant</b> - this service's PAD encoder breaks the standard: "
			"a receiver that follows it loses part of the PAD (e.g. slides never shown), others may cope.";
	if(sum.ci_omitted) {
		QString example = sum.ci_omitted_len >= 0
				? QString("an X-PAD of %1 bytes").arg(sum.ci_omitted_len) : QString("an X-PAD");
		example += " without contents indicator list, after ";
		example += sum.ci_omitted_prev_len == 0 ? QString("an audio frame/AU without X-PAD (e.g. an AU without PAD)")
				: QString("an X-PAD of %1 bytes").arg(sum.ci_omitted_prev_len);
		parts << "<b>X-PAD continued without contents indicators</b> (" + times(sum.ci_omitted, last_ci_omitted) + "): latest, " + example + ". "
				"ETSI EN 300 401, clause 7.4.2.1: " + quote("The contents indicator list may be omitted if both of the following conditions apply: "
				"the length of the X-PAD field is the same as in the previous DAB audio frame or DAB+ audio AU; [...]") + " - an AU without "
				"PAD counts as one without X-PAD (ETSI TS 102 563, clause 5.4.3). A receiver can't tell what such an X-PAD carries: the data "
				"group it continues (slide, Dynamic Label) is lost.";
	}
	if(sum.length_mismatch) {
		parts << "<b>X-PAD length not as announced</b> (" + times(sum.length_mismatch, last_length_mismatch) + QString("): latest, the contents "
				"indicators announce %1 bytes, the AU's PAD holds %2. ").arg(sum.announced_len).arg(sum.available_len) +
				"ETSI TS 102 563, clause 5.4.3: " + quote("If this length does not match the length of the X-PAD field derived from the length "
				"information within the data_stream_element(), then the decoder shall discard the X-PAD field.") + " What it carries is lost.";
	}
	issues_text->setText(parts.join("<br>"));
	int size = issues_text->fontMetrics().height() + 4;
	issues_icon->setPixmap(EDIScopeQtToolIcon::Warning(size));
	issues_icon->setFixedSize(size, size);
	issues_box->show();
}

void EDIScopeQtPADWindow::ClearReceptions(const QString& dl_title, const QString& slides_title) {
	dls.clear();
	dl_texts.clear();
	slides.clear();
	receptions.clear();
	popup->hide();
	dl_block->SetTitle(dl_title);
	slides_block->SetTitle(slides_title);
	for(DL_ROW& r : dl_rows) {
		r.time->clear();
		r.text->clear();
		r.row->setToolTip(QString());
	}
	for(SLIDE_CELL& c : slide_cells) {
		c.image->clear();
		c.time->clear();
		c.age->clear();
	}
	graph->SetMarkers({}, -1);
}

void EDIScopeQtPADWindow::RefreshReceptions() {
	const int64_t system_now_ms = QDateTime::currentMSecsSinceEpoch();

	// --- the Dynamic Label messages, the latest at the top ---
	std::vector<DL_RECEIVED> got_dls;
	monitor->GetDynamicLabels(subchid, got_dls);
	dls.assign(got_dls.rbegin(), got_dls.rend());
	dl_texts.clear();
	dl_block->SetTitle(dls.empty() ? QString("Dynamic Label - none received yet")
			: QString("Dynamic Label - the last %1 messages").arg(StationsMonitor::DLS_KEPT));
	for(size_t i = 0; i < StationsMonitor::DLS_KEPT; i++) {
		DL_ROW& r = dl_rows[i];
		if(i >= dls.size()) {
			r.time->clear();
			r.text->clear();
			r.row->setToolTip(QString());
			continue;
		}
		const DL_RECEIVED& d = dls[i];
		QString charset_name;
		QString text = DynamicLabelText(d.dl, charset_name);
		dl_texts.push_back(text);
		r.time->setText(ReceptionTime(ToMs(d.received), system_now_ms));
		EDIScopeQtTheme::SetRole(r.text, text.isEmpty() ? "muted" : "");

		// the tooltip: the whole text, its charset and DL Plus tags
		QString tooltip = text.isEmpty() ? QString("<i>Display cleared</i>") : "<b>" + text.toHtmlEscaped() + "</b>";
		tooltip += "<br>Received at " + QDateTime::fromMSecsSinceEpoch(ToMs(d.received)).toString("HH:mm:ss");
		if(!charset_name.isEmpty())
			tooltip += " &nbsp;·&nbsp; Charset: " + charset_name.toHtmlEscaped();
		for(const DL_PLUS_OBJECT& object : d.dl.dl_plus_objects)
			if(object.content_type != 0)	// DUMMY
				tooltip += "<br>" + QString::fromStdString(DynamicLabelDecoder::ConvertDLPlusContentTypeToString(object.content_type)).toHtmlEscaped()
						+ ": " + QString::fromStdString(object.text).toHtmlEscaped();
		if(r.row->toolTip() != tooltip) {
			r.row->setToolTip(tooltip);
			r.time->setToolTip(tooltip);
			r.text->setToolTip(tooltip);
		}
	}
	ElideDynamicLabels();

	// --- the slides, the latest on the left - each decoded once ---
	std::vector<MOT_FILE> got_slides;
	monitor->GetSlides(subchid, got_slides);
	std::vector<SHOWN_SLIDE> new_slides;
	bool changed = got_slides.size() != slides.size();
	for(std::vector<MOT_FILE>::const_reverse_iterator it = got_slides.rbegin(); it != got_slides.rend(); it++) {
		SHOWN_SLIDE shown;
		for(const SHOWN_SLIDE& old : slides)
			if(old.file.reception_end == it->reception_end && old.file.data == it->data) {
				shown = old;
				break;
			}
		if(shown.file.data.empty()) {
			shown.file = *it;
			if(EDIScopeQtSlideshow::DecodeSlide(*it, shown.image))
				shown.info = EDIScopeQtSlideshow::SlideInfo(*it, shown.image);
			else
				shown.info = "Slide that can't be decoded";
		}
		size_t i = new_slides.size();
		changed |= i >= slides.size() || slides[i].file.reception_end != shown.file.reception_end;
		new_slides.push_back(shown);
	}
	slides = new_slides;
	slides_block->SetTitle(slides.empty() ? QString("Slideshow - none received yet")
			: QString("Slideshow - the last %1 slides received").arg(StationsMonitor::SLIDES_KEPT));
	for(size_t i = 0; i < StationsMonitor::SLIDES_KEPT; i++) {
		SLIDE_CELL& c = slide_cells[i];
		if(i >= slides.size()) {
			c.image->clear();
			c.time->clear();
			c.age->clear();
			continue;
		}
		const SHOWN_SLIDE& shown = slides[i];
		if(changed)
			ShowThumbnail(i);
		int64_t received_ms = ToMs(shown.file.reception_end);
		if(received_ms) {
			QString time = ReceptionTime(received_ms, system_now_ms);
			c.time->setText(time.section(" · ", 0, 0));
			c.age->setText(time.section(" · ", 1, 1));
		} else {
			c.time->setText("—");
			c.age->clear();
		}
	}
	// the slide under the pointer replaced: its popup too
	if(changed && popup->isVisible() && hovered_kind == 2) {
		if(hovered_index < slides.size())
			popup->ShowAt(QCursor::pos(), slides[hovered_index].image, slides[hovered_index].info);
		else
			popup->hide();
	}

	receptions.clear();
	monitor->GetPADReceptions(subchid, receptions);
	UpdateMarkers(system_now_ms);
}

void EDIScopeQtPADWindow::ShowThumbnail(size_t index) {
	QLabel *label = slide_cells[index].image;
	if(slides[index].image.isNull())
		label->setText("?");
	else
		label->setPixmap(QPixmap::fromImage(slides[index].image.scaled(label->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
}

void EDIScopeQtPADWindow::FitSlideCells() {
	const size_t count = StationsMonitor::SLIDES_KEPT;
	const int spacing = 8, margins = 20, blocks_spacing = 8;
	const int min_width = QFontMetrics(EDIScopeQtTheme::MonoFont()).horizontalAdvance("00:00:00") + 4;
	int room = (header->width() - blocks_spacing) / 2 - margins - (int) (count - 1) * spacing;
	int width = std::max(min_width, std::min(THUMB_WIDTH, room / (int) count));
	int height = width * 3 / 4;
	if(slide_cells[0].image->width() == width && slide_cells[0].image->height() == height)
		return;

	for(size_t i = 0; i < count; i++) {
		SLIDE_CELL& c = slide_cells[i];
		c.image->setFixedSize(width, height);
		c.time->setFixedWidth(width);
		c.age->setFixedWidth(width);
		if(i < slides.size())
			ShowThumbnail(i);
	}
	// the header's height follows
	header->layout()->activate();
	graph->PlaceHeader();
	graph->update();
}

void EDIScopeQtPADWindow::ElideDynamicLabels() {
	for(size_t i = 0; i < StationsMonitor::DLS_KEPT; i++) {
		QLabel *label = dl_rows[i].text;
		if(i >= dl_texts.size())
			continue;
		if(dl_texts[i].isEmpty())
			label->setText("(display cleared)");
		else
			label->setText(label->fontMetrics().elidedText(dl_texts[i], Qt::ElideRight, std::max(10, label->width())));
	}
}

void EDIScopeQtPADWindow::UpdateMarkers(int64_t system_now_ms) {
	// the reception under the pointer, if any
	int64_t hovered_ms = 0;
	if(hovered_kind == 1 && hovered_index < dls.size())
		hovered_ms = ToMs(dls[hovered_index].received);
	else if(hovered_kind == 2 && hovered_index < slides.size())
		hovered_ms = ToMs(slides[hovered_index].file.reception_end);

	// a marker for each reception within the graph's time span
	std::vector<EDIScopeQtPADGraph::MARKER> markers;
	int highlighted = -1;
	for(const PAD_RECEPTION& reception : receptions) {
		int64_t age = system_now_ms - reception.received_ms;
		if(age < 0 || age > StationsMonitor::PAD_HISTORY_MS)
			continue;
		if(hovered_ms && reception.received_ms == hovered_ms && reception.slide == (hovered_kind == 2))
			highlighted = (int) markers.size();
		markers.push_back({age, reception.slide});
	}
	graph->SetMarkers(markers, highlighted);
}

bool EDIScopeQtPADWindow::eventFilter(QObject *watched, QEvent *event) {
	if(watched == header) {
		if(event->type() == QEvent::Resize) {
			FitSlideCells();
			ElideDynamicLabels();
		}
		return EDIScopeQtToolWindow::eventFilter(watched, event);
	}

	auto hover = [&](int kind, size_t index) {
		hovered_kind = kind;
		hovered_index = index;
		UpdateMarkers(QDateTime::currentMSecsSinceEpoch());
	};

	for(size_t i = 0; i < StationsMonitor::DLS_KEPT; i++) {
		if(watched != dl_rows[i].row)
			continue;
		if(event->type() == QEvent::Enter)
			hover(1, i);
		else if((event->type() == QEvent::Leave || event->type() == QEvent::Hide) && hovered_kind == 1 && hovered_index == i)
			hover(0, 0);
		return EDIScopeQtToolWindow::eventFilter(watched, event);
	}

	for(size_t i = 0; i < StationsMonitor::SLIDES_KEPT; i++) {
		if(watched != slide_cells[i].image)
			continue;
		switch(event->type()) {
		case QEvent::Enter:
			hover(2, i);
			if(i < slides.size())
				popup->ShowAt(QCursor::pos(), slides[i].image, slides[i].info);
			break;
		case QEvent::MouseMove:
			if(popup->isVisible())
				popup->FollowCursor(QCursor::pos());
			break;
		case QEvent::Leave:
		case QEvent::Hide:
			popup->hide();
			if(hovered_kind == 2 && hovered_index == i)
				hover(0, 0);
			break;
		case QEvent::ToolTip:
			return true;	// the popup replaces the regular tooltip
		default:
			break;
		}
		break;
	}
	return EDIScopeQtToolWindow::eventFilter(watched, event);
}
