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

#ifndef EDISCOPE_QT_STATIONS_H_
#define EDISCOPE_QT_STATIONS_H_

#include <chrono>
#include <vector>

#include <QFrame>
#include <QGridLayout>
#include <QLabel>
#include <QScrollArea>
#include <QTimer>
#include <QWidget>

#include "stations_monitor.h"

class EDIScopeQtImagePopup;


// --- EDIScopeQtStationLevelMeter -----------------------------------------------------------------
// horizontal peak level meter of one station: one bar per channel, with the same scale, colour
// zones and 2 s peak hold as the selected service's (vertical) meter
class EDIScopeQtStationLevelMeter : public QWidget {
	Q_OBJECT
private:
	std::vector<double> levels_dbfs;
	std::vector<double> peak_dbfs;
	std::vector<std::chrono::steady_clock::time_point> peak_time;
protected:
	void paintEvent(QPaintEvent *event) override;
public:
	EDIScopeQtStationLevelMeter(QWidget *parent = nullptr);
	void SetLevels(const std::vector<double>& dbfs);
	void Reset();
};


// --- EDIScopeQtStationTile -----------------------------------------------------------------
// one station: its label and audio format, slide, level and Dynamic Label - a click plays it (or
// stops it, if it is the one playing)
class EDIScopeQtStationTile : public QFrame {
	Q_OBJECT
private:
	QLabel *label_value;
	QLabel *mode_value;
	QLabel *bitrate_value;
	QLabel *samplerate_value;
	QLabel *slide_label;
	EDIScopeQtStationLevelMeter *meter;
	QLabel *dl_label;
	QLabel *playing_label;
	// on hover over the slide, as in the main window's slideshow: the slide at its normal size and
	// what is known about it
	EDIScopeQtImagePopup *popup;
	QImage slide_image;
	QString slide_info;
	bool has_slideshow;	// signalled (FIG 0/13): "waiting for slide" until one is received
	void ShowSlidePopup();

	QString dl_text;
	unsigned long shown_dl_serial;
	unsigned long shown_slide_serial;
	int polls_without_audio;

	void ShowDynamicLabel();
protected:
	void mousePressEvent(QMouseEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;
public:
	const int sid;
	const AUDIO_SERVICE audio_service;
	STATION_STATE state;	// as last taken from the monitor

	EDIScopeQtStationTile(int sid, const AUDIO_SERVICE& audio_service, QWidget *parent = nullptr);

	void SetInfo(const QString& label, int bitrate_kbps, bool has_slideshow);
	void SetSelected(bool selected);
	// shows the state (taken from the monitor), or nothing but the info (a new source)
	void Refresh();
	void ResetState();

	static const int min_width = 560;
signals:
	void Clicked();
};


// --- EDIScopeQtStationsWindow -----------------------------------------------------------------
// floating window showing every audio service of the ensemble at once (primary components only),
// as decoded by the StationsMonitor - all the time, but for their audio level: only while the
// window is open. A click on one plays it, on the one playing stops it - the same selection as
// the main window's services table
class EDIScopeQtStationsWindow : public QWidget {
	Q_OBJECT
public:
	struct STATION_INFO {
		int sid;
		AUDIO_SERVICE audio_service;
		int sls_app_type;	// LISTED_SERVICE::sls_app_type_none: no slideshow
		QString label;
		int bitrate_kbps;	// 0: unknown
	};
private:
	// the main window: not the Qt parent, so that this window can go below it, and be
	// maximised/minimised on its own
	QWidget *main_window;
	StationsMonitor *monitor;
	std::vector<EDIScopeQtStationTile*> tiles;	// in the order shown
	int selected_sid;
	int columns;

	QTimer refresh_timer;
	bool positioned;

	QLabel *summary_label;
	QScrollArea *scroll_area;
	QWidget *grid_widget;
	QGridLayout *grid_layout;
	QLabel *empty_label;

	void Refresh();
	void Relayout(bool force);
protected:
	void closeEvent(QCloseEvent *event) override;
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;
public:
	EDIScopeQtStationsWindow(QWidget *parent, StationsMonitor *monitor);

	// the stations, in the order to show them - the monitor decodes these
	void SetStations(const std::vector<STATION_INFO>& stations);
	// the service played (LISTED_SERVICE::sid_none: none, or not one shown here)
	void SetSelected(int sid);
	// a new source: the monitor and the tiles start from scratch
	void Clear();

	// places the window centred on the main window - only the first time it is shown
	void AlignToParent();

	// re-colours what is drawn, after a theme change
	void ApplyTheme();
signals:
	// the user closed the window (it is only hidden)
	void Closed();
	void StationClicked(int sid);
};

#endif /* EDISCOPE_QT_STATIONS_H_ */
