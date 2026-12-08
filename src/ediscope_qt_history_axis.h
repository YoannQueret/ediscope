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

#ifndef EDISCOPE_QT_HISTORY_AXIS_H_
#define EDISCOPE_QT_HISTORY_AXIS_H_

#include <stdint.h>
#include <vector>

#include <QFontMetrics>
#include <QPainter>
#include <QRect>
#include <QString>


// --- EDIScopeQtHistoryAxis -----------------------------------------------------------------
// the time axis of the history graphs, from now (left) to the oldest value shown (right), in
// zones - each one showing every value, or one average per (clock-aligned) period:
// - THREE_HOURS (EDI margin), detailed on the left and condensed on the right: the last minute
//   every value, 1 to 30 minutes ago one average per minute, 30 minutes to 3 hours ago one per 5
//   minutes;
// - FIVE_MINUTES (PAD): every value of the last 5 minutes
class EDIScopeQtHistoryAxis {
public:
	struct ZONE {
		int64_t from_age;	// ms before now
		int64_t to_age;
		double share;		// of the plot width
		int64_t bucket_ms;	// 0: every value
		QString title;		// above it (none: no title)
	};
	struct TICK {
		int64_t age;
		QString label;
	};
	struct SCALE {
		int64_t span_ms;	// shown, and so kept
		std::vector<ZONE> zones;
		std::vector<TICK> ticks;
	};
	static const SCALE THREE_HOURS;
	static const SCALE FIVE_MINUTES;
private:
	const SCALE& scale;
	QRect plot;
	std::vector<double> zone_x;	// left x of each zone, then the right end
public:
	EDIScopeQtHistoryAxis(const QRect& plot, const SCALE& scale);

	const std::vector<ZONE>& Zones() const {return scale.zones;}

	double XForAge(int64_t age) const;
	// within zone i only (clamped to it): a period overlapping a zone boundary is cut there
	double XInZone(size_t zone, int64_t age) const;
	// the period of zone i (> 0) starting at start (aligned on its bucket) is complete and overlaps
	// the zone - the current one isn't complete yet: the values of the first zone show it
	bool PeriodShown(size_t zone, int64_t start, int64_t now_ms) const;

	// the time ticks (lines across the plot, labels below it), the zone boundaries stronger, and
	// what each zone shows above it
	void Draw(QPainter& painter, const QFontMetrics& metrics, int widget_width) const;
};

#endif /* EDISCOPE_QT_HISTORY_AXIS_H_ */
