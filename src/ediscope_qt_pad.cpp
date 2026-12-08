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

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

#include <QDialogButtonBox>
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
EDIScopeQtPADGraph::EDIScopeQtPADGraph(QWidget *parent) : QWidget(parent), now_ms(0), now_known(false) {
	setMinimumSize(700, 300);
}

void EDIScopeQtPADGraph::SetData(const pad_history_t& history, int64_t now_ms, bool now_known, const PAD_RATES& now, const QString& empty_text) {
	this->history = history;
	this->now_ms = now_ms;
	this->now_known = now_known;
	this->now = now;
	this->empty_text = empty_text;
	update();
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

	// --- the live value and the legend (with each layer's live value), left of the graph ---
	const int live_width = std::max(big_metrics.horizontalAdvance("00.0 kBit/s"), metrics.horizontalAdvance("— Capacity  00.0")) + 24;
	const int line_height = metrics.height() + 4;
	int y = height() / 2 - big_metrics.height() - 2 * line_height;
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

	// --- plot area ---
	const int axis_width = metrics.horizontalAdvance("00.0 kBit/s") + 10;
	const int top = metrics.height() + 12, bottom = metrics.height() + 10, right = 12;
	QRect plot(live_width + axis_width, top, std::max(50, width() - live_width - axis_width - right), std::max(50, height() - top - bottom));
	EDIScopeQtHistoryAxis axis(plot, EDIScopeQtHistoryAxis::FIVE_MINUTES);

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
		painter.drawText(QRectF(live_width, gy - metrics.height() / 2.0, axis_width - 6, metrics.height()), Qt::AlignRight | Qt::AlignVCenter,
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
}


// --- EDIScopeQtPADWindow -----------------------------------------------------------------
EDIScopeQtPADWindow::EDIScopeQtPADWindow(QWidget *main_window, StationsMonitor *monitor) :
		EDIScopeQtToolWindow(main_window), monitor(monitor), subchid(AUDIO_SERVICE::subchid_none), bitrate_kbps(0) {
	setWindowTitle("PAD");
	resize(1150, 560);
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
			"audio: only what is announced counts. The last 5 minutes, recorded for every service.", this);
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
	QWidget::hideEvent(event);
}

void EDIScopeQtPADWindow::SetService(int subchid, const QString& label, int bitrate_kbps) {
	this->subchid = subchid;
	this->label = label;
	this->bitrate_kbps = bitrate_kbps;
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
		stats->setText("No service selected.");
		graph->SetData(history, now_ms, false, now, "No service selected - pick one in the services list.");
		return;
	}
	if(!monitor->GetPADHistory(subchid, history, now_known, now)) {
		issues_box->hide();
		stats->setText("<b>" + label.toHtmlEscaped() + "</b>");
		graph->SetData(history, now_ms, false, now, "No PAD recorded for this service.");
		return;
	}
	graph->SetData(history, now_ms, now_known, now, "No PAD yet.");
	ShowIssues(history, now_ms);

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
