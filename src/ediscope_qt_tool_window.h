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

#ifndef EDISCOPE_QT_TOOL_WINDOW_H_
#define EDISCOPE_QT_TOOL_WINDOW_H_

#include <QColor>
#include <QBoxLayout>
#include <QIcon>
#include <QPointer>
#include <QPushButton>
#include <QSize>
#include <QStackedWidget>
#include <QWidget>


// --- EDIScopeQtToolWindow -----------------------------------------------------------------
// what every tool window (Links, RadioDNS, SPI, ...) has in common: a window of its own, next to
// the main window - or, in the "everything in one window" mode, a page of the main window. Either
// way it is only ever hidden when closed (so that its content survives), and tells the main window
// (Closed) so that it un-toggles its button
class EDIScopeQtToolWindow : public QWidget {
	Q_OBJECT
private:
	bool positioned;
	QStackedWidget *pages;		// the main window's pages it is one of - nullptr: a window of its own
	QSize window_size;			// as a window, before becoming a page
	QPushButton *back_button;	// a page opened from several others (EDI margin, PAD) - else nullptr
	QPointer<QWidget> back_page;	// the page it was opened from (as a page)

	void UpdateBackButton();
protected:
	// the main window: not the Qt parent (as long as it is a window of its own), so that this
	// window can go below it, and be maximised/minimised on its own
	QWidget *main_window;

	void closeEvent(QCloseEvent *event) override;
	// where the window opens the first time: centred on the main window
	virtual void PlaceFirstTime();
public:
	EDIScopeQtToolWindow(QWidget *main_window);

	// only once, the first time the window is shown - afterwards it stays wherever the user left
	// it, it doesn't follow the main window around (nothing to do for a page)
	void AlignToParent();
	// hidden (as when closed by the user), the main window told
	void Dismiss();

	// a page of the main window (one of these pages), or - nullptr - a window of its own again
	void SetEmbedded(QStackedWidget *pages);
	bool IsEmbedded() const {return pages != nullptr;}

	// a "back" button on top of the layout (as a page only): to the page it was opened from
	void AddBackButton(QBoxLayout *layout);
	// the page it is opened from, named on the button - nullptr: none (the button hidden)
	void SetBackPage(QWidget *page, const QString& name);
	QWidget* BackPage() const {return back_page;}
signals:
	void Closed();
	void BackRequested();
};


// --- EDIScopeQtToolIcon -----------------------------------------------------------------
// the icons of the bar of the "everything in one window" mode, drawn (as the theme's other icons):
// in the secondary text colour, in the accent colour when its page is the one shown
namespace EDIScopeQtToolIcon {
	enum class Kind {HOME, STATIONS, LINKS, RDNS, SPI, ANNOUNCEMENTS, MNSC, FIG, MARGIN};

	QIcon Make(Kind kind, int size, const QColor& color_off, const QColor& color_on);

	// a warning (e.g. a PAD conformance fault): a filled triangle with an exclamation mark, in the
	// theme's warning colour - the shape tells it, not just the colour
	QPixmap Warning(int size);

	// a state, told by its shape as much as by its colour: OK a check mark in a circle (the theme's
	// OK colour), WARNING the triangle above, FAULT a cross in an octagon (error colour), OFF a
	// pause sign in a circle (muted text colour)
	// FAULT, not ERROR: <windows.h> defines ERROR as 0, so an enumerator of that name cannot be
	// named in any file that reaches it (see ensemble_source.h -> winsock2.h)
	enum class StateKind {OK, WARNING, FAULT, OFF};
	QPixmap State(StateKind kind, int size);
}

#endif /* EDISCOPE_QT_TOOL_WINDOW_H_ */
