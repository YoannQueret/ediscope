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

#include "ediscope_qt_tool_window.h"

#include <cmath>

#include <QCloseEvent>
#include <QDialogButtonBox>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>

#include "ediscope_qt_theme.h"


// --- EDIScopeQtToolWindow -----------------------------------------------------------------
EDIScopeQtToolWindow::EDIScopeQtToolWindow(QWidget *main_window) :
		QWidget(nullptr, Qt::Window), positioned(false), pages(nullptr), back_button(nullptr), main_window(main_window) {}

void EDIScopeQtToolWindow::AddBackButton(QBoxLayout *layout) {
	back_button = new QPushButton(this);
	back_button->setAutoDefault(false);
	back_button->setCursor(Qt::PointingHandCursor);
	connect(back_button, &QPushButton::clicked, this, &EDIScopeQtToolWindow::BackRequested);
	layout->insertWidget(0, back_button, 0, Qt::AlignLeft);
	UpdateBackButton();
}

void EDIScopeQtToolWindow::SetBackPage(QWidget *page, const QString& name) {
	back_page = page;
	if(back_button) {
		back_button->setText(QString::fromUtf8("\u2190 ") + name);
		back_button->setToolTip("Back to " + name);
	}
	UpdateBackButton();
}

void EDIScopeQtToolWindow::UpdateBackButton() {
	if(back_button)
		back_button->setVisible(pages && back_page);
}

void EDIScopeQtToolWindow::closeEvent(QCloseEvent *event) {
	// the application is quitting (the main window is gone): let it close for real
	if(!main_window || !main_window->isVisible()) {
		event->accept();
		return;
	}

	// just hidden, so its content survives; the main window un-toggles its button
	event->ignore();
	Dismiss();
}

void EDIScopeQtToolWindow::Dismiss() {
	hide();
	emit Closed();
}

void EDIScopeQtToolWindow::PlaceFirstTime() {
	EDIScopeQtTheme::CenterOnWindow(this, main_window);
}

void EDIScopeQtToolWindow::AlignToParent() {
	if(positioned || pages || !main_window)
		return;
	positioned = true;

	PlaceFirstTime();
}

void EDIScopeQtToolWindow::SetEmbedded(QStackedWidget *new_pages) {
	if(new_pages == pages)
		return;

	hide();
	if(pages) {
		pages->removeWidget(this);
	} else {
		window_size = size();
	}

	pages = new_pages;
	if(pages) {
		// no longer a window (the window type dropped with the new parent), hidden until its page is
		// the one shown
		setParent(pages);
		pages->addWidget(this);
	} else {
		// a window again, at its former size - placed again the next time it is shown (where it was,
		// before becoming a page, is long gone)
		setParent(nullptr, Qt::Window);
		resize(window_size);
		positioned = false;
	}

	// a window's own Close button (EDI margin, PAD): none for a page - closed from the bar, as the
	// others, or back to the page it was opened from
	for(QDialogButtonBox *buttons : findChildren<QDialogButtonBox*>(QString(), Qt::FindDirectChildrenOnly))
		buttons->setVisible(!pages);
	if(!pages)
		back_page = nullptr;
	UpdateBackButton();
}


// --- EDIScopeQtToolIcon -----------------------------------------------------------------
// drawn in a 24 x 24 box
static void DrawToolIcon(QPainter& painter, EDIScopeQtToolIcon::Kind kind, const QColor& color) {
	using Kind = EDIScopeQtToolIcon::Kind;

	QPen pen(color, 1.7);
	pen.setCapStyle(Qt::RoundCap);
	pen.setJoinStyle(Qt::RoundJoin);
	painter.setPen(pen);
	painter.setBrush(Qt::NoBrush);

	switch(kind) {
	case Kind::HOME: {
		// a house: roof, walls and a door
		QPointF roof[] = {{3, 11.5}, {12, 3.5}, {21, 11.5}};
		painter.drawPolyline(roof, 3);
		QPointF walls[] = {{5.5, 9.5}, {5.5, 20.5}, {18.5, 20.5}, {18.5, 9.5}};
		painter.drawPolyline(walls, 4);
		QPointF door[] = {{10, 20.5}, {10, 15}, {14, 15}, {14, 20.5}};
		painter.drawPolyline(door, 4);
		break; }
	case Kind::STATIONS: {
		// tiles, 2 x 2
		for(double x : {3.5, 13.0})
			for(double y : {3.5, 13.0})
				painter.drawRoundedRect(QRectF(x, y, 7.5, 7.5), 1.8, 1.8);
		break; }
	case Kind::LINKS: {
		// two chain links
		painter.save();
		painter.translate(12, 12);
		painter.rotate(-45);
		painter.drawRoundedRect(QRectF(-10, -3.8, 11.5, 7.6), 3.8, 3.8);
		painter.drawRoundedRect(QRectF(-1.5, -3.8, 11.5, 7.6), 3.8, 3.8);
		painter.restore();
		break; }
	case Kind::RDNS: {
		// a globe: outline, a meridian, the equator and two parallels
		painter.drawEllipse(QPointF(12, 12), 9, 9);
		painter.drawEllipse(QPointF(12, 12), 4, 9);
		painter.drawLine(QPointF(3, 12), QPointF(21, 12));
		painter.drawLine(QPointF(4.8, 7.5), QPointF(19.2, 7.5));
		painter.drawLine(QPointF(4.8, 16.5), QPointF(19.2, 16.5));
		break; }
	case Kind::SPI: {
		// a calendar: its page, top band, rings and entries
		painter.drawRoundedRect(QRectF(3.5, 5.5, 17, 15), 2, 2);
		painter.drawLine(QPointF(3.5, 10), QPointF(20.5, 10));
		painter.drawLine(QPointF(8, 3.5), QPointF(8, 7.5));
		painter.drawLine(QPointF(16, 3.5), QPointF(16, 7.5));
		painter.drawLine(QPointF(7, 13.5), QPointF(17, 13.5));
		painter.drawLine(QPointF(7, 17), QPointF(13, 17));
		break; }
	case Kind::ANNOUNCEMENTS: {
		// a megaphone and a sound wave
		QPointF horn[] = {{4, 9.5}, {8, 9.5}, {16, 5}, {16, 19}, {8, 14.5}, {4, 14.5}};
		painter.drawPolygon(horn, 6);
		painter.drawLine(QPointF(8, 9.5), QPointF(8, 14.5));
		painter.drawLine(QPointF(6.5, 14.5), QPointF(8, 19.5));
		painter.drawArc(QRectF(15, 8, 6, 8), -60 * 16, 120 * 16);
		break; }
	case Kind::MNSC: {
		// a transmitter mast: lattice, antenna and its waves
		painter.drawLine(QPointF(12, 8.5), QPointF(7, 21));
		painter.drawLine(QPointF(12, 8.5), QPointF(17, 21));
		painter.drawLine(QPointF(9.4, 15), QPointF(14.6, 15));
		painter.drawLine(QPointF(8.2, 18), QPointF(15.8, 18));
		painter.drawEllipse(QPointF(12, 6), 1.5, 1.5);
		painter.drawArc(QRectF(5.5, 1, 13, 10), 125 * 16, 70 * 16);
		painter.drawArc(QRectF(5.5, 1, 13, 10), -15 * 16, 70 * 16);
		break; }
	case Kind::FIG: {
		// a bar chart
		painter.drawLine(QPointF(3.5, 20.5), QPointF(20.5, 20.5));
		painter.drawRect(QRectF(5.5, 12, 3, 8.5));
		painter.drawRect(QRectF(10.5, 5, 3, 15.5));
		painter.drawRect(QRectF(15.5, 9, 3, 11.5));
		break; }
	case Kind::MARGIN: {
		// axes and a zigzag line - as the margin's own graph button
		painter.drawLine(QPointF(3.5, 3.5), QPointF(3.5, 20.5));
		painter.drawLine(QPointF(3.5, 20.5), QPointF(20.5, 20.5));
		QPointF line[] = {{6, 17}, {10, 9}, {14, 14}, {20, 5}};
		painter.drawPolyline(line, 4);
		break; }
	case Kind::WATERMARK: {
		// an audio wave, and the code hidden in it below
		QPainterPath wave;
		wave.moveTo(3, 8);
		wave.cubicTo(5.5, 1.5, 7, 1.5, 9, 8);
		wave.cubicTo(11, 14.5, 12.5, 14.5, 15, 8);
		wave.cubicTo(17, 1.5, 18.5, 1.5, 21, 8);
		painter.drawPath(wave);
		const double bars[][2] = {{4, 4.5}, {7.5, 2.5}, {11, 4.5}, {14.5, 2.5}, {18, 4.5}};
		for(const auto& bar : bars)
			painter.drawLine(QPointF(bar[0] + 1, 20.5 - bar[1]), QPointF(bar[0] + 1, 20.5));
		break; }
	}
}

QPixmap EDIScopeQtToolIcon::Warning(int size) {
	const qreal ratio = 2;	// sharp on a high-density screen too
	QPixmap pm(QSize(size, size) * ratio);
	pm.setDevicePixelRatio(ratio);
	pm.fill(Qt::transparent);
	QPainter painter(&pm);
	painter.setRenderHint(QPainter::Antialiasing, true);
	painter.scale(size / 24.0, size / 24.0);

	// drawn in a 24 x 24 box: the triangle (rounded corners), the mark cut out of it
	QPainterPath triangle;
	triangle.moveTo(12, 2.5);
	triangle.lineTo(22.5, 21);
	triangle.lineTo(1.5, 21);
	triangle.closeSubpath();
	QPen pen(EDIScopeQtTheme::warning, 2);
	pen.setJoinStyle(Qt::RoundJoin);
	painter.setPen(pen);
	painter.setBrush(EDIScopeQtTheme::warning);
	painter.drawPath(triangle);

	painter.setCompositionMode(QPainter::CompositionMode_Clear);
	painter.setPen(Qt::NoPen);
	painter.setBrush(Qt::black);
	painter.drawRoundedRect(QRectF(10.8, 8, 2.4, 7.5), 1.2, 1.2);
	painter.drawEllipse(QPointF(12, 18), 1.4, 1.4);
	return pm;
}

QPixmap EDIScopeQtToolIcon::State(StateKind kind, int size) {
	if(kind == StateKind::WARNING)
		return Warning(size);

	const qreal ratio = 2;	// sharp on a high-density screen too
	QPixmap pm(QSize(size, size) * ratio);
	pm.setDevicePixelRatio(ratio);
	pm.fill(Qt::transparent);
	QPainter painter(&pm);
	painter.setRenderHint(QPainter::Antialiasing, true);
	painter.scale(size / 24.0, size / 24.0);

	// drawn in a 24 x 24 box: the shape filled, its mark cut out of it - or, OFF, outlined
	switch(kind) {
	case StateKind::OK: {
		painter.setPen(Qt::NoPen);
		painter.setBrush(EDIScopeQtTheme::ok);
		painter.drawEllipse(QPointF(12, 12), 10.5, 10.5);
		painter.setCompositionMode(QPainter::CompositionMode_Clear);
		QPen pen(Qt::black, 2.6);
		pen.setCapStyle(Qt::RoundCap);
		pen.setJoinStyle(Qt::RoundJoin);
		painter.setPen(pen);
		painter.setBrush(Qt::NoBrush);
		QPointF check[] = {{7, 12.5}, {10.5, 16}, {17, 8.5}};
		painter.drawPolyline(check, 3);
		break; }
	case StateKind::ERROR: {
		QPolygonF octagon;
		for(int i = 0; i < 8; i++) {
			double a = (22.5 + 45 * i) * 3.14159265358979 / 180;
			octagon << QPointF(12 + 11 * std::cos(a), 12 + 11 * std::sin(a));
		}
		painter.setPen(Qt::NoPen);
		painter.setBrush(EDIScopeQtTheme::error);
		painter.drawPolygon(octagon);
		painter.setCompositionMode(QPainter::CompositionMode_Clear);
		QPen pen(Qt::black, 2.6);
		pen.setCapStyle(Qt::RoundCap);
		painter.setPen(pen);
		painter.drawLine(QPointF(8.5, 8.5), QPointF(15.5, 15.5));
		painter.drawLine(QPointF(15.5, 8.5), QPointF(8.5, 15.5));
		break; }
	default: {
		QPen pen(EDIScopeQtTheme::text_muted, 2);
		painter.setPen(pen);
		painter.setBrush(Qt::NoBrush);
		painter.drawEllipse(QPointF(12, 12), 9.5, 9.5);
		painter.setPen(Qt::NoPen);
		painter.setBrush(EDIScopeQtTheme::text_muted);
		painter.drawRoundedRect(QRectF(8.6, 7.5, 2.4, 9), 0.8, 0.8);
		painter.drawRoundedRect(QRectF(13, 7.5, 2.4, 9), 0.8, 0.8);
		break; }
	}
	return pm;
}

QIcon EDIScopeQtToolIcon::Make(Kind kind, int size, const QColor& color_off, const QColor& color_on) {
	auto pixmap = [kind, size](const QColor& color) {
		// at twice the size, sharp on a high-density screen too
		const qreal ratio = 2;
		QPixmap pm(QSize(size, size) * ratio);
		pm.setDevicePixelRatio(ratio);
		pm.fill(Qt::transparent);
		QPainter painter(&pm);
		painter.setRenderHint(QPainter::Antialiasing, true);
		painter.scale(size / 24.0, size / 24.0);
		DrawToolIcon(painter, kind, color);
		return pm;
	};

	QIcon icon;
	QPixmap off = pixmap(color_off), on = pixmap(color_on);
	icon.addPixmap(off, QIcon::Normal, QIcon::Off);
	icon.addPixmap(on, QIcon::Normal, QIcon::On);
	icon.addPixmap(on, QIcon::Active, QIcon::On);
	icon.addPixmap(on, QIcon::Active, QIcon::Off);	// hovered: as when shown
	return icon;
}
