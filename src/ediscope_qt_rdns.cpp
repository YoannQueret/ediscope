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

#include "ediscope_qt_rdns.h"
#include "ediscope_qt_sls.h"
#include "ediscope_qt_theme.h"

#include <set>

#include <QApplication>
#include <QClipboard>
#include <QHideEvent>
#include <QDesktopServices>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QMenu>
#include <QMouseEvent>
#include <QScrollArea>
#include <QSplitter>
#include <QStyle>
#include <QUrl>
#include <QVBoxLayout>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#include "tools.h"


static const int LOGO_THUMB_SIZE = 96;
static const int ROLE_FULL_IMAGE = Qt::UserRole;
static const int ROLE_FILE_DATA = Qt::UserRole + 1;	// the logo file as fetched, for "Save logo as..."
static const int ROLE_FILE_URL = Qt::UserRole + 2;
static const int ROLE_FILE_MIME = Qt::UserRole + 3;
static const int ROLE_SORT = Qt::UserRole + 1;

// a table item sorted by a numeric key (ROLE_SORT) instead of its text - e.g. "128 kBit/s"
class EDIScopeQtNumericItem : public QTableWidgetItem {
public:
	EDIScopeQtNumericItem(const QString& text, int sort_key) : QTableWidgetItem(text) {setData(ROLE_SORT, sort_key);}
	bool operator<(const QTableWidgetItem& other) const override {return data(ROLE_SORT).toInt() < other.data(ROLE_SORT).toInt();}
};

static QLabel* CreateMessage(const QString& text, QWidget *parent) {
	QLabel *label = new QLabel(text, parent);
	label->setWordWrap(true);
	label->setAlignment(Qt::AlignLeft | Qt::AlignTop);
	label->setContentsMargins(4, 14, 4, 4);
	EDIScopeQtTheme::SetRole(label, "message");
	return label;
}

// re-indents an XML document, one element per line - returned unchanged if it isn't well-formed
static QString IndentXML(const QString& xml) {
	QString result;
	QXmlStreamReader reader(xml);
	QXmlStreamWriter writer(&result);
	writer.setAutoFormatting(true);
	writer.setAutoFormattingIndent(2);
	while(!reader.atEnd()) {
		reader.readNext();
		if(reader.isWhitespace())
			continue;	// replaced by the writer's own indentation
		writer.writeCurrentToken(reader);
	}
	return reader.hasError() ? xml : result;
}

static QLabel* CreateTitle(QWidget *parent) {
	QLabel *label = new QLabel(parent);
	label->setWordWrap(true);
	EDIScopeQtTheme::SetRole(label, "title");
	return label;
}


// --- EDIScopeQtRDNSWindow -----------------------------------------------------------------
EDIScopeQtRDNSWindow::EDIScopeQtRDNSWindow(QWidget *parent) : EDIScopeQtToolWindow(parent), popup_item(nullptr) {
	setWindowTitle("RadioDNS");
	resize(900, 560);

	QVBoxLayout *layout = new QVBoxLayout(this);
	layout->setContentsMargins(10, 10, 10, 10);
	layout->setSpacing(8);

	QHBoxLayout *toolbar = new QHBoxLayout();
	QPushButton *test_all_button = new QPushButton("Test all services", this);
	connect(test_all_button, &QPushButton::clicked, this, [this]() {
		for(const SERVICE_ENTRY& service : std::vector<SERVICE_ENTRY>(services))
			RequestTest(service);
	});
	toolbar->addWidget(test_all_button);
	toolbar->addStretch(1);
	layout->addLayout(toolbar);

	main_stack = new QStackedWidget(this);
	layout->addWidget(main_stack, 1);
	main_stack->addWidget(CreateMessage("No audio service known yet on this ensemble.", main_stack));

	QSplitter *splitter = new QSplitter(Qt::Horizontal, main_stack);
	splitter->setChildrenCollapsible(false);
	main_stack->addWidget(splitter);

	services_list = new QTableWidget(0, 2, splitter);
	services_list->setHorizontalHeaderLabels({"Service", "Status"});
	services_list->verticalHeader()->hide();
	services_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
	services_list->setSelectionMode(QAbstractItemView::SingleSelection);
	services_list->setSelectionBehavior(QAbstractItemView::SelectRows);
	services_list->setShowGrid(false);
	services_list->setAlternatingRowColors(true);
	services_list->horizontalHeader()->setHighlightSections(false);
	services_list->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
	services_list->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
	connect(services_list, &QTableWidget::itemSelectionChanged, this, &EDIScopeQtRDNSWindow::ShowDetailForSelection);
	splitter->addWidget(services_list);

	// --- detail pane (right side) ---
	QWidget *detail = new QWidget(splitter);
	QVBoxLayout *detail_layout = new QVBoxLayout(detail);
	detail_layout->setContentsMargins(10, 0, 0, 0);
	detail_layout->setSpacing(10);

	QHBoxLayout *header = new QHBoxLayout();
	detail_title = CreateTitle(detail);
	header->addWidget(detail_title, 1);
	test_selected_button = new QPushButton("Test this service", detail);
	connect(test_selected_button, &QPushButton::clicked, this, [this]() {
		int row = SelectedRow();
		if(row >= 0 && row < (int) services.size())
			RequestTest(services[row]);
	});
	header->addWidget(test_selected_button);
	detail_layout->addLayout(header);

	QGridLayout *grid = new QGridLayout();
	grid->setHorizontalSpacing(10);
	grid->setVerticalSpacing(4);
	// the two SPI transports of ETSI TS 102 818 clause 10.2.2, each from its SRV record to its
	// SI.xml - the one requiring TLS first, as a receiver is recommended to prefer it
	static const char *titles[STAGE_COUNT] = {
		"FQDN:", "GCC:", "DNS CNAME:",
		"DNS SRV (_radiospi._tcp):", "SI.xml over HTTPS:",
		"DNS SRV (_radioepg._tcp):", "SI.xml over HTTP:",
		"HTTPS vs HTTP SI.xml:",
	};
	for(int i = 0; i < STAGE_COUNT; i++) {
		QLabel *title = new QLabel(titles[i], detail);
		EDIScopeQtTheme::SetRole(title, "caption");
		title->setAlignment(Qt::AlignLeft | Qt::AlignTop);
		grid->addWidget(title, i, 0);
		stage_titles[i] = title;

		stage_values[i] = new QLabel(detail);
		stage_values[i]->setAlignment(Qt::AlignLeft | Qt::AlignTop);
		stage_values[i]->setWordWrap(true);
		stage_values[i]->setTextInteractionFlags(Qt::TextSelectableByMouse);
		grid->addWidget(stage_values[i], i, 1);
	}
	stage_values[0]->setFont(EDIScopeQtTheme::MonoFont());
	grid->setColumnStretch(1, 1);
	detail_layout->addLayout(grid);

	// the tabs sit in an area that always takes the remaining height, so the trace above keeps its
	// compact size whether they are shown (resolved) or not
	QWidget *result_area = new QWidget(detail);
	QVBoxLayout *result_layout = new QVBoxLayout(result_area);
	result_layout->setContentsMargins(0, 0, 0, 0);
	result_tabs = new QTabWidget(result_area);
	result_layout->addWidget(result_tabs, 1);
	detail_layout->addWidget(result_area, 1);
	splitter->addWidget(detail);
	splitter->setSizes({360, 620});
	splitter->setStretchFactor(1, 1);

	// --- "Info" tab ---
	QScrollArea *info_scroll = new QScrollArea(result_tabs);
	info_scroll->setWidgetResizable(true);
	info_scroll->setFrameShape(QFrame::NoFrame);
	QWidget *info = new QWidget(info_scroll);
	QVBoxLayout *info_layout = new QVBoxLayout(info);
	info_layout->setContentsMargins(10, 10, 10, 10);
	info_layout->setSpacing(4);
	info_placeholder = CreateMessage("Nothing decoded from the SI.xml for this service yet.", info);
	info_provider_name = CreateTitle(info);
	info_provider_desc = new QLabel(info);
	info_provider_logos = CreateLogoList(info);
	info_service_name = CreateTitle(info);
	info_service_name->setContentsMargins(0, 12, 0, 0);
	info_service_desc = new QLabel(info);
	for(QLabel *desc : {info_provider_desc, info_service_desc}) {
		desc->setWordWrap(true);
		desc->setTextInteractionFlags(Qt::TextSelectableByMouse);
	}
	info_layout->addWidget(info_placeholder);
	info_layout->addWidget(info_provider_name);
	info_layout->addWidget(info_provider_desc);
	info_layout->addWidget(info_provider_logos);
	info_layout->addWidget(info_service_name);
	info_layout->addWidget(info_service_desc);
	info_layout->addStretch(1);
	info_scroll->setWidget(info);
	result_tabs->addTab(info_scroll, "Info");

	// --- "Logos" tab --- (this service's own)
	logos_stack = new QStackedWidget(result_tabs);
	logos_stack->addWidget(CreateMessage("No logo found for this service in the SI.xml.", logos_stack));
	logos_list = CreateLogoList(logos_stack);
	logos_stack->addWidget(logos_list);
	result_tabs->addTab(logos_stack, "Logos");

	// --- "Bearers" tab ---
	bearers_view = new QTableWidget(0, 4, result_tabs);
	bearers_view->setHorizontalHeaderLabels({"Bearer", "Bitrate", "Cost", "Type"});
	bearers_view->verticalHeader()->hide();
	bearers_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
	bearers_view->setSelectionMode(QAbstractItemView::SingleSelection);
	bearers_view->setSelectionBehavior(QAbstractItemView::SelectRows);
	bearers_view->setShowGrid(false);
	bearers_view->setAlternatingRowColors(true);
	bearers_view->setSortingEnabled(true);	// orderable by clicking the header, same as the services table
	bearers_view->horizontalHeader()->setHighlightSections(false);
	bearers_view->horizontalHeader()->setStretchLastSection(true);
	bearers_view->setContextMenuPolicy(Qt::CustomContextMenu);
	connect(bearers_view, &QTableWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
		// only over a stream bearer (a plain http(s):// URL) - "dab:"/"fm:" ones aren't addresses
		// of anything that could be opened or usefully copied as a link
		// "Copy" for any bearer; "Open" only for a stream (a plain http(s):// URL) - "dab:"/"fm:"
		// ones aren't addresses of anything that could be opened
		QTableWidgetItem *item = bearers_view->itemAt(pos);
		if(!item)
			return;
		QTableWidgetItem *id_item = bearers_view->item(item->row(), 0);
		QString id = id_item ? id_item->text() : QString();
		QStringList row_cells;
		for(int column = 0; column < bearers_view->columnCount(); column++) {
			QTableWidgetItem *it = bearers_view->item(item->row(), column);
			row_cells << (it ? it->text() : QString());
		}
		bearers_view->selectRow(item->row());

		QMenu menu(this);
		if(IsStreamBearer(id.toStdString()))
			menu.addAction("Open", this, [id]() {QDesktopServices::openUrl(QUrl(id));});
		menu.addAction("Copy", this, [id]() {QApplication::clipboard()->setText(id);});
		menu.addAction("Copy row", this, [row_cells]() {QApplication::clipboard()->setText(row_cells.join('\t'));});
		menu.exec(bearers_view->viewport()->mapToGlobal(pos));
	});
	result_tabs->addTab(bearers_view, "Bearers");

	// --- "SI.xml" tab ---
	xml_view = new QPlainTextEdit(result_tabs);
	xml_view->setReadOnly(true);
	xml_view->setFont(EDIScopeQtTheme::MonoFont());
	xml_view->setLineWrapMode(QPlainTextEdit::NoWrap);
	xml_view->setObjectName("xmlView");
	result_tabs->addTab(xml_view, "SI.xml");

	popup = new EDIScopeQtImagePopup(this);
	popup->hide();

	// right-click on a logo (see CreateLogoList): save it as fetched, or copy it
	for(QListWidget *list : {logos_list, info_provider_logos}) {
		connect(list, &QWidget::customContextMenuRequested, this, [this, list](const QPoint& pos) {
			QListWidgetItem *item = list->itemAt(pos);
			if(!item || item->data(ROLE_FILE_DATA).toByteArray().isEmpty())
				return;
			popup->hide();
			EDIScopeQtTheme::ShowImageFileMenu(this, list->viewport()->mapToGlobal(pos), item->data(ROLE_FILE_DATA).toByteArray(),
					item->data(ROLE_FULL_IMAGE).value<QImage>(), item->data(ROLE_FILE_URL).toString(), item->data(ROLE_FILE_MIME).toString(), "logo");
		});
	}

	Clear();
}

QListWidget* EDIScopeQtRDNSWindow::CreateLogoList(QWidget *parent) {
	// logos flow left to right and wrap, each with its caption below
	QListWidget *list = new QListWidget(parent);
	list->setViewMode(QListView::IconMode);
	list->setFlow(QListView::LeftToRight);
	list->setWrapping(true);
	list->setResizeMode(QListView::Adjust);
	list->setMovement(QListView::Static);
	list->setIconSize(QSize(LOGO_THUMB_SIZE, LOGO_THUMB_SIZE));
	list->setGridSize(QSize(LOGO_THUMB_SIZE + 60, LOGO_THUMB_SIZE + 50));
	list->setSpacing(6);
	list->setSelectionMode(QAbstractItemView::NoSelection);
	list->setFocusPolicy(Qt::NoFocus);
	list->setWordWrap(true);
	list->setFrameShape(QFrame::NoFrame);
	list->setObjectName("logoList");
	list->setMouseTracking(true);
	list->viewport()->setMouseTracking(true);
	// right-click on a logo: save it as fetched, or copy it - see the connection in the constructor
	list->setContextMenuPolicy(Qt::CustomContextMenu);
	return list;
}

void EDIScopeQtRDNSWindow::FillLogoList(QListWidget *list, const std::vector<RDNS_XML_LOGO>& logos) {
	popup->hide();
	popup_item = nullptr;
	list->clear();
	list->viewport()->removeEventFilter(this);
	list->viewport()->installEventFilter(this);	// shows a logo at full size on hover

	for(const RDNS_XML_LOGO& logo : logos) {
		QImage image;
		if(!logo.data.empty())
			image.loadFromData(logo.data.data(), (int) logo.data.size());

		std::string caption = logo.type;
		if(logo.width > 0 && logo.height > 0)
			caption += " " + std::to_string(logo.width) + "x" + std::to_string(logo.height);
		if(!logo.data.empty())
			caption += "\n" + StringTools::FormatByteSize(logo.data.size());

		QListWidgetItem *item = new QListWidgetItem(QString::fromStdString(caption));
		item->setTextAlignment(Qt::AlignHCenter | Qt::AlignTop);
		if(!image.isNull()) {
			item->setIcon(QIcon(QPixmap::fromImage(image.scaled(LOGO_THUMB_SIZE, LOGO_THUMB_SIZE, Qt::KeepAspectRatio, Qt::SmoothTransformation))));
			item->setData(ROLE_FULL_IMAGE, image);
			item->setData(ROLE_FILE_DATA, QByteArray((const char*) logo.data.data(), (int) logo.data.size()));
			item->setData(ROLE_FILE_URL, QString::fromStdString(logo.url));
			item->setData(ROLE_FILE_MIME, QString::fromStdString(logo.mime));
		} else {
			// not fetched, or not decodable
			item->setIcon(style()->standardIcon(QStyle::SP_MessageBoxWarning));
			item->setToolTip("Logo not available:\n" + QString::fromStdString(logo.url));
		}
		list->addItem(item);
	}

	// a logo list on the Info tab sizes itself to its content, instead of scrolling inside a scroll area
	if(list == info_provider_logos) {
		list->setVisible(!logos.empty());
		list->setFixedHeight(logos.empty() ? 0 : list->gridSize().height() + 2 * list->spacing() + 4);
	}
}

bool EDIScopeQtRDNSWindow::eventFilter(QObject *watched, QEvent *event) {
	for(QListWidget *list : {logos_list, info_provider_logos}) {
		if(watched != list->viewport())
			continue;

		if(event->type() == QEvent::MouseMove) {
			QListWidgetItem *item = list->itemAt(static_cast<QMouseEvent*>(event)->position().toPoint());
			QVariant image = item ? item->data(ROLE_FULL_IMAGE) : QVariant();
			if(!image.isValid()) {
				popup->hide();
				popup_item = nullptr;
			} else if(item != popup_item || !popup->isVisible()) {
				popup->ShowAt(QCursor::pos(), image.value<QImage>(), QString());
				popup_item = item;
			} else {
				popup->FollowCursor(QCursor::pos());
			}
		} else if(event->type() == QEvent::Leave || event->type() == QEvent::Hide) {
			popup->hide();
			popup_item = nullptr;
		}
	}
	return QWidget::eventFilter(watched, event);
}

void EDIScopeQtRDNSWindow::hideEvent(QHideEvent *event) {
	// closed (or another page shown, in the "everything in one window" mode): no logo left floating
	popup->hide();
	QWidget::hideEvent(event);
}

bool EDIScopeQtRDNSWindow::IsStreamBearer(const std::string& id) {
	return id.compare(0, 7, "http://") == 0 || id.compare(0, 8, "https://") == 0;
}

int EDIScopeQtRDNSWindow::SelectedRow() const {
	QList<QTableWidgetItem*> items = services_list->selectedItems();
	return items.isEmpty() ? -1 : items.first()->row();
}

// why this transport isn't usable, in as few words as the list's status column can hold - the
// trace in the detail pane spells out the same thing in full
static QString BranchShortFailure(const RDNS_SPI_BRANCH& branch) {
	QString transport = branch.tls ? "HTTPS" : "HTTP";
	if(!branch.srv.success)
		return "no " + transport;
	if(!branch.http.success)
		return RadioDNSResolver::IsTLSCertificateError(branch.http.detail) ? "bad certificate" : transport + " unreachable";
	return transport + " SI.xml";
}

void EDIScopeQtRDNSWindow::RefreshRowStatus(int row) {
	if(row < 0 || row >= (int) services.size())
		return;
	std::pair<int,int> key(services[row].sid, services[row].scids);

	// a symbol as well as a colour, so the states never rely on colour alone
	QString status;
	QColor color = EDIScopeQtTheme::text_muted;
	std::map<std::pair<int,int>,bool>::const_iterator pending_it = pending.find(key);
	std::map<std::pair<int,int>,RDNS_RESULT>::const_iterator result_it = results.find(key);
	if(pending_it != pending.end() && pending_it->second) {
		status = "… Testing";
	} else if(result_it != results.end()) {
		const RDNS_RESULT& result = result_it->second;
		switch(result.Status()) {
		case RDNS_RESULT::STATUS_OK:
			// both transports of ETSI TS 102 818 clause 10.2.2, both serving the same SI.xml
			status = "✓ OK";
			color = EDIScopeQtTheme::ok;
			break;
		case RDNS_RESULT::STATUS_PARTIAL:
			// one of the two transports only, or two documents that disagree: a receiver's
			// experience then depends on which one it picked
			status = !result.tls.Complete() ? "⚠ Partial: " + BranchShortFailure(result.tls) :
					!result.legacy.Complete() ? "⚠ Partial: " + BranchShortFailure(result.legacy) :
					"⚠ Partial: SI.xml differ";
			color = EDIScopeQtTheme::warning;
			break;
		case RDNS_RESULT::STATUS_BLOCKED:
			status = !result.cname.success ? "✗ Blocked: DNS CNAME" :
					(!result.tls.srv.success && !result.legacy.srv.success) ? "✗ Blocked: DNS SRV" :
					(!result.tls.http.success && !result.legacy.http.success) ? "✗ Blocked: SI.xml" :
					"✗ Blocked: SI.xml contents";
			color = EDIScopeQtTheme::error;
			break;
		}
	}

	QTableWidgetItem *item = new QTableWidgetItem(status);
	item->setForeground(color);
	services_list->setItem(row, 1, item);
}

// one SPI transport's SI.xml row: its transport outcome, and what the document turned out to hold
static void SetSIStage(QLabel *value, const RDNS_SPI_BRANCH& branch) {
	if(!branch.http.attempted) {
		value->setText("(not reached)");
		EDIScopeQtTheme::SetRole(value, "muted");
	} else if(!branch.http.success) {
		value->setText("✗ " + QString::fromStdString(branch.http.detail));
		EDIScopeQtTheme::SetRole(value, "error");
	} else {
		// fetched: the verdict is the document's own
		value->setText(QString(branch.si.success ? "✓ " : "✗ ") + QString::fromStdString(branch.http.detail + " - " + branch.si.detail));
		EDIScopeQtTheme::SetRole(value, branch.si.success ? "ok" : "error");
	}
}

void EDIScopeQtRDNSWindow::ShowDetailForSelection() {
	int row = SelectedRow();
	if(row < 0 || row >= (int) services.size()) {
		detail_title->clear();
		test_selected_button->setEnabled(false);
		for(QLabel *value : stage_values)
			value->clear();
		stage_titles[STAGE_SI_MATCH]->setVisible(false);
		stage_values[STAGE_SI_MATCH]->setVisible(false);
		result_tabs->setVisible(false);
		return;
	}

	const SERVICE_ENTRY& service = services[row];
	detail_title->setText(QString::fromStdString(service.label + "  (SId " + StringTools::SidToHex(service.sid) + ", SCIdS " + std::to_string(service.scids) + ")"));

	std::pair<int,int> key(service.sid, service.scids);
	std::map<std::pair<int,int>,bool>::const_iterator pending_it = pending.find(key);
	bool is_pending = pending_it != pending.end() && pending_it->second;
	test_selected_button->setEnabled(!is_pending);

	std::map<std::pair<int,int>,RDNS_RESULT>::const_iterator result_it = results.find(key);
	if(result_it == results.end()) {
		stage_values[0]->setText(is_pending ? "(testing…)" : "(not tested yet)");
		for(int i = 1; i < STAGE_COUNT; i++)
			stage_values[i]->clear();
		stage_titles[STAGE_SI_MATCH]->setVisible(false);
		stage_values[STAGE_SI_MATCH]->setVisible(false);
		result_tabs->setVisible(false);
		return;
	}

	const RDNS_RESULT& result = result_it->second;
	stage_values[0]->setText(result.fqdn.empty() ? "(couldn't be built)" : QString::fromStdString(result.fqdn));
	stage_values[1]->setText(result.gcc.empty() ? "(unknown)" : QString::fromStdString(result.gcc));

	const RDNS_STAGE *srv_stages[] = {&result.cname, &result.tls.srv, &result.legacy.srv};
	QLabel *srv_values[] = {stage_values[2], stage_values[3], stage_values[5]};
	for(int i = 0; i < 3; i++) {
		const RDNS_STAGE& stage = *srv_stages[i];
		QLabel *value = srv_values[i];
		if(!stage.attempted) {
			value->setText("(not reached)");
			EDIScopeQtTheme::SetRole(value, "muted");
		} else {
			value->setText(QString(stage.success ? "✓ " : "✗ ") + QString::fromStdString(stage.detail));
			EDIScopeQtTheme::SetRole(value, stage.success ? "ok" : "error");
		}
	}
	SetSIStage(stage_values[4], result.tls);
	SetSIStage(stage_values[6], result.legacy);

	// only meaningful once both transports served a document
	bool both_fetched = result.tls.Fetched() && result.legacy.Fetched();
	stage_titles[STAGE_SI_MATCH]->setVisible(both_fetched);
	stage_values[STAGE_SI_MATCH]->setVisible(both_fetched);
	if(both_fetched) {
		stage_values[STAGE_SI_MATCH]->setText(result.si_differs ?
				"✗ the two documents describe this service differently: what a receiver shows depends on the transport it picked" :
				"✓ both documents describe this service the same way");
		EDIScopeQtTheme::SetRole(stage_values[STAGE_SI_MATCH], result.si_differs ? "error" : "ok");
	}

	result_tabs->setVisible(result.FullyResolved());
	if(result.FullyResolved())
		PopulateResultTabs(result);
}

void EDIScopeQtRDNSWindow::PopulateResultTabs(const RDNS_RESULT& result) {
	// what is shown is what a receiver preferring TLS would have read (ETSI TS 102 818 clause
	// 10.2.2.1); the "Both SI.xml" line above says whether the other transport agrees
	const RDNS_SPI_BRANCH& branch = result.Best();

	auto best_name = [](const RDNS_XML_SERVICE& s) {
		return !s.long_name.empty() ? s.long_name : !s.medium_name.empty() ? s.medium_name : s.short_name;
	};
	auto best_description = [](const RDNS_XML_SERVICE& s) {
		return !s.long_description.empty() ? s.long_description : s.short_description;
	};

	// --- Info ---
	bool have_provider_info = !branch.si_provider.IsEmpty();
	bool have_service_info = branch.si_service_matched && !branch.si_service.IsEmpty();

	info_placeholder->setVisible(!branch.si_parsed || (!have_provider_info && !have_service_info));

	info_provider_name->setVisible(have_provider_info);
	info_provider_desc->setVisible(have_provider_info && !best_description(branch.si_provider).empty());
	if(have_provider_info) {
		info_provider_name->setText("Service Provider: " + QString::fromStdString(best_name(branch.si_provider)));
		info_provider_desc->setText(QString::fromStdString(best_description(branch.si_provider)));
	}
	FillLogoList(info_provider_logos, branch.si_provider.logos);

	info_service_name->setVisible(have_service_info);
	info_service_desc->setVisible(have_service_info && !best_description(branch.si_service).empty());
	if(have_service_info) {
		info_service_name->setText("This service: " + QString::fromStdString(best_name(branch.si_service)));
		info_service_desc->setText(QString::fromStdString(best_description(branch.si_service)));
	}

	// --- Logos --- (this service's own - the serviceProvider's are on the Info tab)
	FillLogoList(logos_list, branch.si_service.logos);
	logos_stack->setCurrentIndex(branch.si_service.logos.empty() ? 0 : 1);

	// --- Bearers ---
	bearers_view->setSortingEnabled(false);	// while filling, or rows end up scattered
	bearers_view->setRowCount((int) branch.si_service.bearers.size());
	for(size_t i = 0; i < branch.si_service.bearers.size(); i++) {
		const RDNS_XML_BEARER& bearer = branch.si_service.bearers[i];
		bearers_view->setItem((int) i, 0, new QTableWidgetItem(QString::fromStdString(bearer.id)));
		bearers_view->setItem((int) i, 1, new EDIScopeQtNumericItem(bearer.bitrate.empty() ? QString() : QString::fromStdString(bearer.bitrate) + " kBit/s",
				bearer.bitrate.empty() ? -1 : atoi(bearer.bitrate.c_str())));
		bearers_view->setItem((int) i, 2, new QTableWidgetItem(QString::fromStdString(bearer.cost)));
		bearers_view->setItem((int) i, 3, new QTableWidgetItem(QString::fromStdString(bearer.mime)));
	}
	bearers_view->setSortingEnabled(true);
	bearers_view->resizeColumnsToContents();

	// --- SI.xml --- (re-indented: servers often send it on a single line)
	xml_view->setPlainText(branch.si_parsed ? IndentXML(QString::fromStdString(branch.si_xml)) :
			QString::fromStdString(branch.si_xml.empty() ? "" : branch.si_xml + "\n\n(couldn't be parsed as well-formed XML)"));
}

void EDIScopeQtRDNSWindow::RequestTest(const SERVICE_ENTRY& service) {
	std::pair<int,int> key(service.sid, service.scids);
	if(pending[key])
		return;
	pending[key] = true;

	for(size_t row = 0; row < services.size(); row++)
		if(services[row].sid == service.sid && services[row].scids == service.scids)
			RefreshRowStatus((int) row);
	ShowDetailForSelection();

	emit TestRequested(service.sid, service.scids, service.ecc, service.eid);
}

void EDIScopeQtRDNSWindow::SetServices(const std::vector<SERVICE_ENTRY>& new_services) {
	// keep the selection on the same service, if it's still there
	int prev_sid = -1, prev_scids = -1;
	int prev_row = SelectedRow();
	if(prev_row >= 0 && prev_row < (int) services.size()) {
		prev_sid = services[prev_row].sid;
		prev_scids = services[prev_row].scids;
	}

	services = new_services;

	// drop stale results/pending state for services no longer listed (e.g. a hot mux reconfiguration)
	std::set<std::pair<int,int>> current_keys;
	for(const SERVICE_ENTRY& s : services)
		current_keys.insert(std::make_pair(s.sid, s.scids));
	for(std::map<std::pair<int,int>,RDNS_RESULT>::iterator it = results.begin(); it != results.end();)
		it = current_keys.count(it->first) ? std::next(it) : results.erase(it);
	for(std::map<std::pair<int,int>,bool>::iterator it = pending.begin(); it != pending.end();)
		it = current_keys.count(it->first) ? std::next(it) : pending.erase(it);

	services_list->blockSignals(true);
	services_list->clearSelection();
	services_list->setRowCount((int) services.size());
	int restore_row = -1;
	for(size_t i = 0; i < services.size(); i++) {
		services_list->setItem((int) i, 0, new QTableWidgetItem(QString::fromStdString(services[i].label)));
		RefreshRowStatus((int) i);
		if(services[i].sid == prev_sid && services[i].scids == prev_scids)
			restore_row = (int) i;
	}

	main_stack->setCurrentIndex(services.empty() ? 0 : 1);

	// nothing selected before (e.g. the window just opened): the first row, rather than requiring
	// an extra click before its trace can be seen
	if(restore_row == -1 && !services.empty())
		restore_row = 0;
	if(restore_row != -1)
		services_list->selectRow(restore_row);
	services_list->blockSignals(false);

	ShowDetailForSelection();
}

void EDIScopeQtRDNSWindow::UpdateResult(int sid, int scids, const RDNS_RESULT& result) {
	std::pair<int,int> key(sid, scids);
	results[key] = result;
	pending[key] = false;

	for(size_t row = 0; row < services.size(); row++)
		if(services[row].sid == sid && services[row].scids == scids)
			RefreshRowStatus((int) row);

	int row = SelectedRow();
	if(row >= 0 && row < (int) services.size() && services[row].sid == sid && services[row].scids == scids)
		ShowDetailForSelection();
}

void EDIScopeQtRDNSWindow::ApplyTheme() {
	for(int row = 0; row < (int) services.size(); row++)
		RefreshRowStatus(row);
}

void EDIScopeQtRDNSWindow::Clear() {
	services.clear();
	services_list->setRowCount(0);
	results.clear();
	pending.clear();
	main_stack->setCurrentIndex(0);
	ShowDetailForSelection();
}
