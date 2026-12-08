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

#include "ediscope_qt_history_axis.h"
#include "ediscope_qt_theme.h"

#include <algorithm>

#include <QString>


// --- EDIScopeQtHistoryAxis -----------------------------------------------------------------
const EDIScopeQtHistoryAxis::SCALE EDIScopeQtHistoryAxis::THREE_HOURS = {
	3 * 3600 * 1000,
	{
		{0,                   60 * 1000,        0.2, 0,             "every value"},
		{60 * 1000,           30 * 60 * 1000,   0.4, 60 * 1000,     "1 min averages"},
		{30 * 60 * 1000,      3 * 3600 * 1000,  0.4, 5 * 60 * 1000, "5 min averages"},
	},
	{
		{0, "now"}, {30 * 1000, "-30 s"}, {60 * 1000, "-1 min"}, {10 * 60 * 1000, "-10 min"}, {20 * 60 * 1000, "-20 min"},
		{30 * 60 * 1000, "-30 min"}, {60 * 60 * 1000, "-1 h"}, {120 * 60 * 1000, "-2 h"}, {180 * 60 * 1000, "-3 h"},
	},
};

const EDIScopeQtHistoryAxis::SCALE EDIScopeQtHistoryAxis::FIVE_MINUTES = {
	5 * 60 * 1000,
	{
		{0, 5 * 60 * 1000, 1.0, 0, ""},
	},
	{
		{0, "now"}, {30 * 1000, "-30 s"}, {60 * 1000, "-1 min"}, {90 * 1000, "-1:30"}, {120 * 1000, "-2 min"}, {150 * 1000, "-2:30"},
		{180 * 1000, "-3 min"}, {210 * 1000, "-3:30"}, {240 * 1000, "-4 min"}, {270 * 1000, "-4:30"}, {300 * 1000, "-5 min"},
	},
};

EDIScopeQtHistoryAxis::EDIScopeQtHistoryAxis(const QRect& plot, const SCALE& scale) : scale(scale), plot(plot) {
	double x = plot.left();
	for(const ZONE& z : Zones()) {
		zone_x.push_back(x);
		x += z.share * plot.width();
	}
	zone_x.push_back(plot.right());
}

double EDIScopeQtHistoryAxis::XForAge(int64_t age) const {
	const std::vector<ZONE>& zones = Zones();
	for(size_t i = 0; i < zones.size(); i++) {
		const ZONE& z = zones[i];
		if(age <= z.to_age)
			return zone_x[i] + (double) (std::max(age, z.from_age) - z.from_age) / (z.to_age - z.from_age) * (zone_x[i + 1] - zone_x[i]);
	}
	return (double) plot.right();
}

double EDIScopeQtHistoryAxis::XInZone(size_t zone, int64_t age) const {
	const ZONE& z = Zones()[zone];
	age = std::min(std::max(age, z.from_age), z.to_age);
	return zone_x[zone] + (double) (age - z.from_age) / (z.to_age - z.from_age) * (zone_x[zone + 1] - zone_x[zone]);
}

bool EDIScopeQtHistoryAxis::PeriodShown(size_t zone, int64_t start, int64_t now_ms) const {
	const ZONE& z = Zones()[zone];
	int64_t newest_age = now_ms - (start + z.bucket_ms), oldest_age = now_ms - start;
	return !(newest_age < 0 || oldest_age <= z.from_age || newest_age >= z.to_age);
}

void EDIScopeQtHistoryAxis::Draw(QPainter& painter, const QFontMetrics& metrics, int widget_width) const {
	// the lines; then their labels, the zone boundaries' first, the others where there is room left
	auto is_boundary = [this](int64_t age) {
		if(age == 0)
			return true;
		for(const ZONE& z : scale.zones)
			if(age == z.to_age)
				return true;
		return false;
	};
	for(const TICK& t : scale.ticks) {
		double tx = XForAge(t.age);
		bool boundary = is_boundary(t.age);
		painter.setPen(QPen(boundary ? EDIScopeQtTheme::text_muted : EDIScopeQtTheme::border, 1, boundary ? Qt::SolidLine : Qt::DotLine));
		painter.drawLine(QPointF(tx, plot.top()), QPointF(tx, plot.bottom()));
	}
	std::vector<QRectF> drawn;
	painter.setPen(EDIScopeQtTheme::text_muted);
	for(bool boundaries : {true, false})
		for(const TICK& t : scale.ticks) {
			if(is_boundary(t.age) != boundaries)
				continue;
			double tx = XForAge(t.age);
			double label_width = metrics.horizontalAdvance(t.label);
			QRectF label_rect(tx - label_width / 2, plot.bottom() + 4, label_width, metrics.height());
			if(label_rect.right() > widget_width - 2)
				label_rect.moveRight(widget_width - 2);
			bool overlaps = false;
			for(const QRectF& r : drawn)
				overlaps |= label_rect.adjusted(-6, 0, 6, 0).intersects(r);
			if(overlaps)
				continue;
			painter.drawText(label_rect, Qt::AlignCenter, t.label);
			drawn.push_back(label_rect);
		}
	for(size_t i = 0; i < scale.zones.size(); i++) {
		QRectF title_rect(zone_x[i], 2, zone_x[i + 1] - zone_x[i], metrics.height() + 4);
		painter.drawText(title_rect, Qt::AlignCenter, metrics.elidedText(scale.zones[i].title, Qt::ElideRight, (int) title_rect.width() - 4));
	}
}
