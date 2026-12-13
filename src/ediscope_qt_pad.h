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

#include <vector>

#include <QImage>
#include <QLabel>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include "ediscope_qt_sls.h"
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
// padding); its current value and the legend left of the graph, over the whole height; above the
// graph, a header (exactly as wide) and, right under it, a marker at each reception (a new
// Dynamic Label message, a slide)
class EDIScopeQtPADGraph : public QWidget {
	Q_OBJECT
public:
	struct MARKER {
		int64_t age_ms;
		bool slide;		// else a Dynamic Label message
	};
private:
	pad_history_t history;
	int64_t now_ms;
	bool now_known;
	PAD_RATES now;
	QString empty_text;
	QWidget *header;
	std::vector<MARKER> markers;
	int highlighted;	// the marker highlighted, -1 if none

	// the plot area, and the width of the live value and legend column left of it
	QRect PlotRect(int& live_width) const;
protected:
	void paintEvent(QPaintEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
public:
	EDIScopeQtPADGraph(QWidget *parent = nullptr);
	// empty_text: shown when there is no history
	void SetData(const pad_history_t& history, int64_t now_ms, bool now_known, const PAD_RATES& now, const QString& empty_text);
	// shown above the graph, as wide as it - becomes a child of the graph
	void SetHeader(QWidget *header);
	// places the header again (e.g. its height changed)
	void PlaceHeader();
	// highlighted: index in markers, -1 if none
	void SetMarkers(const std::vector<MARKER>& markers, int highlighted);
};


// --- EDIScopeQtPADBlock -----------------------------------------------------------------
// a framed block with a title, above the PAD graph
class EDIScopeQtPADBlock : public QWidget {
	Q_OBJECT
private:
	QLabel *title;
	QVBoxLayout *body;
protected:
	void paintEvent(QPaintEvent *event) override;
public:
	EDIScopeQtPADBlock(QWidget *parent = nullptr);
	void SetTitle(const QString& text) {title->setText(text);}
	// below the title
	QVBoxLayout* Body() {return body;}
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

	// above the graph: the last Dynamic Label messages (the latest at the top) and the last slides
	// (the latest on the left, as the graph's time axis) - each with its reception time and age,
	// and its marker on the graph highlighted on hover
	EDIScopeQtPADBlock *dl_block;
	struct DL_ROW {
		QWidget *row;
		QLabel *time;
		QLabel *text;
	};
	DL_ROW dl_rows[StationsMonitor::DLS_KEPT];
	std::vector<DL_RECEIVED> dls;		// as shown, the latest first
	std::vector<QString> dl_texts;		// their text, unelided (empty: display cleared)

	QWidget *header;
	EDIScopeQtPADBlock *slides_block;
	struct SLIDE_CELL {
		QLabel *image;
		QLabel *time;
		QLabel *age;
	};
	SLIDE_CELL slide_cells[StationsMonitor::SLIDES_KEPT];
	struct SHOWN_SLIDE {
		MOT_FILE file;
		QImage image;	// full size (popup, menu)
		QString info;
	};
	std::vector<SHOWN_SLIDE> slides;	// as shown, the latest first
	// every reception of the last 5 minutes: a marker each, even once no longer shown above
	std::vector<PAD_RECEPTION> receptions;
	EDIScopeQtImagePopup *popup;

	// the entry under the pointer: its kind (0: none, 1: Dynamic Label, 2: slide) and position
	int hovered_kind;
	size_t hovered_index;

	void RefreshReceptions();
	// the thumbnails as large as the header leaves room for - at most half of it, the rest for the
	// Dynamic Label messages
	void FitSlideCells();
	void ShowThumbnail(size_t index);
	void ElideDynamicLabels();
	void ClearReceptions(const QString& dl_title, const QString& slides_title);
	void UpdateMarkers(int64_t system_now_ms);

	void Refresh();
protected:
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
	bool eventFilter(QObject *watched, QEvent *event) override;
public:
	EDIScopeQtPADWindow(QWidget *main_window, StationsMonitor *monitor);

	// the service shown (subchid_none: none), its sub-channel's bit rate (0: unknown)
	void SetService(int subchid, const QString& label, int bitrate_kbps);
};

#endif /* EDISCOPE_QT_PAD_H_ */
