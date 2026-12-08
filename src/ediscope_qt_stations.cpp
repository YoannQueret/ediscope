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

#include "ediscope_qt_stations.h"
#include "ediscope_qt_meters.h"
#include "ediscope_qt_pad.h"
#include "ediscope_qt_sls.h"
#include "ediscope_qt_theme.h"
#include "fic_decoder.h"

#include <algorithm>

#include <QCursor>
#include <QHBoxLayout>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QStyle>
#include <QTextLayout>
#include <QVBoxLayout>


// --- EDIScopeQtStationLevelMeter -----------------------------------------------------------------
static const int METER_LABEL_WIDTH = 16;	// "L"/"R" (or "M") left of the bars
static const int METER_RIGHT_MARGIN = 10;	// room for the "0" label, centred on its tick
static const int METER_BARS_HEIGHT = 27;	// whatever the channel count (in mono, one bar spans it)
static const int METER_BAR_GAP = 3;
static const std::chrono::seconds METER_PEAK_HOLD_DURATION{2};

static QFont MeterFont(const QWidget *widget) {
	QFont font = widget->font();
	font.setPointSizeF(font.pointSizeF() * 0.75);
	return font;
}

EDIScopeQtStationLevelMeter::EDIScopeQtStationLevelMeter(QWidget *parent) : QWidget(parent) {
	setMinimumWidth(180);
	setMinimumHeight(METER_BARS_HEIGHT + QFontMetrics(MeterFont(this)).height() + 8);
	setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	setToolTip("Audio level (dBFS), with the peak of the last 2 seconds");
	Reset();
}

void EDIScopeQtStationLevelMeter::SetLevels(const std::vector<double>& dbfs) {
	if(dbfs.empty())
		return;
	auto now = std::chrono::steady_clock::now();
	if(dbfs.size() != levels_dbfs.size()) {
		levels_dbfs.assign(dbfs.size(), EDIScopeQtLevelMeter::min_dbfs);
		peak_dbfs.assign(dbfs.size(), EDIScopeQtLevelMeter::min_dbfs);
		peak_time.assign(dbfs.size(), now);
	}

	for(size_t i = 0; i < dbfs.size(); i++) {
		double clamped = std::min(std::max(dbfs[i], EDIScopeQtLevelMeter::min_dbfs), EDIScopeQtLevelMeter::max_dbfs);
		levels_dbfs[i] = clamped;
		// new peak, or the held one is older than the hold duration: (re)start the hold from here
		if(clamped >= peak_dbfs[i] || now - peak_time[i] > METER_PEAK_HOLD_DURATION) {
			peak_dbfs[i] = clamped;
			peak_time[i] = now;
		}
	}
	update();
}

void EDIScopeQtStationLevelMeter::Reset() {
	size_t channels = std::max((size_t) 2, levels_dbfs.size());
	levels_dbfs.assign(channels, EDIScopeQtLevelMeter::min_dbfs);
	peak_dbfs.assign(channels, EDIScopeQtLevelMeter::min_dbfs);
	peak_time.assign(channels, std::chrono::steady_clock::now());
	update();
}

void EDIScopeQtStationLevelMeter::paintEvent(QPaintEvent* /*event*/) {
	QPainter painter(this);
	QFont small_font = MeterFont(this);
	painter.setFont(small_font);
	QFontMetricsF metrics(small_font);

	const double left = METER_LABEL_WIDTH;
	const double width = std::max(0.0, (double) this->width() - left - METER_RIGHT_MARGIN);
	const double scale_height = metrics.height() + 4;
	const double top = std::max(0.0, ((double) height() - METER_BARS_HEIGHT - scale_height) / 2);
	auto x_of = [&](double dbfs) {return left + width * EDIScopeQtLevelMeter::LevelToFraction(dbfs);};

	// one bar per channel (left first), all of them together always as high
	size_t channels = levels_dbfs.size();
	double bar_height = (METER_BARS_HEIGHT - (double) (channels - 1) * METER_BAR_GAP) / channels;
	for(size_t ch = 0; ch < channels; ch++) {
		double y = top + ch * (bar_height + METER_BAR_GAP);

		painter.setPen(EDIScopeQtTheme::meter_channel);
		QString channel_name = channels == 2 ? (ch == 0 ? "L" : "R") : (channels == 1 ? "M" : QString::number(ch + 1));
		painter.drawText(QRectF(0, y, left - 4, bar_height), Qt::AlignRight | Qt::AlignVCenter, channel_name);

		// background represents the unfilled part of the bar
		painter.fillRect(QRectF(left, y, width, bar_height), EDIScopeQtTheme::meter_track);

		// colour zones, revealed up to the current level
		painter.save();
		painter.setClipRect(QRectF(left, y, x_of(levels_dbfs[ch]) - left, bar_height));
		double x_mid = x_of(EDIScopeQtLevelMeter::zone_mid_dbfs);
		double x_high = x_of(EDIScopeQtLevelMeter::zone_high_dbfs);
		painter.fillRect(QRectF(left, y, x_mid - left, bar_height), QColor(EDIScopeQtLevelMeter::zone_low));
		painter.fillRect(QRectF(x_mid, y, x_high - x_mid, bar_height), QColor(EDIScopeQtLevelMeter::zone_mid));
		painter.fillRect(QRectF(x_high, y, left + width - x_high, bar_height), QColor(EDIScopeQtLevelMeter::zone_high));
		painter.restore();

		// peak-hold marker: highest level reached in the last 2 seconds
		double peak_x = x_of(peak_dbfs[ch]);
		painter.fillRect(QRectF(std::min(peak_x - 1, left + width - 2), y, 2, bar_height), EDIScopeQtTheme::meter_peak);

		painter.setPen(EDIScopeQtTheme::meter_border);
		painter.setBrush(Qt::NoBrush);
		painter.drawRect(QRectF(left + 0.5, y + 0.5, width - 1, bar_height - 1));
	}

	// dB scale below the bars (closer spacing near 0dBFS reflects the non-linear scale)
	static const double ticks[] = {0, -3, -6, -12, -20, -40, -60};
	double scale_y = top + METER_BARS_HEIGHT + 1;
	for(double tick : ticks) {
		double x = x_of(tick);
		painter.setPen(EDIScopeQtTheme::meter_tick);
		painter.drawLine(QPointF(x, scale_y), QPointF(x, scale_y + 3));

		QString label = QString::number((int) tick);
		double label_width = metrics.horizontalAdvance(label);
		painter.setPen(EDIScopeQtTheme::meter_label);
		painter.drawText(QRectF(x - label_width / 2 - 1, scale_y + 3, label_width + 2, metrics.height()), Qt::AlignCenter, label);
	}
}


// --- EDIScopeQtStationTile -----------------------------------------------------------------
static const int SLIDE_WIDTH = 120;	// a 320x240 slide, scaled down
static const int SLIDE_HEIGHT = 90;
static const int DL_LINES = 2;
static const QString PLAYING_TEXT = "▶ Playing";
static const QString PAD_TOOLTIP = "The PAD capacity (Dynamic Label, slideshow...), F-PAD included, over the last second - taken from the audio bit rate";

EDIScopeQtStationTile::EDIScopeQtStationTile(int sid, const AUDIO_SERVICE& audio_service, QWidget *parent) :
		QFrame(parent), has_slideshow(false), shown_dl_serial(0), shown_slide_serial(0), polls_without_audio(0), sid(sid), audio_service(audio_service) {
	setObjectName("stationTile");
	setMinimumWidth(min_width);
	setCursor(Qt::PointingHandCursor);
	setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

	QVBoxLayout *layout = new QVBoxLayout(this);
	layout->setContentsMargins(10, 8, 10, 8);
	layout->setSpacing(6);

	QHBoxLayout *top = new QHBoxLayout();
	top->setSpacing(12);

	QGridLayout *info = new QGridLayout();
	info->setHorizontalSpacing(8);
	info->setVerticalSpacing(2);
	// key_extra: right of the key (e.g. an icon); value_lead: left of the value (e.g. a warning)
	auto add_row = [&](int row, const QString& key, QWidget *key_extra = nullptr, QWidget *value_lead = nullptr) {
		QLabel *key_label = new QLabel(key, this);
		EDIScopeQtTheme::SetRole(key_label, "caption");
		QLabel *value_label = new QLabel(this);
		value_label->setTextFormat(Qt::PlainText);
		value_label->setMinimumWidth(140);
		if(key_extra) {
			QWidget *key_box = new QWidget(this);
			QHBoxLayout *key_layout = new QHBoxLayout(key_box);
			key_layout->setContentsMargins(0, 0, 0, 0);
			key_layout->setSpacing(6);
			key_layout->addWidget(key_label);
			key_layout->addWidget(key_extra);
			key_layout->addStretch(1);
			info->addWidget(key_box, row, 0);
		} else {
			info->addWidget(key_label, row, 0);
		}
		if(value_lead) {
			QWidget *value_box = new QWidget(this);
			QHBoxLayout *value_layout = new QHBoxLayout(value_box);
			value_layout->setContentsMargins(0, 0, 0, 0);
			value_layout->setSpacing(4);
			value_layout->addWidget(value_lead);
			value_layout->addWidget(value_label, 1);
			info->addWidget(value_box, row, 1);
		} else {
			info->addWidget(value_label, row, 1);
		}
		return value_label;
	};
	label_value = add_row(0, "Service label");
	label_value->setStyleSheet("font-weight: 700;");
	mode_value = add_row(1, "Audio mode");
	bitrate_value = add_row(2, "Bit-rate");
	// its graph: the icon alone (a click on the rest of the tile plays the station)
	EDIScopeQtIconButton *pad_graph = new EDIScopeQtIconButton(EDIScopeQtIconButton::Icon::GRAPH, "Click for the PAD of this station over the last 5 minutes", this);
	pad_graph->setCursor(Qt::PointingHandCursor);
	connect(pad_graph, &QAbstractButton::clicked, this, &EDIScopeQtStationTile::PADGraphClicked);
	// its conformance faults over the last 10 s, if any: a warning in front of the value
	pad_warning = new QLabel(this);
	pad_warning->setCursor(Qt::PointingHandCursor);
	pad_warning->installEventFilter(this);	// a click: the PAD graph, where the faults are described
	pad_warning->hide();
	pad_value = add_row(3, "PAD", pad_graph, pad_warning);
	pad_value->setToolTip(PAD_TOOLTIP);
	samplerate_value = add_row(4, "Sample-rate");
	info->setRowStretch(5, 1);
	top->addLayout(info);

	slide_label = new QLabel(this);
	slide_label->setObjectName("stationSlide");
	slide_label->setFixedSize(SLIDE_WIDTH, SLIDE_HEIGHT);
	slide_label->setAlignment(Qt::AlignCenter);
	slide_label->installEventFilter(this);	// hovering shows the slide's popup
	slide_label->setMouseTracking(true);	// so the popup follows the pointer
	top->addWidget(slide_label, 0, Qt::AlignVCenter);

	meter = new EDIScopeQtStationLevelMeter(this);
	top->addWidget(meter, 1, Qt::AlignVCenter);
	layout->addLayout(top);

	QHBoxLayout *bottom = new QHBoxLayout();
	bottom->setSpacing(8);
	dl_label = new QLabel(this);
	dl_label->setTextFormat(Qt::PlainText);
	dl_label->setAlignment(Qt::AlignLeft | Qt::AlignTop);
	dl_label->setFixedHeight(DL_LINES * dl_label->fontMetrics().lineSpacing() + 2);
	// a long label must not widen the tile: it is elided to its width instead (see ShowDynamicLabel)
	dl_label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
	bottom->addWidget(dl_label, 1);

	playing_label = new QLabel(this);
	playing_label->setObjectName("stationPlaying");
	QFont bold = playing_label->font();
	bold.setBold(true);
	// always as wide, shown or not: the label beside it never reflows
	playing_label->setFixedWidth(QFontMetrics(bold).horizontalAdvance(PLAYING_TEXT) + 6);
	playing_label->setAlignment(Qt::AlignRight | Qt::AlignBottom);
	bottom->addWidget(playing_label, 0, Qt::AlignBottom);
	layout->addLayout(bottom);

	popup = new EDIScopeQtImagePopup(this);
	popup->hide();

	setToolTip("Click to play this station");
	ResetState();
}

void EDIScopeQtStationTile::SetInfo(const QString& label, int bitrate_kbps, bool has_slideshow) {
	label_value->setText(label);
	bitrate_value->setText(bitrate_kbps > 0 ? QString::number(bitrate_kbps) + " kBit/s" : "-");
	this->has_slideshow = has_slideshow;
}

void EDIScopeQtStationTile::SetSelected(bool selected) {
	if(property("selected").toBool() == selected)
		return;
	// the frame (via the style sheet) and a symbol with a text - not the colour alone
	setProperty("selected", selected);
	style()->unpolish(this);
	style()->polish(this);
	playing_label->setText(selected ? PLAYING_TEXT : QString());
	setToolTip(selected ? "Click to stop playing this station" : "Click to play this station");
}

void EDIScopeQtStationTile::ResetState() {
	state = STATION_STATE();
	shown_dl_serial = 0;
	shown_slide_serial = 0;
	polls_without_audio = 0;

	mode_value->setText("-");
	pad_value->setText("-");
	pad_warning->hide();
	pad_value->setToolTip(PAD_TOOLTIP);
	samplerate_value->setText("-");
	meter->Reset();
	dl_text.clear();
	ShowDynamicLabel();
	slide_label->setPixmap(QPixmap());
	slide_label->setText("No slide");
	slide_image = QImage();
	slide_info.clear();
	if(popup->isVisible())
		ShowSlidePopup();
}

void EDIScopeQtStationTile::Refresh() {
	if(state.format_known) {
		mode_value->setText(QString::fromStdString(state.format.codec + ", " + state.format.mode));
		samplerate_value->setText(state.format.samplerate_khz ? QString::number(state.format.samplerate_khz) + " kHz" : "-");
	}
	pad_value->setText(state.pad_known ? QString::number(state.pad.total, 'f', 1) + " kBit/s" : "-");
	QString issues = EDIScopeQtPADIssues::Summary(state.pad_issues);
	if(issues.isEmpty()) {
		pad_warning->hide();
		pad_value->setToolTip(PAD_TOOLTIP);
	} else {
		issues += "\nClick for details (the PAD graph)";
		int size = pad_value->fontMetrics().height();
		pad_warning->setPixmap(EDIScopeQtToolIcon::Warning(size));
		pad_warning->setFixedSize(size, size);
		pad_warning->setToolTip(issues);
		pad_value->setToolTip(issues);
		pad_warning->show();
	}

	// no audio decoded for a while (e.g. the sub-channel is gone): the meter falls back
	if(!state.levels_dbfs.empty()) {
		meter->SetLevels(state.levels_dbfs);
		polls_without_audio = 0;
	} else if(++polls_without_audio == 5) {
		meter->Reset();
	}

	if(state.dl_serial != shown_dl_serial) {
		shown_dl_serial = state.dl_serial;
		dl_text.clear();
		// a clear display command (no charset) - or an unsupported charset - leaves it empty
		if(state.dl.charset != -1 && !state.dl.raw.empty()) {
			std::string charset_name;
			std::string text = CharsetTools::ConvertTextToUTF8(&state.dl.raw[0], state.dl.raw.size(), state.dl.charset, false, &charset_name);
			if(!charset_name.empty())
				dl_text = QString::fromStdString(text);
		}
		ShowDynamicLabel();
	}

	if(state.slide_serial != shown_slide_serial) {
		shown_slide_serial = state.slide_serial;
		const MOT_FILE& slide = state.slide;
		const char *format = nullptr;
		if(slide.content_sub_type == MOT_FILE::CONTENT_SUB_TYPE_JFIF)
			format = "JPEG";
		else if(slide.content_sub_type == MOT_FILE::CONTENT_SUB_TYPE_PNG)
			format = "PNG";

		QImage image;
		if(!slide.data.empty() && image.loadFromData(slide.data.data(), (int) slide.data.size(), format)) {
			qreal ratio = devicePixelRatioF();
			QPixmap pixmap = QPixmap::fromImage(image).scaled(QSize(SLIDE_WIDTH, SLIDE_HEIGHT) * ratio, Qt::KeepAspectRatio, Qt::SmoothTransformation);
			pixmap.setDevicePixelRatio(ratio);
			slide_label->setPixmap(pixmap);
			slide_image = image;
			slide_info = EDIScopeQtSlideshow::SlideInfo(slide, image);
		} else if(slide.data.empty()) {
			slide_label->setPixmap(QPixmap());
			slide_label->setText("No slide");
			slide_image = QImage();
			slide_info.clear();
		}
		// else: a slide that can't be decoded - the previous one stays

		// a new slide while the pointer is on it: refresh the popup already shown
		if(popup->isVisible() && slide_label->underMouse())
			ShowSlidePopup();
	}
}

void EDIScopeQtStationTile::ShowSlidePopup() {
	if(!slide_image.isNull())
		popup->ShowAt(QCursor::pos(), slide_image, slide_info);
	else if(has_slideshow)
		popup->ShowAt(QCursor::pos(), QImage(), "Waiting for slide...");
	else
		popup->hide();
}

bool EDIScopeQtStationTile::eventFilter(QObject *watched, QEvent *event) {
	// the PAD warning: its graph, not playing the station (as a click on the rest of the tile)
	if(watched == pad_warning && event->type() == QEvent::MouseButtonPress) {
		if(static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton)
			emit PADGraphClicked();
		return true;
	}

	// hovering the slide shows the same popup as the main window's slideshow
	if(watched == slide_label) {
		switch(event->type()) {
		case QEvent::Enter:
			ShowSlidePopup();
			break;
		case QEvent::MouseMove:
			if(popup->isVisible())
				popup->FollowCursor(QCursor::pos());
			break;
		case QEvent::Leave:
		case QEvent::Hide:
			popup->hide();
			break;
		case QEvent::ToolTip:
			return true;	// the popup replaces the regular tooltip
		default:
			break;
		}
	}
	return QFrame::eventFilter(watched, event);
}

void EDIScopeQtStationTile::ShowDynamicLabel() {
	dl_label->setToolTip(dl_text);
	int width = dl_label->width();
	if(dl_text.isEmpty() || width <= 0) {
		dl_label->setText(dl_text);
		return;
	}

	// the label wrapped on DL_LINES lines at most, the last one elided if there is more
	QFontMetrics metrics(dl_label->font());
	QTextLayout text_layout(dl_text, dl_label->font());
	text_layout.beginLayout();
	QStringList lines;
	while((int) lines.size() < DL_LINES) {
		QTextLine line = text_layout.createLine();
		if(!line.isValid())
			break;
		line.setLineWidth(width);
		if((int) lines.size() == DL_LINES - 1) {
			lines << metrics.elidedText(dl_text.mid(line.textStart()).trimmed(), Qt::ElideRight, width);
			break;
		}
		lines << dl_text.mid(line.textStart(), line.textLength()).trimmed();
	}
	text_layout.endLayout();
	dl_label->setText(lines.join("\n"));
}

void EDIScopeQtStationTile::mousePressEvent(QMouseEvent *event) {
	if(event->button() == Qt::LeftButton)
		emit Clicked();
	QFrame::mousePressEvent(event);
}

void EDIScopeQtStationTile::resizeEvent(QResizeEvent *event) {
	QFrame::resizeEvent(event);
	ShowDynamicLabel();
}


// --- EDIScopeQtStationsWindow -----------------------------------------------------------------
EDIScopeQtStationsWindow::EDIScopeQtStationsWindow(QWidget *parent, StationsMonitor *monitor) :
		EDIScopeQtToolWindow(parent), monitor(monitor), selected_sid(LISTED_SERVICE::sid_none), columns(0) {
	setWindowTitle("Stations");
	resize(1280, 760);

	QVBoxLayout *layout = new QVBoxLayout(this);
	layout->setContentsMargins(10, 10, 10, 10);
	layout->setSpacing(8);

	summary_label = new QLabel(this);
	EDIScopeQtTheme::SetRole(summary_label, "note");
	layout->addWidget(summary_label);

	empty_label = new QLabel("No audio service in the ensemble (yet).", this);
	empty_label->setAlignment(Qt::AlignCenter);
	EDIScopeQtTheme::SetRole(empty_label, "message");
	layout->addWidget(empty_label, 1);

	scroll_area = new QScrollArea(this);
	scroll_area->setWidgetResizable(true);
	scroll_area->setFrameShape(QFrame::NoFrame);
	scroll_area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	grid_widget = new QWidget(scroll_area);
	QVBoxLayout *grid_box = new QVBoxLayout(grid_widget);
	grid_box->setContentsMargins(0, 0, 0, 0);
	grid_layout = new QGridLayout();
	grid_layout->setContentsMargins(0, 0, 0, 0);
	grid_layout->setSpacing(10);
	grid_box->addLayout(grid_layout);
	grid_box->addStretch(1);	// the tiles keep to the top
	scroll_area->setWidget(grid_widget);
	scroll_area->viewport()->installEventFilter(this);
	layout->addWidget(scroll_area, 1);

	refresh_timer.setInterval(100);
	connect(&refresh_timer, &QTimer::timeout, this, &EDIScopeQtStationsWindow::Refresh);

	SetStations({});
}

void EDIScopeQtStationsWindow::SetStations(const std::vector<STATION_INFO>& stations) {
	// tiles kept (same service, same sub-channel) keep what they show
	std::vector<EDIScopeQtStationTile*> new_tiles;
	std::vector<STATION_CONFIG> configs;
	for(const STATION_INFO& station : stations) {
		EDIScopeQtStationTile *tile = nullptr;
		std::vector<EDIScopeQtStationTile*>::iterator it = std::find_if(tiles.begin(), tiles.end(), [&](EDIScopeQtStationTile *t) {
			return t && t->sid == station.sid && t->audio_service == station.audio_service;
		});
		if(it != tiles.end()) {
			tile = *it;
			*it = nullptr;
		} else {
			tile = new EDIScopeQtStationTile(station.sid, station.audio_service, grid_widget);
			int sid = station.sid;
			connect(tile, &EDIScopeQtStationTile::Clicked, this, [this, sid]() {emit StationClicked(sid);});
			connect(tile, &EDIScopeQtStationTile::PADGraphClicked, this, [this, sid]() {emit PADGraphRequested(sid);});
		}
		tile->SetInfo(station.label, station.bitrate_kbps, station.sls_app_type != LISTED_SERVICE::sls_app_type_none);
		tile->SetSelected(station.sid == selected_sid);
		new_tiles.push_back(tile);
		STATION_CONFIG config;
		config.audio_service = station.audio_service;
		config.sls_app_type = station.sls_app_type;
		configs.push_back(config);
	}
	for(EDIScopeQtStationTile *tile : tiles) {
		if(!tile)
			continue;
		grid_layout->removeWidget(tile);
		tile->deleteLater();
	}
	tiles = new_tiles;
	monitor->SetStations(configs);

	summary_label->setText(QString("%1 station%2 - click a station to play it, click it again to stop. The audio levels are only measured while the stations are shown.")
			.arg(tiles.size()).arg(tiles.size() == 1 ? "" : "s"));
	empty_label->setVisible(tiles.empty());
	scroll_area->setVisible(!tiles.empty());
	Relayout(true);
}

void EDIScopeQtStationsWindow::SetSelected(int sid) {
	selected_sid = sid;
	for(EDIScopeQtStationTile *tile : tiles)
		tile->SetSelected(tile->sid == sid);
}

void EDIScopeQtStationsWindow::Clear() {
	monitor->Reset();
	for(EDIScopeQtStationTile *tile : tiles)
		tile->ResetState();
}

void EDIScopeQtStationsWindow::Refresh() {
	for(EDIScopeQtStationTile *tile : tiles)
		if(monitor->GetState(tile->audio_service.subchid, tile->state))
			tile->Refresh();
}

void EDIScopeQtStationsWindow::Relayout(bool force) {
	// as many columns as the width allows
	int spacing = grid_layout->horizontalSpacing();
	int width = scroll_area->viewport()->width();
	int new_columns = std::max(1, (width + spacing) / (EDIScopeQtStationTile::min_width + spacing));
	if(!force && new_columns == columns)
		return;
	columns = new_columns;

	// the layout items only, not the tiles
	while(QLayoutItem *item = grid_layout->takeAt(0))
		delete item;
	for(int c = 0; c < std::max(columns, grid_layout->columnCount()); c++)
		grid_layout->setColumnStretch(c, c < columns ? 1 : 0);
	for(size_t i = 0; i < tiles.size(); i++)
		grid_layout->addWidget(tiles[i], (int) i / columns, (int) i % columns);
}

bool EDIScopeQtStationsWindow::eventFilter(QObject *watched, QEvent *event) {
	if(watched == scroll_area->viewport() && event->type() == QEvent::Resize)
		Relayout(false);
	return QWidget::eventFilter(watched, event);
}

void EDIScopeQtStationsWindow::showEvent(QShowEvent *event) {
	Relayout(true);
	Refresh();
	refresh_timer.start();
	QWidget::showEvent(event);
}

void EDIScopeQtStationsWindow::hideEvent(QHideEvent *event) {
	refresh_timer.stop();
	QWidget::hideEvent(event);
}

void EDIScopeQtStationsWindow::ApplyTheme() {
	for(EDIScopeQtStationLevelMeter *meter : findChildren<EDIScopeQtStationLevelMeter*>())
		meter->update();
}
