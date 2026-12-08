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

#ifndef EDISCOPE_QT_PAD_H_
#define EDISCOPE_QT_PAD_H_

#include <QLabel>
#include <QTimer>
#include <QWidget>

#include "ediscope_qt_tool_window.h"
#include "stations_monitor.h"


// --- EDIScopeQtPADIssues -----------------------------------------------------------------
// the PAD conformance faults (see PAD_ISSUES), told
namespace EDIScopeQtPADIssues {
	// for a tooltip: one line per fault - empty if none
	QString Summary(const PAD_ISSUES& issues);
}


// --- EDIScopeQtPADGraph -----------------------------------------------------------------
// a service's PAD over the last 5 minutes, every value (see EDIScopeQtHistoryAxis): what it
// carries stacked - Dynamic Label, MOT, other - under its capacity (a line; the gap up to it is
// padding); its current value and the legend left of the graph
class EDIScopeQtPADGraph : public QWidget {
	Q_OBJECT
private:
	pad_history_t history;
	int64_t now_ms;
	bool now_known;
	PAD_RATES now;
	QString empty_text;
protected:
	void paintEvent(QPaintEvent *event) override;
public:
	EDIScopeQtPADGraph(QWidget *parent = nullptr);
	// empty_text: shown when there is no history
	void SetData(const pad_history_t& history, int64_t now_ms, bool now_known, const PAD_RATES& now, const QString& empty_text);
};


// --- EDIScopeQtPADWindow -----------------------------------------------------------------
// the PAD of the selected service over the last 5 minutes - recorded for every station all the
// time by the stations monitor
class EDIScopeQtPADWindow : public EDIScopeQtToolWindow {
	Q_OBJECT
private:
	StationsMonitor *monitor;
	int subchid;
	QString label;
	int bitrate_kbps;

	QLabel *stats;
	// the conformance faults over the last 5 minutes - hidden if none
	QWidget *issues_box;
	QLabel *issues_icon;
	QLabel *issues_text;
	void ShowIssues(const pad_history_t& history, int64_t now_ms);
	EDIScopeQtPADGraph *graph;
	QTimer refresh_timer;

	void Refresh();
protected:
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;
public:
	EDIScopeQtPADWindow(QWidget *main_window, StationsMonitor *monitor);

	// the service shown (subchid_none: none), its sub-channel's bit rate (0: unknown)
	void SetService(int subchid, const QString& label, int bitrate_kbps);
};

#endif /* EDISCOPE_QT_PAD_H_ */
