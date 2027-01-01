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

#include "ediscope_qt.h"

#include "ecc_countries.h"
#include "edi_network_source.h"
#include "edi_to_eti.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <fstream>
#include <sys/stat.h>
#ifdef _WIN32
#include <filesystem>
#include <QDir>
#include <QStandardPaths>
#endif

#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalBlocker>
#include <QUrl>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QPointer>
#include <QStatusBar>
#include <QStyleHints>
#include <QTabWidget>
#include <QToolBar>
#include <QActionGroup>
#include <QStyle>
#include <QToolTip>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QCursor>
#include <QVBoxLayout>


// --- network connect history (persisted to $XDG_CONFIG_HOME/ediscope/network_history, or
// ~/.config/ediscope/network_history) ----------------------------------------------------------
static const size_t NETWORK_HISTORY_MAX_ENTRIES = 20;

// a sentinel entry at the top of the URI combo's dropdown - picking it opens a file chooser
// instead of being treated as a literal URI
static const QString NETWORK_URI_BROWSE_ITEM = "Open EDI/ETI File...";

#ifdef _WIN32
// Windows: the per-user application data folder (e.g. %LOCALAPPDATA%/ediscope/ediscope), as UTF-8
static std::string GetConfigDir() {
	return QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation).toStdString();
}
#else
static std::string GetConfigDir() {
	const char *xdg_config_home = getenv("XDG_CONFIG_HOME");
	std::string base = (xdg_config_home && *xdg_config_home) ? xdg_config_home :
			std::string(getenv("HOME") ? getenv("HOME") : ".") + "/.config";
	return base + "/ediscope";
}
#endif

static std::string GetNetworkHistoryPath() {
	return GetConfigDir() + "/network_history";
}

// the ensemble label last seen on each saved source - a file of its own, "<URI>\t<label>" lines, so
// that network_history stays a plain list of URIs
static std::string GetNetworkLabelsPath() {
	return GetConfigDir() + "/network_labels";
}

static std::vector<std::string> LoadNetworkHistory() {
	static const std::string PREFIX_FILE = "file://";

	std::vector<std::string> result;
#ifdef _WIN32
	std::ifstream file(std::filesystem::path(QString::fromStdString(GetNetworkHistoryPath()).toStdWString()));
#else
	std::ifstream file(GetNetworkHistoryPath());
#endif
	std::string line;
	while(std::getline(file, line) && result.size() < NETWORK_HISTORY_MAX_ENTRIES)
		// file:// sources aren't kept in history
		if(!line.empty() && line.compare(0, PREFIX_FILE.size(), PREFIX_FILE) != 0)
			result.push_back(line);
	return result;
}

static void SaveNetworkHistory(const std::vector<std::string>& history) {
	std::string config_dir = GetConfigDir();

	// best-effort directory creation (also covers a missing ~/.config); errors (incl. EEXIST) are ignored
#ifdef _WIN32
	QDir().mkpath(QString::fromStdString(config_dir));
	std::ofstream file(std::filesystem::path(QString::fromStdString(GetNetworkHistoryPath()).toStdWString()));
#else
	size_t pos = config_dir.find_last_of('/');
	if(pos != std::string::npos)
		mkdir(config_dir.substr(0, pos).c_str(), 0755);
	mkdir(config_dir.c_str(), 0755);

	std::ofstream file(GetNetworkHistoryPath());
#endif
	for(const std::string& uri : history)
		file << uri << "\n";
}

static std::map<std::string, std::string> LoadNetworkLabels() {
	std::map<std::string, std::string> labels;
#ifdef _WIN32
	std::ifstream file(std::filesystem::path(QString::fromStdString(GetNetworkLabelsPath()).toStdWString()));
#else
	std::ifstream file(GetNetworkLabelsPath());
#endif
	std::string line;
	while(std::getline(file, line)) {
		size_t tab = line.find('\t');
		if(tab != std::string::npos && tab > 0)
			labels[line.substr(0, tab)] = line.substr(tab + 1);
	}
	return labels;
}

// (the config dir exists: a label is only saved for a source already in the history)
static void SaveNetworkLabels(const std::map<std::string, std::string>& labels) {
#ifdef _WIN32
	std::ofstream file(std::filesystem::path(QString::fromStdString(GetNetworkLabelsPath()).toStdWString()));
#else
	std::ofstream file(GetNetworkLabelsPath());
#endif
	for(const std::pair<const std::string, std::string>& kv : labels)
		file << kv.first << "\t" << kv.second << "\n";
}

// a saved source as listed: "<URI> - <ensemble label>", or just the URI while no label is known
static QString NetworkHistoryItemText(const std::string& uri, const std::map<std::string, std::string>& labels) {
	std::map<std::string, std::string>::const_iterator it = labels.find(uri);
	return QString::fromStdString(uri) + (it != labels.end() && !it->second.empty() ? " - " + QString::fromStdString(it->second) : QString());
}

static int64_t SteadyNowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static QString ColoredText(const QString& text, const QColor& color) {
	return "<span style=\"color: " + color.name() + ";\">" + text + "</span>";
}

// best-effort, non-normative fallback for encoders that give a PI object neither a <scope> in its
// own content nor a MOT ScopeID/ScopeStart/ScopeEnd parameter (observed on a real BBC capture) -
// some legacy encoders still embed the SId/SCIdS directly in the ContentName instead, e.g.
// "w20251002dC22Ec0.EHB" (date 2025-10-02, SId 0xC22E, SCIdS 0) - ETSI TS 102 371 clause 6.4.5
// NOTE 2 explicitly warns ContentName carries no *guaranteed* meaning, so this is purely a last
// resort to still show *something* useful rather than silently dropping the schedule
static bool TryExtractSidFromLegacyContentName(const std::string& name, uint32_t& sid, int& scids) {
	for(size_t d_pos = name.find('d'); d_pos != std::string::npos; d_pos = name.find('d', d_pos + 1)) {
		size_t c_pos = d_pos + 5;
		if(c_pos >= name.size() || name[c_pos] != 'c')
			continue;

		std::string hex = name.substr(d_pos + 1, 4);
		if(hex.size() != 4 || !std::all_of(hex.begin(), hex.end(), [](unsigned char c) {return isxdigit(c);}))
			continue;

		size_t num_end = c_pos + 1;
		while(num_end < name.size() && isxdigit((unsigned char) name[num_end]))
			num_end++;
		if(num_end == c_pos + 1)
			continue;

		sid = (uint32_t) std::stoul(hex, nullptr, 16);
		scids = std::stoi(name.substr(c_pos + 1, num_end - c_pos - 1), nullptr, 16);
		return true;
	}

	return false;
}


// --- EDIScopeQt -----------------------------------------------------------------
EDIScopeQt::EDIScopeQt(EDIScopeQtOptions options) :
		options(options),
		ensemble_source(nullptr),
		engine_generation(0),
		last_frame_ms(0),
		discarded_fibs(0),
		first_frame_received(false),
		sync_wait_pending(false),
		connection_state_known(false),
		connection_established(false),
		connection_state(SourceConnectionState::CONNECTING),
		rec_file(nullptr),
		rec_duration_ms(0),
		rec_prebuffer_filled_ms(0),
		mux_rec_file(nullptr),
		mux_rec_frames(0),
		mux_rec_convert_to_eti(false),
		mux_rec_convert_errors(0),
		recording(REC_NONE),
		recording_start(0),
		dt_lto(FIC_ENSEMBLE::lto_none),
		current_audio_format_subchid(AUDIO_SERVICE::subchid_none),
		edi_timing_valid(false),
		spi_subchid(-1),
		spi_demux(nullptr),
		spi_mot_decoder(nullptr) {
	switch_service_label = options.initial_label;
	switch_service_sid = options.initial_sid;
	switch_service_scids = options.initial_scids;

	audio_output_type = AudioOutputType::SDL;
#ifndef EDISCOPE_DISABLE_SDL
	if(options.pcm_output)
#endif
		audio_output_type = AudioOutputType::PCM;
	if(options.wav_output)
		audio_output_type = AudioOutputType::WAV;
	if(options.untouched_output)
		audio_output_type = AudioOutputType::Untouched;

	if(this->options.source_format == EnsembleSource::FORMAT_ETI)
		ensemble_player = new ETIPlayer(audio_output_type, options.disable_int_catch_up, this);
	else
		ensemble_player = new EDIPlayer(audio_output_type, options.disable_int_catch_up, this);

	fic_decoder = new FICDecoder(this, options.disable_dyn_fic_msgs);
	mnsc_decoder = new MNSCDecoder(this);
	// also decodes the selected service's PAD (see SetFollowed): this window is told it
	stations_monitor = new StationsMonitor(options.loose, this);
	stations_monitor->Start();
	ensemble_player->SetSubchannelMonitor(stations_monitor);
	// fed the audio played - started only once a program is set (see ApplyWatermarkProgram)
	watermark_decoder = new EDIScopeQtWatermarkDecoder(this);
	ensemble_player->SetAudioTap(watermark_decoder);

	image_archive.SetSettings(EDIScopeQtImageArchive::Load(this->options.recordings_path));

	setWindowTitle("EDIScope v" + QString(EDISCOPE_VERSION));

	InitMenus();
	InitWidgets();

	// the "System" theme follows the desktop's colour scheme as it changes
	connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this, [this]() {
		if(EDIScopeQtTheme::Current() == EDIScopeQtTheme::Theme::SYSTEM)
			ApplyTheme(EDIScopeQtTheme::Theme::SYSTEM);
	});

	// keyboard shortcuts work from anywhere in the window, except while typing a URI
	qApp->installEventFilter(this);

	connect(&status_timer, &QTimer::timeout, this, &EDIScopeQt::UpdateConnectionStatus);
	connect(&status_timer, &QTimer::timeout, this, &EDIScopeQt::UpdateEnsembleRecordingStatus);
	status_timer.start(500);
	UpdateConnectionStatus();

	if(QSettings().value("update/check", true).toBool())
		CheckForNewVersion();

	// initial source from the command line: a file (or file:// URI), or stdin when something is
	// piped in - not an interactive terminal, which would otherwise be read as an ensemble. On
	// Windows, a file only: a GUI application has no usable stdin
#ifdef _WIN32
	if(!options.filename.empty()) {
#else
	if(!options.filename.empty() || !isatty(fileno(stdin))) {
#endif
		EnsembleSource *source;
		if(this->options.source_format == EnsembleSource::FORMAT_ETI)
			source = new ETISource(options.filename, this);
		else
			source = new EDISource(options.filename, this);
		// a file (given, or redirected to stdin) is played at the fixed 24 ms pace, regardless of its
		// timestamps - a pipe (e.g. from socat) is a live source
		struct stat stdin_stat;
		bool stdin_is_file = fstat(fileno(stdin), &stdin_stat) == 0 && S_ISREG(stdin_stat.st_mode);
		ensemble_player->SetIgnoreTimestamps(!options.filename.empty() || stdin_is_file);
		StartSource(source, QString::fromStdString(options.filename.empty() ? "stdin" : options.filename));
		if(this->options.source_format == EnsembleSource::FORMAT_EDI) {
			if(!options.filename.empty() || stdin_is_file)
				ShowEnsembleWaitingMessage(true);
			else
				sync_wait_pending = true;	// a live pipe: with the first frame (see EnsembleProcessFrame)
		}
	}
}

EDIScopeQt::~EDIScopeQt() {
	qApp->removeEventFilter(this);

	// the tool windows have no Qt parent (so that they can go below this one - unless they are
	// pages of this one): deleted here
	delete links_window;
	delete rdns_window;
	delete spi_window;
	delete fig_window;
	delete ann_window;
	delete mnsc_window;
	delete wm_window;
	delete stations_window;
	delete margin_window;
	delete pad_window;

	// signal every worker thread to stop up front, before blocking on any single one of them
	if(ensemble_source)
		ensemble_source->DoExit();
	if(ensemble_player)
		ensemble_player->PrepareStop();

	if(ensemble_source) {
		ensemble_source_thread.join();
		delete ensemble_source;
	}

	delete ensemble_player;

	// the player (which fed them) is gone already
	delete watermark_decoder;	// its program stopped
	delete stations_monitor;
	delete spi_demux;
	delete spi_mot_decoder;

	delete fic_decoder;
	delete mnsc_decoder;

	// a recording still in progress (e.g. interrupted by a signal) is completed rather than truncated
	if(rec_file)
		fclose(rec_file);
}


// --- widgets -----------------------------------------------------------------
void EDIScopeQt::InitMenus() {
	QMenu *menu_file = menuBar()->addMenu("&File");
	QAction *action_open = menu_file->addAction("&Open EDI/ETI File...", this, &EDIScopeQt::OpenFile);
	action_open->setShortcut(QKeySequence::Open);
	menu_file->addSeparator();
	QAction *action_quit = menu_file->addAction("&Quit", this, &QWidget::close);
	action_quit->setShortcut(QKeySequence::Quit);

	QMenu *menu_tools = menuBar()->addMenu("&Tools");
	action_links = menu_tools->addAction("&Links");
	action_links->setCheckable(true);
	action_rdns = menu_tools->addAction("&RadioDNS");
	action_rdns->setCheckable(true);
	action_spi = menu_tools->addAction("&SPI / EPG");
	action_spi->setCheckable(true);
	action_ann = menu_tools->addAction("&Announcements");
	action_ann->setCheckable(true);
	action_mnsc = menu_tools->addAction("&MNSC");
	action_mnsc->setCheckable(true);
	action_fig = menu_tools->addAction("&FIG Analysis");
	action_fig->setCheckable(true);
	action_stations = menu_tools->addAction("S&tations");
	action_stations->setCheckable(true);

	QMenu *menu_record = menuBar()->addMenu("&Record");
	action_record_service = menu_record->addAction("Record current &service", this, &EDIScopeQt::StartServiceRecording);
	action_record_service->setToolTip("The selected service's audio, as broadcast (untouched AAC/MP2 stream)");
	action_record_edi = menu_record->addAction("Record ensemble as &EDI (.edi)", this, [this]() {StartEnsembleRecording(false);});
	action_record_edi->setToolTip("Every EDI AF packet as received - all services, FIC and data (EDI sources only)");
	action_record_eti = menu_record->addAction("Record ensemble as E&TI (.eti)", this, [this]() {StartEnsembleRecording(true);});
	action_record_eti->setToolTip("Every frame as ETI-NI (converted from EDI, or as received from an ETI source) - all services, FIC and data; EDIScope can play it back");
	menu_record->addSeparator();
	action_stop_recording = menu_record->addAction("S&top recording", this, &EDIScopeQt::StopRecording);
	menu_record->setToolTipsVisible(true);

	QMenu *menu_settings = menuBar()->addMenu("&Settings");
	QAction *action_settings = menu_settings->addAction("&Settings...", this, &EDIScopeQt::ShowSettings);
	// kept in this menu on macOS too (not moved to the application menu, which would leave it empty)
	action_settings->setMenuRole(QAction::NoRole);

	QMenu *menu_help = menuBar()->addMenu("&Help");
	menu_help->addAction("&About EDIScope", this, &EDIScopeQt::ShowAbout);
}

QWidget* EDIScopeQt::InitToolBar() {
	QToolBar *toolbar = addToolBar("Main");
	toolbar->setMovable(false);
	toolbar->setFloatable(false);
	toolbar->setContextMenuPolicy(Qt::PreventContextMenu);

	combo_uri = new QComboBox(toolbar);
	combo_uri->setEditable(true);
	combo_uri->setInsertPolicy(QComboBox::NoInsert);
	combo_uri->setMaxVisibleItems(NETWORK_HISTORY_MAX_ENTRIES + 1);	// the whole history, plus the file picker entry
	combo_uri->setMinimumWidth(360);
	combo_uri->lineEdit()->setPlaceholderText("tcp://host:port");
	combo_uri->lineEdit()->setFont(EDIScopeQtTheme::MonoFont());
	combo_uri->setToolTip(
			"EDI network source\n"
			"tcp://host:port\n"
			"udp://host:port (unicast)\n"
			"udp://mcast-ip:port (multicast)\n"
			"\n"
			"Local file source\n"
			"file:///path/to/file.eti (or .edi)\n"
			"...or pick \"" + NETWORK_URI_BROWSE_ITEM + "\" from the dropdown");
	FillNetworkHistory(LoadNetworkHistory(), -1);
	combo_uri->lineEdit()->clear();
	connect(combo_uri, QOverload<int>::of(&QComboBox::activated), this, &EDIScopeQt::OnUriActivated);
	// a saved source picked from the list: the box gets its URI alone - the ensemble label is only
	// there to recognise it in the list, it isn't part of the source
	connect(combo_uri, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
		if(index > 0 && combo_uri->itemData(index).isValid())
			combo_uri->lineEdit()->setText(combo_uri->itemData(index).toString());
	});
	connect(combo_uri->lineEdit(), &QLineEdit::returnPressed, this, [this]() {
		if(!btn_connect->isChecked())
			btn_connect->setChecked(true);
	});
	toolbar->addWidget(combo_uri);

	btn_connect = new QPushButton("Connect", toolbar);
	btn_connect->setObjectName("connectButton");
	btn_connect->setCheckable(true);
	connect(btn_connect, &QPushButton::toggled, this, &EDIScopeQt::OnConnectToggled);
	toolbar->addWidget(btn_connect);

	// the multiplexer, when known to be ODR-DabMux (see ODRDabMuxDetector) - shown
	// once found
	label_odr = new QLabel("ODR", toolbar);
	label_odr->setObjectName("odrBadge");
	label_odr_action = toolbar->addWidget(label_odr);
	label_odr_action->setVisible(false);

	// stops the recording in progress - only shown then (a recording is started from the Record
	// menu), its place kept meanwhile so the toolbar doesn't shift
	QWidget *record_slot = new QWidget(toolbar);
	QHBoxLayout *record_slot_layout = new QHBoxLayout(record_slot);
	record_slot_layout->setContentsMargins(0, 0, 0, 0);
	btn_record = new QPushButton("■ Stop recording", record_slot);
	btn_record->setObjectName("recordButton");
	btn_record->setProperty("recording", true);
	QSizePolicy record_policy = btn_record->sizePolicy();
	record_policy.setRetainSizeWhenHidden(true);
	btn_record->setSizePolicy(record_policy);
	btn_record->hide();
	connect(btn_record, &QPushButton::clicked, this, &EDIScopeQt::StopRecording);
	record_slot_layout->addWidget(btn_record);
	toolbar->addWidget(record_slot);

	label_record = new QLabel(toolbar);
	label_record->setFont(EDIScopeQtTheme::MonoFont());
	label_record->setMinimumWidth(70);
	toolbar->addWidget(label_record);

	shortcuts_separator = toolbar->addSeparator();

	// shortcuts to the tool windows - which ones (3 at most) is set in the settings window
	btn_links = new QPushButton("Links", toolbar);
	btn_links->setCheckable(true);
	btn_links->setToolTip("Service linking, Frequency Information and OE Services (ETSI EN 300 401 clauses 8.1.15/8.1.8/8.1.10), if the ensemble carries any");
	connect(btn_links, &QPushButton::toggled, this, &EDIScopeQt::OnLinksToggled);
	connect(btn_links, &QPushButton::toggled, action_links, &QAction::setChecked);
	connect(action_links, &QAction::triggered, btn_links, &QPushButton::setChecked);
	shortcut_actions["links"] = toolbar->addWidget(btn_links);

	btn_rdns = new QPushButton("RadioDNS", toolbar);
	btn_rdns->setCheckable(true);
	btn_rdns->setToolTip("RadioDNS (ETSI TS 103 270) resolution for the ensemble's services - trace where it works/blocks");
	connect(btn_rdns, &QPushButton::toggled, this, &EDIScopeQt::OnRDNSToggled);
	connect(btn_rdns, &QPushButton::toggled, action_rdns, &QAction::setChecked);
	connect(action_rdns, &QAction::triggered, btn_rdns, &QPushButton::setChecked);
	shortcut_actions["rdns"] = toolbar->addWidget(btn_rdns);

	btn_spi = new QPushButton("SPI / EPG", toolbar);
	btn_spi->setCheckable(true);
	btn_spi->setToolTip("Service and Programme Information (ETSI TS 102 371/102 818), if the ensemble carries any");
	connect(btn_spi, &QPushButton::toggled, this, &EDIScopeQt::OnSPIToggled);
	connect(btn_spi, &QPushButton::toggled, action_spi, &QAction::setChecked);
	connect(action_spi, &QAction::triggered, btn_spi, &QPushButton::setChecked);
	shortcut_actions["spi"] = toolbar->addWidget(btn_spi);

	btn_ann = new QPushButton("Announcements", toolbar);
	btn_ann->setCheckable(true);
	btn_ann->setToolTip("Announcements (ETSI EN 300 401 clause 8.1.6): clusters, support, history and consistency checks");
	connect(btn_ann, &QPushButton::toggled, this, &EDIScopeQt::OnAnnouncementsToggled);
	connect(btn_ann, &QPushButton::toggled, action_ann, &QAction::setChecked);
	connect(action_ann, &QAction::triggered, btn_ann, &QPushButton::setChecked);
	shortcut_actions["ann"] = toolbar->addWidget(btn_ann);

	btn_mnsc = new QPushButton("MNSC", toolbar);
	btn_mnsc->setCheckable(true);
	btn_mnsc->setToolTip("Transmitter set-up and control information carried in the MNSC (ETS 300 799): TII code and offset delay of each transmitter");
	connect(btn_mnsc, &QPushButton::toggled, this, &EDIScopeQt::OnMNSCToggled);
	connect(btn_mnsc, &QPushButton::toggled, action_mnsc, &QAction::setChecked);
	connect(action_mnsc, &QAction::triggered, btn_mnsc, &QPushButton::setChecked);
	shortcut_actions["mnsc"] = toolbar->addWidget(btn_mnsc);

	btn_fig = new QPushButton("FIG Analysis", toolbar);
	btn_fig->setCheckable(true);
	btn_fig->setToolTip("FIG repetition analysis against ETSI TS 103 176");
	connect(btn_fig, &QPushButton::toggled, this, &EDIScopeQt::OnFIGToggled);
	connect(btn_fig, &QPushButton::toggled, action_fig, &QAction::setChecked);
	connect(action_fig, &QAction::triggered, btn_fig, &QPushButton::setChecked);
	shortcut_actions["fig"] = toolbar->addWidget(btn_fig);

	btn_stations = new QPushButton("Stations", toolbar);
	btn_stations->setCheckable(true);
	btn_stations->setToolTip("Every audio service at once: audio format, level, Dynamic Label and slide");
	connect(btn_stations, &QPushButton::toggled, this, &EDIScopeQt::OnStationsToggled);
	connect(btn_stations, &QPushButton::toggled, action_stations, &QAction::setChecked);
	connect(action_stations, &QAction::triggered, btn_stations, &QPushButton::setChecked);
	shortcut_actions["stations"] = toolbar->addWidget(btn_stations);
	ApplyToolbarShortcuts();

	QWidget *spacer = new QWidget(toolbar);
	spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	toolbar->addWidget(spacer);

	btn_stop = new QToolButton(toolbar);
	btn_stop->setText("■");	// the symbol alone - what it does is in its tooltip
	btn_stop->setToolTip("Stop playing the selected service");
	btn_stop->setEnabled(false);
	connect(btn_stop, &QToolButton::clicked, this, [this]() {
		// no service selected: playback stops (see the selection change handler)
		services_view->selectionModel()->clearSelection();
	});
	toolbar->addWidget(btn_stop);

	btn_mute = new QToolButton(toolbar);
	btn_mute->setText("Mute");
	btn_mute->setCheckable(true);
	btn_mute->setToolTip("Mute (M)");
	connect(btn_mute, &QToolButton::toggled, this, &EDIScopeQt::OnMuteToggled);
	toolbar->addWidget(btn_mute);

	slider_volume = new QSlider(Qt::Horizontal, toolbar);
	slider_volume->setRange(0, 100);
	slider_volume->setValue(100);
	slider_volume->setFixedWidth(110);
	slider_volume->setToolTip("Volume");
	slider_volume->setEnabled(ensemble_player->HasAudioVolumeControl());
	connect(slider_volume, &QSlider::valueChanged, this, &EDIScopeQt::OnVolumeChanged);
	toolbar->addWidget(slider_volume);

	return toolbar;
}

void EDIScopeQt::InitWidgets() {
	InitToolBar();

	QWidget *central = new QWidget(this);
	QVBoxLayout *central_layout = new QVBoxLayout(central);
	central_layout->setContentsMargins(12, 12, 12, 12);
	central_layout->setSpacing(12);

	// a new version available (see CheckForNewVersion) - hidden until then
	update_banner = new QFrame(central);
	update_banner->setObjectName("panel");
	QHBoxLayout *update_layout = new QHBoxLayout(update_banner);
	update_layout->setContentsMargins(12, 6, 6, 6);
	update_label = new QLabel(update_banner);
	update_layout->addWidget(update_label, 1);
	QPushButton *update_download = new QPushButton("Download", update_banner);
	connect(update_download, &QPushButton::clicked, this, [this]() {
		// built here, not taken from the response: always the project's own release on GitHub
		QString base = "https://github.com/YoannQueret/ediscope/releases";
#ifdef _WIN32
		QDesktopServices::openUrl(QUrl(base + "/download/" + update_version + "/ediscope-" + update_version + "-windows-x64.exe"));
#else
		QDesktopServices::openUrl(QUrl(base + "/tag/" + update_version));
#endif
	});
	update_layout->addWidget(update_download);
	QToolButton *update_close = new QToolButton(update_banner);
	update_close->setText("✕");
	update_close->setToolTip("Don't show this version again");
	connect(update_close, &QToolButton::clicked, this, [this]() {
		QSettings().setValue("update/ignored_version", update_version);
		update_banner->hide();
	});
	update_layout->addWidget(update_close);
	update_banner->hide();
	central_layout->addWidget(update_banner);

	// services table + CU bar
	panel_services = new EDIScopeQtPanel("Services", central);

	services_model = new EDIScopeQtServicesModel(this);
	services_model->SetTextProvider([this](const LISTED_SERVICE& s, int column) {return ServiceDetailCellText(s, column);});
	services_model->SetToolTipProvider([this](const LISTED_SERVICE& s, int column) {
		// the PAD's conformance faults, if any - else the service's
		if(column == EDIScopeQtServicesModel::COL_PAD) {
			QString issues = EDIScopeQtPADIssues::Summary(ServicePADIssues(s));
			if(!issues.isEmpty())
				return (issues + "\nClick the warning for details (the PAD graph)").toStdString();
		}
		return ServiceToolTip(s);
	});
	services_model->SetDecorationProvider([this](const LISTED_SERVICE& s, int column) {
		if(column != EDIScopeQtServicesModel::COL_PAD || !ServicePADIssues(s).Any())
			return QVariant();
		return QVariant(QIcon(EDIScopeQtToolIcon::Warning(PADWarningSize())));
	});
	services_model->SetCompareProvider([this](const LISTED_SERVICE& a, const LISTED_SERVICE& b, int column) {return ServicesTableColumnCompare(a, b, column);});

	services_proxy = new EDIScopeQtServicesSortProxy(this);
	services_proxy->setSourceModel(services_model);
	services_proxy->setDynamicSortFilter(true);
	services_proxy->sort(EDIScopeQtServicesModel::COL_SLOT, Qt::AscendingOrder);

	services_view = new QTableView(panel_services);
	services_view->setModel(services_proxy);
	services_view->setSelectionBehavior(QAbstractItemView::SelectRows);
	services_view->setSelectionMode(QAbstractItemView::SingleSelection);
	services_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
	services_view->viewport()->setMouseTracking(true);	// a pointing hand over a PAD warning (see eventFilter)
	services_view->setAlternatingRowColors(true);
	services_view->setShowGrid(false);
	services_view->setWordWrap(false);
	services_view->setFont(EDIScopeQtTheme::MonoFont());
	services_view->verticalHeader()->hide();
	services_view->verticalHeader()->setDefaultSectionSize(24);
	services_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
	services_view->setColumnHidden(EDIScopeQtServicesModel::COL_SLOT, true);

	QHeaderView *header = services_view->horizontalHeader();
	header->setHighlightSections(false);
	header->setSectionsClickable(true);
	header->setStretchLastSection(false);
	header->setSortIndicatorShown(false);
	static const int column_widths[] = {70, 60, 50, 160, 100, 110, 90, 90, 90, 90, 90, 70, 90, 170};
	for(int i = 0; i < EDIScopeQtServicesModel::COL_SLOT; i++) {
		header->setSectionResizeMode(i, QHeaderView::Interactive);
		header->resizeSection(i, column_widths[i]);
	}
	// columns as wide as the longest text they can show, in the table's own font
	auto fit_column = [&](int column, const QString& longest) {
		header->resizeSection(column, std::max(column_widths[column], QFontMetrics(services_view->font()).horizontalAdvance(longest) + 24));
	};
	fit_column(EDIScopeQtServicesModel::COL_CUS, "863-863 (864)");
	fit_column(EDIScopeQtServicesModel::COL_BITRATE, "384 kBit/s");
	// with room for a warning in front (conformance faults)
	header->resizeSection(EDIScopeQtServicesModel::COL_PAD, std::max(column_widths[EDIScopeQtServicesModel::COL_PAD],
			QFontMetrics(services_view->font()).horizontalAdvance("88.8 kBit/s") + 24 + services_view->style()->pixelMetric(QStyle::PM_SmallIconSize) + 6));
	connect(header, &QHeaderView::sectionClicked, this, &EDIScopeQt::OnServicesHeaderClicked);

	// room for 10 services at least; a taller window shows more, beyond that they scroll
	services_view->setMinimumHeight(header->sizeHint().height() + 10 * services_view->verticalHeader()->defaultSectionSize() + 4);
	connect(services_view->selectionModel(), &QItemSelectionModel::selectionChanged, this, [this]() {
		LISTED_SERVICE service;	// default: none
		GetSelectedService(service);
		SetService(service);
		cu_bar->SetSelectedSubchId(service.audio_service.subchid);
		stations_window->SetSelected(service.IsPrimary() ? service.sid : LISTED_SERVICE::sid_none);
	});
	panel_services->BodyLayout()->addWidget(services_view, 1);

	QWidget *cu_box = new QWidget(panel_services);
	QVBoxLayout *cu_layout = new QVBoxLayout(cu_box);
	cu_layout->setContentsMargins(12, 9, 12, 9);
	cu_layout->setSpacing(5);
	cu_bar = new EDIScopeQtCUBar(cu_box);
	cu_bar->SetLabelProvider([this](const LISTED_SERVICE& s) {return ServiceDetailCellText(s, EDIScopeQtServicesModel::COL_LABEL);});
	connect(cu_bar, &EDIScopeQtCUBar::ServiceClicked, this, [this](int sid, int scids) {
		int row = services_model->Find(sid, scids);
		if(row != -1)
			SelectSourceRow(row);
	});
	label_cu_usage = new QLabel(cu_box);
	label_cu_usage->setFont(EDIScopeQtTheme::MonoFont());
	EDIScopeQtTheme::SetRole(label_cu_usage, "muted");
	cu_layout->addWidget(cu_bar);
	cu_layout->addWidget(label_cu_usage);
	cu_box->setObjectName("cuBox");
	cu_box->setAttribute(Qt::WA_StyledBackground);
	panel_services->BodyLayout()->addWidget(cu_box);

	central_layout->addWidget(panel_services, 1);

	// lower rows, on a grid so Dynamic Label's right edge lines up with Spectrum's right edge:
	//   Dynamic Label (Stereo Meter + Correlation + Spectrum width) | DL Plus (Level + Slideshow width)
	//   Stereo Meter | Correlation | Spectrum | Level | Slideshow
	QGridLayout *lower_layout = new QGridLayout();
	lower_layout->setHorizontalSpacing(12);
	lower_layout->setVerticalSpacing(12);

	panel_dl = new EDIScopeQtPanel("Dynamic Label", central);
	label_dl = new QLabel(panel_dl);
	label_dl->setTextFormat(Qt::PlainText);
	label_dl->setWordWrap(true);
	label_dl->setAlignment(Qt::AlignLeft | Qt::AlignTop);
	label_dl->setTextInteractionFlags(Qt::TextSelectableByMouse);	// text selection + "Copy" context menu
	label_dl->setContentsMargins(12, 10, 12, 10);
	label_dl->setMinimumHeight(56);
	QFont dl_font = label_dl->font();
	dl_font.setPointSizeF(dl_font.pointSizeF() * 1.15);
	label_dl->setFont(dl_font);
	panel_dl->BodyLayout()->addWidget(label_dl);
	label_dl->setEnabled(false);	// the label alone: its title block stays clickable
	lower_layout->addWidget(panel_dl, 0, 0, 1, 3);
	// the title and its graph icon: one block - one tooltip, a click anywhere on it (caught by the
	// application-wide event filter) shows the PAD of the service over the last 5 minutes
	EDIScopeQtIconButton *btn_pad_graph = new EDIScopeQtIconButton(EDIScopeQtIconButton::Icon::GRAPH, QString());
	connect(btn_pad_graph, &QAbstractButton::clicked, this, &EDIScopeQt::ShowPADGraph);
	panel_dl->AddTitleWidget(btn_pad_graph);
	EDIScopeQtIconButton::MakeHoverBlock(panel_dl->TitleBox());
	panel_dl->TitleBox()->setCursor(Qt::PointingHandCursor);
	panel_dl->TitleBox()->setToolTip("Click for the PAD of this service over the last 5 minutes: Dynamic Label, slideshow...");

	panel_dl_plus = new EDIScopeQtPanel("Dynamic Label Plus", central);
	dl_plus = new EDIScopeQtDLPlusTable(panel_dl_plus);
	panel_dl_plus->BodyLayout()->addWidget(dl_plus);
	lower_layout->addWidget(panel_dl_plus, 0, 3, 1, 2);

	auto add_meter = [&](const QString& title, QWidget *meter, int column) {
		EDIScopeQtPanel *panel = new EDIScopeQtPanel(title, central);
		if(meter == spectrum) {
			EDIScopeQtIconButton *display = new EDIScopeQtIconButton(EDIScopeQtIconButton::Icon::MENU, "Display style");
			connect(display, &QAbstractButton::clicked, this, [this, display]() {
				spectrum->ShowDisplayMenu(display->mapToGlobal(QPoint(0, display->height())));
			});
			panel->AddTitleWidget(display);
		}
		panel->BodyLayout()->setContentsMargins(0, 0, 0, 9);	// keeps clear of the panel's rounded bottom corners
		// a fixed-width meter is centered in its panel (which can be wider, e.g. for its title);
		// Spectrum takes the whole width
		bool fixed_width = meter->sizePolicy().horizontalPolicy() == QSizePolicy::Fixed;
		panel->BodyLayout()->addWidget(meter, 1, fixed_width ? Qt::AlignHCenter : Qt::Alignment());
		lower_layout->addWidget(panel, 1, column);
	};
	stereo_meter = new EDIScopeQtStereoMeter();
	correlation_meter = new EDIScopeQtCorrelationMeter();
	spectrum = new EDIScopeQtSpectrum();
	level_meter = new EDIScopeQtLevelMeter();
	add_meter("Stereo Meter", stereo_meter, 0);
	add_meter("Correlation", correlation_meter, 1);
	add_meter("Spectrum", spectrum, 2);
	add_meter("Level", level_meter, 3);

	EDIScopeQtPanel *panel_slideshow = new EDIScopeQtPanel("Slideshow", central);
	slideshow = new EDIScopeQtSlideshow(panel_slideshow);
	panel_slideshow->BodyLayout()->addWidget(slideshow);
	panel_slideshow->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
	lower_layout->addWidget(panel_slideshow, 1, 4);

	// only Spectrum (and so Dynamic Label above it) takes extra width
	lower_layout->setColumnStretch(2, 1);

	central_layout->addLayout(lower_layout, 0);

	// the main view: the first page - the tool windows being the next ones, in the "everything in
	// one window" mode
	pages = new QStackedWidget(this);
	pages->addWidget(central);
	setCentralWidget(pages);

	links_window = new EDIScopeQtLinksWindow(this);
	connect(links_window, &EDIScopeQtLinksWindow::Closed, this, [this]() {btn_links->setChecked(false);});

	rdns_window = new EDIScopeQtRDNSWindow(this);
	connect(rdns_window, &EDIScopeQtRDNSWindow::Closed, this, [this]() {btn_rdns->setChecked(false);});
	connect(rdns_window, &EDIScopeQtRDNSWindow::TestRequested, this, &EDIScopeQt::StartRDNSTest);

	fig_window = new EDIScopeQtFIGWindow(this, [this]() {return fig_analyzer.Snapshot();});
	connect(fig_window, &EDIScopeQtFIGWindow::Closed, this, [this]() {btn_fig->setChecked(false);});
	connect(fig_window, &EDIScopeQtFIGWindow::ResetRequested, this, [this]() {fig_analyzer.Reset();});

	spi_window = new EDIScopeQtSPIWindow(this);
	connect(spi_window, &EDIScopeQtSPIWindow::Closed, this, [this]() {btn_spi->setChecked(false);});

	mnsc_window = new EDIScopeQtMNSCWindow(this);
	connect(mnsc_window, &EDIScopeQtMNSCWindow::Closed, this, [this]() {btn_mnsc->setChecked(false);});

	// a tool window as the margin's: opened from its status bar indicator only
	wm_window = new EDIScopeQtWatermarkWindow(this, watermark_decoder);
	connect(wm_window, &EDIScopeQtToolWindow::Closed, this, [this]() {HideToolWindow(wm_window);});
	connect(wm_window, &EDIScopeQtToolWindow::BackRequested, this, [this]() {GoBack(wm_window);});
	connect(watermark_decoder, &EDIScopeQtWatermarkDecoder::Changed, this, &EDIScopeQt::UpdateWatermarkIndicator);

	stations_window = new EDIScopeQtStationsWindow(this, stations_monitor);
	connect(stations_window, &EDIScopeQtStationsWindow::Closed, this, [this]() {btn_stations->setChecked(false);});
	connect(stations_window, &EDIScopeQtStationsWindow::StationClicked, this, [this](int sid) {
		// the same selection as the services table's - not while it can't be changed (a recording)
		if(!services_view->isEnabled())
			return;
		// the station playing: stopped, as with the toolbar's stop button
		LISTED_SERVICE selected;
		if(GetSelectedService(selected) && selected.sid == sid && selected.IsPrimary()) {
			services_view->selectionModel()->clearSelection();
			return;
		}
		int row = services_model->Find(sid, LISTED_SERVICE::scids_none);
		if(row != -1)
			SelectSourceRow(row);
	});

	connect(stations_window, &EDIScopeQtStationsWindow::PADGraphRequested, this, [this](int sid) {
		// that station's - without playing it
		int row = services_model->Find(sid, LISTED_SERVICE::scids_none);
		if(row == -1)
			return;
		SetPADService(services_model->At(row));
		ShowPADGraph();
	});

	ann_window = new EDIScopeQtAnnouncementsWindow(this);
	connect(ann_window, &EDIScopeQtAnnouncementsWindow::Closed, this, [this]() {btn_ann->setChecked(false);});
	connect(ann_window, &EDIScopeQtAnnouncementsWindow::FIGAnalysisRequested, this, [this]() {
		if(btn_fig->isChecked())
			ShowToolWindow(fig_window);
		else
			btn_fig->setChecked(true);
	});

	InitMarginWindow();
	pad_window = new EDIScopeQtPADWindow(this, stations_monitor);
	connect(pad_window, &EDIScopeQtToolWindow::Closed, this, [this]() {HideToolWindow(pad_window);});
	connect(pad_window, &EDIScopeQtToolWindow::BackRequested, this, [this]() {GoBack(pad_window);});
	connect(&pad_timer, &QTimer::timeout, this, &EDIScopeQt::UpdatePADColumn);
	pad_timer.start(1000);
	InitSideBar();
	SetOneWindow(QSettings().value("appearance/one_window", false).toBool());

	// status bar
	QFont mono = EDIScopeQtTheme::MonoFont();
	status_connection = new QLabel(this);
	status_ensemble = new QLabel(this);
	status_ensemble->setTextFormat(Qt::RichText);
	status_datetime = new QLabel(this);
	status_edi_delay = new QLabel(this);
	status_asu = new QLabel(this);
	status_asu->setTextFormat(Qt::RichText);
	status_fib = new QLabel(this);
	progress_position = new QProgressBar(this);
	progress_position->setRange(0, 1000);
	progress_position->setFixedWidth(260);
	progress_position->hide();	// invisible until progress updated

	for(QLabel *label : {status_connection, status_ensemble, status_datetime, status_edi_delay, status_asu, status_fib})
		label->setFont(mono);

	// fixed width, so that an announcement never shifts the services title: wide enough for the
	// longest text, e.g. "Announcements: 10 types" or "▶ Programme Information" (as long), right-aligned
	// next to the services count;
	// a click opens the Announcements window
	// (caught by the application-wide event filter)
	status_asu->setFixedWidth(QFontMetrics(mono).horizontalAdvance("Announcements: 10 types") + 24);
	status_asu->setCursor(Qt::PointingHandCursor);
	status_edi_delay->setCursor(Qt::PointingHandCursor);	// a click: its evolution (ShowMarginGraph)

	btn_ensemble_info = new EDIScopeQtIconButton(EDIScopeQtIconButton::Icon::INFO, QString());
	connect(btn_ensemble_info, &QAbstractButton::clicked, this, &EDIScopeQt::ShowEnsembleInfo);
	panel_services->AddTitleWidget(btn_ensemble_info);
	btn_ensemble_info->hide();	// until an ensemble is known
	// the title and its ⓘ: one block - one tooltip, a click anywhere on it
	EDIScopeQtIconButton::MakeHoverBlock(panel_services->TitleBox());

	// the margin and its graph button: one block, with one tooltip (theirs left empty, so the
	// block's shows over both) - a click anywhere on it opens the graph
	margin_block = new QWidget(this);
	QHBoxLayout *margin_layout = new QHBoxLayout(margin_block);
	margin_layout->setContentsMargins(0, 0, 0, 0);
	margin_layout->setSpacing(10);	// a little room between the text and its icon
	status_edi_delay->setObjectName("marginLabel");	// no padding on its right: the icon right after the text
	btn_margin_graph = new EDIScopeQtIconButton(EDIScopeQtIconButton::Icon::GRAPH, QString(), margin_block);
	connect(btn_margin_graph, &QAbstractButton::clicked, this, &EDIScopeQt::ShowMarginGraph);
	margin_layout->addWidget(status_edi_delay);
	margin_layout->addWidget(btn_margin_graph);
	margin_block->setToolTip("Click for EDI margin evolution graph");
	margin_block->setCursor(Qt::PointingHandCursor);
	EDIScopeQtIconButton::MakeHoverBlock(margin_block);
	margin_block->hide();	// until there is a margin

	// the watermark: its state icon and what it found, as one block - a click opens its window
	wm_block = new QWidget(this);
	QHBoxLayout *wm_layout = new QHBoxLayout(wm_block);
	wm_layout->setContentsMargins(8, 0, 0, 0);	// as the other items' padding (none on the icon itself, see the style sheet)
	wm_layout->setSpacing(6);
	wm_icon = new QLabel(wm_block);
	wm_icon->setObjectName("wmIcon");
	wm_icon->setFixedSize(16, 16);
	status_wm = new QLabel(wm_block);
	status_wm->setObjectName("wmLabel");
	status_wm->setFont(mono);
	wm_layout->addWidget(wm_icon);
	wm_layout->addWidget(status_wm);
	wm_block->setCursor(Qt::PointingHandCursor);
	wm_block->hide();	// only with a decoder program set, and a service played
	// a click on the services title: everything about the ensemble (see ShowEnsembleInfo)
	panel_services->TitleBox()->setCursor(Qt::PointingHandCursor);
	status_asu->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
	status_asu->setContentsMargins(0, 0, 10, 0);
	panel_services->AddHeadWidget(status_asu);

	statusBar()->setSizeGripEnabled(false);
	statusBar()->addWidget(status_connection);
	// the ensemble isn't in the status bar: it is in the services title, every detail of it in the
	// dialog its click opens - its label is still kept up to date, hidden, for that dialog
	status_ensemble->hide();
	statusBar()->addWidget(margin_block);
	statusBar()->addWidget(wm_block);
	statusBar()->addPermanentWidget(progress_position);
	// the ensemble's date/time, always in view (left of the FIB CRC errors) - once it is known
	statusBar()->addPermanentWidget(status_datetime);
	status_datetime->hide();
	statusBar()->addPermanentWidget(status_fib);

	status_datetime->setToolTip("Local date/time (from the ensemble)");
	status_fib->setToolTip("FIBs discarded because of a wrong CRC since the source was (re)started");
	UpdateEnsembleDisplay();
	UpdateCUBar();
	ApplyWatermarkProgram(QSettings().value("watermark/decoder").toString(),
			QSettings().value("watermark/profile").toString());

	resize(1500, 980);
}


// --- services table -----------------------------------------------------------------
std::string EDIScopeQt::ServiceDetailCellText(const LISTED_SERVICE& service, int column) const {
	std::string text;
	switch(column) {
	case EDIScopeQtServicesModel::COL_SUBCHID:
		text = std::to_string(service.subchid);
		break;
	case EDIScopeQtServicesModel::COL_SID:	// without the "0x" prefix - unknown for a plain data sub-channel
		if(service.sid != LISTED_SERVICE::sid_none)
			text = StringTools::SidToHex(service.sid);
		break;
	case EDIScopeQtServicesModel::COL_ECC:	// without the "0x" prefix, only shown if it differs from the ensemble's own (FIG 0/9 exception)
		if(service.ecc != LISTED_SERVICE::ecc_none)
			text = StringTools::IntToHex(service.ecc, 2).substr(2);
		break;
	case EDIScopeQtServicesModel::COL_LABEL: {
		if(!service.is_audio) {
			std::map<uint32_t,int>::const_iterator ua_it = service.sid != LISTED_SERVICE::sid_none ?
					known_data_service_ua_types.find((uint32_t) service.sid) : known_data_service_ua_types.end();
			text = ua_it != known_data_service_ua_types.end() ? "(" + FICDecoder::ConvertUATypeToString(ua_it->second) + ")" : "(data service)";
			// its label (FIG 1/5, FIG 2/5), if known, with the application it carries
			std::map<uint32_t, FIC_LABEL>::const_iterator label_it = service.sid != LISTED_SERVICE::sid_none ?
					known_data_service_labels.find((uint32_t) service.sid) : known_data_service_labels.end();
			if(label_it != known_data_service_labels.end())
				text = FICDecoder::ConvertLabelToUTF8(label_it->second, nullptr) + " " + text;
			break;
		}
		text = FICDecoder::ConvertLabelToUTF8(service.label, nullptr);
		if(service.multi_comps)
			text = (!service.IsPrimary() ? "» " : "") + text + (service.IsPrimary() ? " »" : "");
		break; }
	case EDIScopeQtServicesModel::COL_SHORT_LABEL: {
		text = FICDecoder::ShortLabelUTF8(service.label);
		break; }
	case EDIScopeQtServicesModel::COL_CUS:	// first-last CU used, then the number of CUs
		if(!service.subchannel.IsNone() && !service.subchannel.pl.empty())
			text = std::to_string(service.subchannel.start) + "-" + std::to_string(service.subchannel.start + service.subchannel.size - 1) +
					" (" + std::to_string(service.subchannel.size) + ")";
		break;
	case EDIScopeQtServicesModel::COL_PROTECTION:
		text = service.subchannel.pl;
		break;
	case EDIScopeQtServicesModel::COL_BITRATE:
		if(!service.subchannel.IsNone() && !service.subchannel.pl.empty())
			text = std::to_string(service.subchannel.bitrate) + " kBit/s";
		break;
	case EDIScopeQtServicesModel::COL_PAD: {	// every station's, over the last 10 s
		std::map<int, PAD_RATES>::const_iterator it = service.is_audio ? pad_rates.find(service.audio_service.subchid) : pad_rates.end();
		if(it != pad_rates.end())
			text = QString::number(it->second.total, 'f', 1).toStdString() + " kBit/s";
		break; }
	case EDIScopeQtServicesModel::COL_FORMAT:	// only known for the currently playing sub-channel, while it is being decoded
		if(service.is_audio && service.audio_service.subchid == current_audio_format_subchid)
			text = current_audio_format.codec;
		break;
	case EDIScopeQtServicesModel::COL_SAMPLERATE:	// ditto
		if(service.is_audio && service.audio_service.subchid == current_audio_format_subchid && current_audio_format.samplerate_khz)
			text = std::to_string(current_audio_format.samplerate_khz) + " kHz";
		break;
	case EDIScopeQtServicesModel::COL_AUDIO_MODE:	// ditto
		if(service.is_audio && service.audio_service.subchid == current_audio_format_subchid)
			text = current_audio_format.mode;
		break;
	case EDIScopeQtServicesModel::COL_LANGUAGE:
		if(service.subchannel.language != FIC_SUBCHANNEL::language_none)
			text = FICDecoder::ConvertLanguageToString(service.subchannel.language);
		break;
	case EDIScopeQtServicesModel::COL_PTY:
		if(ensemble.inter_table_id != FIC_ENSEMBLE::inter_table_id_none) {
			int pty = service.pty_dynamic != LISTED_SERVICE::pty_none ? service.pty_dynamic : service.pty_static;
			if(pty != LISTED_SERVICE::pty_none)
				text = FICDecoder::ConvertPTYToString(pty, ensemble.inter_table_id);
		}
		break;
	}

	return text;
}

int EDIScopeQt::PADWarningSize() const {
	return services_view->iconSize().isValid() ? services_view->iconSize().height() : services_view->style()->pixelMetric(QStyle::PM_SmallIconSize);
}

bool EDIScopeQt::PADWarningAt(const QPoint& viewport_pos, LISTED_SERVICE& service) const {
	QModelIndex index = services_view->indexAt(viewport_pos);
	if(!index.isValid() || index.column() != EDIScopeQtServicesModel::COL_PAD)
		return false;
	const LISTED_SERVICE& s = services_model->At(services_proxy->mapToSource(index).row());
	if(!ServicePADIssues(s).Any())
		return false;

	// where the style draws the cell's icon
	QStyleOptionViewItem option;
	option.initFrom(services_view->viewport());
	option.rect = services_view->visualRect(index);
	option.features = QStyleOptionViewItem::HasDecoration | QStyleOptionViewItem::HasDisplay;
	option.decorationSize = QSize(PADWarningSize(), PADWarningSize());
	option.decorationPosition = QStyleOptionViewItem::Left;
	option.decorationAlignment = Qt::AlignCenter;
	option.displayAlignment = Qt::AlignLeft | Qt::AlignVCenter;
	option.text = index.data().toString();
	option.font = services_view->font();
	QRect icon = services_view->style()->subElementRect(QStyle::SE_ItemViewItemDecoration, &option, services_view);
	if(!icon.adjusted(-3, -3, 3, 3).contains(viewport_pos))
		return false;
	service = s;
	return true;
}

PAD_ISSUES EDIScopeQt::ServicePADIssues(const LISTED_SERVICE& service) const {
	std::map<int, PAD_RATES>::const_iterator it = service.is_audio ? pad_rates.find(service.audio_service.subchid) : pad_rates.end();
	return it != pad_rates.end() ? it->second.issues : PAD_ISSUES();
}

std::string EDIScopeQt::ServiceToolTip(const LISTED_SERVICE& service) const {
	if(service.sid == LISTED_SERVICE::sid_none)
		return "";
	std::string text = "SID: " + StringTools::SidToHex(service.sid);

	int ecc = service.ecc != LISTED_SERVICE::ecc_none ? service.ecc : ensemble.ecc;
	if(ecc != FIC_ENSEMBLE::ecc_none) {
		text += "\n" "ECC: " + StringTools::IntToHex(ecc, 2).substr(2);
		// the ECC+country-nibble convention only applies to 16-bit (programme service) SIds
		if(service.sid <= 0xFFFF) {
			const char *country = LookupECCCountry(ecc, service.sid >> 12);
			if(country)
				text += " (" + std::string(country) + ")";
		}
	}
	if(!service.is_audio)
		text += "\n" "Data service (not playable)";
	return text;
}

int EDIScopeQt::ServicesTableColumnCompare(const LISTED_SERVICE& sa, const LISTED_SERVICE& sb, int column) const {
	switch(column) {
	case EDIScopeQtServicesModel::COL_SUBCHID:
		return sa.subchid - sb.subchid;
	case EDIScopeQtServicesModel::COL_SID:	// sid_none (-1) sorts before every real SId
		return sa.sid - sb.sid;
	case EDIScopeQtServicesModel::COL_ECC:	// ecc_none (-1) sorts before every real ECC
		return sa.ecc - sb.ecc;
	case EDIScopeQtServicesModel::COL_CUS: {	// by position (shown first), then number of CUs; unknown sorts last
		bool ka = !sa.subchannel.IsNone() && !sa.subchannel.pl.empty();
		bool kb = !sb.subchannel.IsNone() && !sb.subchannel.pl.empty();
		int va = ka ? sa.subchannel.start : INT_MAX;
		int vb = kb ? sb.subchannel.start : INT_MAX;
		if(va != vb)
			return va < vb ? -1 : 1;
		va = ka ? sa.subchannel.size : INT_MAX;
		vb = kb ? sb.subchannel.size : INT_MAX;
		return va < vb ? -1 : (va > vb ? 1 : 0); }
	case EDIScopeQtServicesModel::COL_BITRATE: {	// unknown sorts last
		int va = (!sa.subchannel.IsNone() && !sa.subchannel.pl.empty()) ? sa.subchannel.bitrate : INT_MAX;
		int vb = (!sb.subchannel.IsNone() && !sb.subchannel.pl.empty()) ? sb.subchannel.bitrate : INT_MAX;
		return va < vb ? -1 : (va > vb ? 1 : 0); }
	case EDIScopeQtServicesModel::COL_PAD: {	// unknown sorts last
		auto value = [this](const LISTED_SERVICE& s) {
			std::map<int, PAD_RATES>::const_iterator it = s.is_audio ? pad_rates.find(s.audio_service.subchid) : pad_rates.end();
			return it != pad_rates.end() ? it->second.total : 1e9f;
		};
		float va = value(sa), vb = value(sb);
		return va < vb ? -1 : (va > vb ? 1 : 0); }
	case EDIScopeQtServicesModel::COL_SAMPLERATE: {	// only known for the currently playing sub-channel - unknown sorts last
		int va = (sa.is_audio && sa.audio_service.subchid == current_audio_format_subchid && current_audio_format.samplerate_khz) ? (int) current_audio_format.samplerate_khz : INT_MAX;
		int vb = (sb.is_audio && sb.audio_service.subchid == current_audio_format_subchid && current_audio_format.samplerate_khz) ? (int) current_audio_format.samplerate_khz : INT_MAX;
		return va < vb ? -1 : (va > vb ? 1 : 0); }
	default:	// text-based columns - sort by the same text shown in the cell
		return ServiceDetailCellText(sa, column).compare(ServiceDetailCellText(sb, column));
	}
}

void EDIScopeQt::OnServicesHeaderClicked(int column) {
	Qt::SortOrder order = Qt::AscendingOrder;
	if(services_proxy->sortColumn() == column && services_proxy->sortOrder() == Qt::AscendingOrder)
		order = Qt::DescendingOrder;

	services_proxy->sort(column, order);
	services_view->horizontalHeader()->setSortIndicatorShown(true);
	services_view->horizontalHeader()->setSortIndicator(column, order);
	UpdateStations();	// in the same order
}

bool EDIScopeQt::GetSelectedService(LISTED_SERVICE& service) const {
	QModelIndexList rows = services_view->selectionModel()->selectedRows();
	if(rows.isEmpty())
		return false;
	QModelIndex source = services_proxy->mapToSource(rows.first());
	if(!source.isValid())
		return false;
	service = services_model->At(source.row());
	return true;
}

int EDIScopeQt::GetSelectedServiceIndex() const {
	QModelIndexList rows = services_view->selectionModel()->selectedRows();
	return rows.isEmpty() ? -1 : rows.first().row();
}

void EDIScopeQt::SelectSourceRow(int row) {
	QModelIndex index = services_proxy->mapFromSource(services_model->index(row, 0));
	if(!index.isValid())
		return;
	services_view->selectionModel()->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
	services_view->scrollTo(index);
}

void EDIScopeQt::TrySwitchService(int index) {
	// switch, if allowed and index valid (in the order shown)
	if(!services_view->isEnabled() || index < 0 || index >= services_proxy->rowCount())
		return;

	QModelIndex proxy_index = services_proxy->index(index, 0);
	if(!(services_proxy->flags(proxy_index) & Qt::ItemIsSelectable))
		return;
	services_view->selectionModel()->setCurrentIndex(proxy_index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
	services_view->scrollTo(proxy_index);
}

void EDIScopeQt::RebuildDataSubchannelRows() {
	services_model->RebuildDataSubchannelRows(known_subchannels, known_data_service_sids);
}

void EDIScopeQt::UpdateCUBar() {
	cu_bar->SetServices(services_model->Services());
	cu_bar->SetSubchannels(known_subchannels);

	LISTED_SERVICE selected;
	cu_bar->SetSelectedSubchId(GetSelectedService(selected) ? selected.audio_service.subchid : AUDIO_SERVICE::subchid_none);

	size_t used = cu_bar->UsedCUs();
	size_t free = used < EDIScopeQtCUBar::total_cus ? EDIScopeQtCUBar::total_cus - used : 0;
	label_cu_usage->setText(QString("CU usage: %1 / %2 (%3 free)").arg(used).arg(EDIScopeQtCUBar::total_cus).arg(free));

	size_t audio_services = 0;
	for(const LISTED_SERVICE& service : services_model->Services())
		if(service.is_audio)
			audio_services++;
	panel_services->SetInfo(audio_services == 1 ? "1 service" : QString("%1 services").arg(audio_services));
}


// --- service selection -----------------------------------------------------------------
void EDIScopeQt::SetService(const LISTED_SERVICE& service) {
	SetPADService(service);

	// (re)set title/record button
	if(!service.IsNone()) {
		setWindowTitle(QString::fromStdString(FICDecoder::ConvertLabelToUTF8(service.label, nullptr)) + " - EDIScope");
		UpdateRecordingUI();
	} else {
		setWindowTitle("EDIScope");
		UpdateRecordingUI();
	}

	UpdateAnnouncementSupport(service);

	// if the audio service changed, reset format/DL/slide + switch
	bool audio_service_changed = !ensemble_player->IsSameAudioService(service.audio_service);
	if(audio_service_changed) {
		// stop playback of old service
		if(options.rec_prebuffer_size_s > 0)
			ensemble_player->RemoveUntouchedStreamConsumer(this);
		ensemble_player->SetAudioService(AUDIO_SERVICE());

		current_audio_format_subchid = AUDIO_SERVICE::subchid_none;
		services_model->RefreshAll();

		label_dl->setEnabled(false);
		label_dl->clear();
		panel_dl->setToolTip(QString());
		dl_plus->ClearDLPlusInfo();
		level_meter->Reset();
		spectrum->Reset();
		stereo_meter->Reset();
		correlation_meter->Reset();

		if(!service.HasSLS())
			slideshow->ClearSlide();

		{
			std::lock_guard<std::mutex> lock(rec_mutex);

			// clear prebuffer, if enabled
			if(options.rec_prebuffer_size_s > 0) {
				rec_prebuffer.clear();
				rec_prebuffer_filled_ms = 0;
			}

			UpdateRecStatus(!service.IsNone());
		}

		// the watermark decoder: a new one for the new service, started with its audio
		watermark_decoder->SetService(service.IsNone() ? QString() : QString::fromStdString(FICDecoder::ConvertLabelToUTF8(service.label, nullptr)));

		// start playback of new service
		ensemble_player->SetAudioService(service.audio_service);
		if(options.rec_prebuffer_size_s > 0)
			ensemble_player->AddUntouchedStreamConsumer(this);
	}

	// its PAD: decoded by the stations monitor, which has decoded every station's all along - also
	// applies a slideshow signalled later on (FIG 0/13)
	STATION_CONFIG followed;
	followed.audio_service = service.audio_service;
	followed.sls_app_type = service.HasSLS() ? service.sls_app_type : -1;
	followed_subchid = service.audio_service.subchid;
	followed_sid = service.sid;
	stations_monitor->SetFollowed(followed);

	// its current Dynamic Label shown right away, rather than only once sent again
	DL_STATE dl;
	if(audio_service_changed && stations_monitor->GetDynamicLabel(service.audio_service.subchid, dl))
		OnChangeDynamicLabel(dl);

	// (re)init SLS on new service (having SLS) only once
	if(service.HasSLS() && (audio_service_changed || slideshow->IsEmptySlide())) {
		slideshow->AwaitSlide();

		// its last slides shown right away, in the order received (as if just received) - the last
		// one as the slide, the others in the history strip - rather than only once the next one is
		// received in full. Only the last one is archived: the others were received at an unknown time
		std::vector<MOT_FILE> slides;
		if(stations_monitor->GetSlides(service.audio_service.subchid, slides)) {
			for(const MOT_FILE& slide : slides)
				slideshow->UpdateSlide(slide);
			if(!ensemble.IsNone())
				image_archive.SaveSlide(ensemble.eid, (uint32_t) service.sid, slides.back());
		}
	}
}

void EDIScopeQt::UpdateAnnouncementSupport(const LISTED_SERVICE& service) {
	// a fixed-width indicator for the selected service (see InitWidgets): its number of supported
	// announcement types, or the announcement in progress - "▶" on this service's own sub-channel,
	// "◆" on another one. The details are in the tooltip and in the Announcements window
	// a link to the Announcements window only when there is something to see there for this service
	QString click = "<br><br>Click to open the Announcements window.";
	auto set_link = [this](bool link) {
		status_asu->setProperty("link", link);
		status_asu->setCursor(link ? Qt::PointingHandCursor : Qt::ArrowCursor);
	};
	if(service.IsNone()) {
		status_asu->setText(ColoredText("Announcements: —", EDIScopeQtTheme::text_muted));
		status_asu->setToolTip("Announcements: no service selected");
		set_link(false);
		return;
	}
	if(service.asu_flags == LISTED_SERVICE::asu_flags_none) {
		status_asu->setText(ColoredText("Announcements: none", EDIScopeQtTheme::text_muted));
		status_asu->setToolTip("Announcements: this service cannot be interrupted by any announcement (no FIG 0/18 support)");
		set_link(false);
		return;
	}
	set_link(true);

	// every supported type, and those in progress
	QStringList supported;
	std::vector<std::pair<QString, bool>> active;	// type name, on this service's own sub-channel
	for(int type = 0; type < 16; type++) {
		uint16_t type_flag = 1 << type;
		if(!(service.asu_flags & type_flag))
			continue;
		QString name = QString::fromStdString(FICDecoder::ConvertASuTypeToString(type));

		enum {NONE, OTHER, OWN} state = NONE;
		for(const cids_t::value_type& cid : service.cids) {
			asw_clusters_t::const_iterator it = ensemble.asw_clusters.find(cid);
			if(it == ensemble.asw_clusters.cend() || !it->second.IsActive() || !(it->second.asw_flags & type_flag))
				continue;
			if(it->second.subchid == service.audio_service.subchid)
				state = OWN;
			else if(state == NONE)
				state = OTHER;
		}

		if(state == NONE) {
			supported << name.toHtmlEscaped();
		} else {
			active.emplace_back(name, state == OWN);
			supported << "<b>" + QString(state == OWN ? "▶ " : "◆ ") + name.toHtmlEscaped() + "</b>";
		}
	}

	QString text;
	if(active.empty()) {
		text = QString("Announcements: %1 type%2").arg(supported.size()).arg(supported.size() == 1 ? "" : "s");
	} else {
		bool own = false;
		for(const std::pair<QString, bool>& a : active)
			own |= a.second;
		QString label = active.size() == 1 ? active.front().first : QString("%1 in progress").arg(active.size());
		text = QString("<span style=\"background: %1; color: #0d1210;\">&nbsp;%2 %3&nbsp;</span>")
				.arg(own ? "#fbbf24" : "#22d3ee").arg(own ? "▶" : "◆").arg(label.toHtmlEscaped());
	}

	// tooltip: the supported types, the clusters
	QString tooltip = "<b>Announcements</b> that may interrupt this service (FIG 0/18):<br>" + supported.join("<br>");
	QString clusters;
	for(const cids_t::value_type& cid : service.cids) {
		asw_clusters_t::const_iterator it = ensemble.asw_clusters.find(cid);
		clusters += clusters.isEmpty() ? "" : ", ";
		clusters += QString::asprintf("0x%02X", cid);
		if(it != ensemble.asw_clusters.cend() && it->second.IsActive())
			clusters += " (in progress on SubChId " + QString::number(it->second.subchid) + ")";
	}
	tooltip += "<br><br>Cluster(s): " + (clusters.isEmpty() ? QString("none") : clusters);
	tooltip += "<br><br>▶ in progress on this service's sub-channel<br>◆ in progress on another sub-channel" + click;

	status_asu->setText(text);
	status_asu->setToolTip(tooltip);
}

void EDIScopeQt::UpdateEnsembleDisplay() {
	if(ensemble.IsNone()) {
		if(!status_ensemble->text().contains("Waiting"))
			status_ensemble->setText(ColoredText("Ensemble: -", EDIScopeQtTheme::text_muted));
		status_ensemble->setToolTip(QString());
		btn_ensemble_info->hide();
		if(!panel_services->property("waiting").toBool()) {
			panel_services->SetTitle("Services");
			panel_services->TitleBox()->setToolTip(QString());	// nothing to show yet
		}
		return;
	}
	panel_services->setProperty("waiting", false);

	std::string charset_name;
	std::string label_plain = FICDecoder::ConvertLabelToUTF8(ensemble.label, &charset_name);
	std::string short_label_plain = FICDecoder::ShortLabelUTF8(ensemble.label);
	QString eid = QString::fromStdString(StringTools::IntToHex(ensemble.eid, 4).substr(2));

	std::string tooltip_text =
			"Short label: \"" + short_label_plain + "\"\n"
			"Label charset: " + charset_name + "\n"
			"EId: " + eid.toStdString() + "\n"
			"Alarm flag: " + (ensemble.al_flag ? "true" : "false");
	QString ecc_text;
	if(ensemble.ecc != FIC_ENSEMBLE::ecc_none) {
		ecc_text = QString::fromStdString(StringTools::IntToHex(ensemble.ecc, 2).substr(2));
		tooltip_text += "\n" "ECC: " + ecc_text.toStdString();
		const char *country = LookupECCCountry(ensemble.ecc, ensemble.eid >> 12);
		if(country) {
			tooltip_text += " (" + std::string(country) + ")";
			ecc_text += " (" + QString(country) + ")";
		}
	}
	if(ensemble.lto != FIC_ENSEMBLE::lto_none)
		tooltip_text += "\n" "LTO: " + FICDecoder::ConvertLTOToString(ensemble.lto);
	if(ensemble.inter_table_id != FIC_ENSEMBLE::inter_table_id_none)
		tooltip_text += "\n" "International table ID: " + StringTools::IntToHex(ensemble.inter_table_id, 2) + " (" + FICDecoder::ConvertInterTableIDToString(ensemble.inter_table_id) + ")";

	QString label = QString::fromStdString(label_plain).toHtmlEscaped();
	QString text = "Ensemble: " + ColoredText(label, EDIScopeQtTheme::text_strong) +
			" (" + QString::fromStdString(short_label_plain).toHtmlEscaped() + ")" +
			" · EId " + eid;
	if(!ecc_text.isEmpty())
		text += " · ECC " + ecc_text.toHtmlEscaped();

	status_ensemble->setText(text);
	status_ensemble->setToolTip(QString::fromStdString(tooltip_text));
	panel_services->SetTitle("Services — " + QString::fromStdString(label_plain) + " (EId " + eid + ")");
	btn_ensemble_info->show();
	panel_services->TitleBox()->setToolTip("Click for ensemble details");
}

void EDIScopeQt::UpdateConnectionStatus() {
	// shape and text tell the state apart, the colour only reinforces it
	QString text;
	QString tooltip;
	bool failed = connection_state_known && (connection_state == SourceConnectionState::HOST_UNRESOLVED ||
			connection_state == SourceConnectionState::CONNECT_FAILED);
	if(!ensemble_source && !failed) {
		text = ColoredText("○ Disconnected", EDIScopeQtTheme::text_muted);
	} else if(connection_state_known && connection_state != SourceConnectionState::CONNECTED) {
		// a connected source (EDI/TCP) that isn't connected (yet), or whose first connection failed
		// (then disconnected: the failure stays in view until the next connect) - the other sources
		// never report a state
		switch(connection_state) {
		case SourceConnectionState::HOST_UNRESOLVED:
			text = ColoredText("✗ Host not found", EDIScopeQtTheme::error);
			tooltip = "The host name can't be resolved: " + connection_detail;
			break;
		case SourceConnectionState::CONNECT_FAILED:
			text = ColoredText("✗ Connection failed", EDIScopeQtTheme::error);
			tooltip = "The connection failed: " + connection_detail;
			break;
		default:
			text = ColoredText("◌ Connecting...", EDIScopeQtTheme::text_muted);
			if(!connection_detail.isEmpty())
				tooltip = connection_detail + ": reconnecting";
			break;
		}
		if(failed && ensemble_source)
			tooltip += QString("\nRetrying every %1 s.").arg(EnsembleSource::RECONNECT_DELAY_S);
	} else {
		int64_t last = last_frame_ms;
		if(last != 0 && SteadyNowMs() - last < 2000)
			text = ColoredText("● Receiving", EDIScopeQtTheme::ok);
		else
			text = ColoredText("▲ No data", EDIScopeQtTheme::warning);
	}
	status_connection->setText(text);
	if(source_uri.isEmpty())
		status_connection->setToolTip(tooltip.isEmpty() ? QString("No source") : tooltip);
	else
		status_connection->setToolTip("Source: " + source_uri + (tooltip.isEmpty() ? QString() : "\n" + tooltip));

	unsigned int fibs = discarded_fibs;
	status_fib->setText(QString("FIB CRC errors: %1").arg(fibs));
	EDIScopeQtTheme::SetRole(status_fib, fibs ? "warning" : "");
}


// --- source handling -----------------------------------------------------------------
void EDIScopeQt::EnsureEnsemblePlayer(const std::string& format) {
	if(options.source_format == format)
		return;

	ensemble_player->SetSubchannelMonitor(nullptr);
	delete ensemble_player;

	options.source_format = format;
	if(format == EnsembleSource::FORMAT_ETI)
		ensemble_player = new ETIPlayer(audio_output_type, options.disable_int_catch_up, this);
	else
		ensemble_player = new EDIPlayer(audio_output_type, options.disable_int_catch_up, this);

	ensemble_player->SetSubchannelMonitor(stations_monitor);
	ensemble_player->SetAudioTap(watermark_decoder);

	// preserve mute/volume across the swap
	slider_volume->setEnabled(ensemble_player->HasAudioVolumeControl());
	ensemble_player->SetAudioMute(btn_mute->isChecked());
	ensemble_player->SetAudioVolume(slider_volume->value() / 100.0);
}

void EDIScopeQt::ShowEnsembleWaitingMessage(bool file) {
	// a file is played at a fixed pace, regardless of its timestamps: nothing else to wait for
	if(file) {
		status_ensemble->setText(ColoredText("<i>Waiting for the ensemble...</i>", EDIScopeQtTheme::text_muted));
		status_ensemble->setToolTip(QString());
		panel_services->SetTitle("Services — waiting for the ensemble...");
		panel_services->TitleBox()->setToolTip(QString());
		panel_services->setProperty("waiting", true);
		return;
	}

	// an EDI source's frames are only actually decoded once their own embedded timestamp comes
	// due (see EDIPlayer) - with a mux configured for a large TIST offset, that can hold back the
	// first FIG 0/0 (ensemble label) for that many seconds after the connection itself succeeded
	status_ensemble->setText(ColoredText("<i>Waiting for timestamp synchronisation...</i>", EDIScopeQtTheme::text_muted));
	status_ensemble->setToolTip(
			"EDI frames are held back and only decoded once their own embedded timestamp comes due.\n"
			"With a mux configured for a large TIST offset, this can take several seconds - even "
			"though the connection itself already succeeded.");
	panel_services->SetTitle("Services — waiting for timestamp synchronisation...");
	panel_services->TitleBox()->setToolTip(status_ensemble->toolTip());
	panel_services->setProperty("waiting", true);
}

void EDIScopeQt::StartSource(EnsembleSource *source, const QString& uri) {
	ensemble_source = source;
	source_uri = uri;
	last_frame_ms = 0;
	discarded_fibs = 0;
	first_frame_received = false;
	connection_state_known = false;
	connection_established = false;
	connection_detail.clear();
	// the FIG analysis only starts with its window - right away, if it is already open
	if(fig_window->isVisible())
		StartFIGAnalysis();
	ensemble_source_thread = std::thread(&EnsembleSource::Main, ensemble_source);
	UpdateConnectionStatus();
	UpdateRecordingUI();
}

void EDIScopeQt::StopEnsembleSource() {
	// a recording doesn't outlive its source
	StopRecording();

	StopSPIService();
	known_service_names.clear();

	if(ensemble_source) {
		ensemble_source->DoExit();
		ensemble_source_thread.join();
		delete ensemble_source;
		ensemble_source = nullptr;
	}
	source_uri.clear();
	source_label.clear();
	history_pending_uri.clear();
	sync_wait_pending = false;
	connection_state_known = false;
	connection_detail.clear();

	// frames of the previous connection still waiting for their due time must not refill the FIC
	// (nor play their audio) after the reset below, and reports already on their way to the UI
	// thread are dropped (see PostFromEngine)
	ensemble_player->Flush();
	fic_decoder->Reset();
	label_odr_action->setVisible(false);
	label_odr->setToolTip(QString());
	mnsc_decoder->Reset();
	image_archive.Reset();
	// a new source starts without analysis (see StartSource)
	fig_analysis_running = false;
	fig_analyzer.Reset();
	engine_generation++;

	services_view->selectionModel()->clearSelection();
	services_model->Clear();
	rdns_results.clear();
	rdns_window->Clear();
	rdns_tested_params.clear();
	rdns_pending.clear();
	service_linking_sets.clear();
	frequency_infos.clear();
	oe_services.clear();
	links_window->Clear();
	oe_asw_clusters.clear();
	ann_window->Clear();
	mnsc_window->Clear();
	watermark_decoder->SetService(QString());
	stations_window->Clear();	// no frame is being decoded any more (see Flush above)
	known_subchannels.clear();
	known_data_service_sids.clear();
	margin_history.clear();
	margin_valid_since_ms = 0;
	margin_last_ms = 0;
	known_data_service_ua_types.clear();
	known_data_service_labels.clear();
	ensemble = FIC_ENSEMBLE();
	panel_services->setProperty("waiting", false);
	UpdateEnsembleDisplay();
	UpdateAlarm();
	UpdateCUBar();
	UpdateStations();
	ensemble_player->StopAudio();

	// position progress only applies to a file source
	progress_position->hide();

	status_datetime->clear();
	status_datetime->hide();
	status_datetime->setToolTip("Local date/time (from the ensemble)");
	status_edi_delay->clear();
	margin_block->hide();
	edi_timing_valid = false;

	utc_dt_curr = FIC_DAB_DT();
	dt_lto = FIC_ENSEMBLE::lto_none;
	dt_str_prev = "";

	last_frame_ms = 0;
	discarded_fibs = 0;
	UpdateConnectionStatus();
	UpdateRecordingUI();
}

void EDIScopeQt::AddToNetworkHistory(const std::string& uri) {
	std::vector<std::string> history = LoadNetworkHistory();
	history.erase(std::remove(history.begin(), history.end(), uri), history.end());
	history.insert(history.begin(), uri);
	if(history.size() > NETWORK_HISTORY_MAX_ENTRIES)
		history.resize(NETWORK_HISTORY_MAX_ENTRIES);
	SaveNetworkHistory(history);

	// the label may have come before the source joined the history (see OnChangeEnsemble)
	if(!source_label.empty() && QString::fromStdString(uri) == source_uri)
		UpdateNetworkLabel(uri, source_label);
	FillNetworkHistory(history, 1);
}

// the saved sources in the URI box: the file picker entry, then each source ("<URI> - <ensemble
// label>"), its URI as the item's data; current: the index to select (-1: none)
void EDIScopeQt::FillNetworkHistory(const std::vector<std::string>& history, int current) {
	std::map<std::string, std::string> labels = LoadNetworkLabels();
	combo_uri->blockSignals(true);
	combo_uri->clear();
	combo_uri->addItem(NETWORK_URI_BROWSE_ITEM);
	for(const std::string& uri : history)
		combo_uri->addItem(NetworkHistoryItemText(uri, labels), QString::fromStdString(uri));
	combo_uri->setCurrentIndex(current);
	if(current > 0)
		combo_uri->lineEdit()->setText(combo_uri->itemData(current).toString());	// the URI alone (see above)
	combo_uri->blockSignals(false);
	FitNetworkHistoryList();
}

// the dropdown list as wide as its longest entry (the labels make them longer than the box)
void EDIScopeQt::FitNetworkHistoryList() {
	QFontMetrics metrics(combo_uri->view()->font());
	int width = 0;
	for(int i = 0; i < combo_uri->count(); i++)
		width = std::max(width, metrics.horizontalAdvance(combo_uri->itemText(i)));
	combo_uri->view()->setMinimumWidth(width + 40);
}

// the ensemble label of a saved source, as last seen - updated if it changed
void EDIScopeQt::UpdateNetworkLabel(const std::string& uri, const std::string& label) {
	std::vector<std::string> history = LoadNetworkHistory();
	if(std::find(history.begin(), history.end(), uri) == history.end())
		return;	// not (yet) a saved source

	std::map<std::string, std::string> labels = LoadNetworkLabels();
	if(labels[uri] == label)
		return;
	labels[uri] = label;
	// only the saved sources' labels are kept
	for(std::map<std::string, std::string>::iterator it = labels.begin(); it != labels.end();) {
		if(std::find(history.begin(), history.end(), it->first) == history.end())
			it = labels.erase(it);
		else
			++it;
	}
	SaveNetworkLabels(labels);

	// the list shows it right away - the box keeps the URI alone (setItemText() would put the new
	// text in it, if that source is the current one)
	int index = combo_uri->findData(QString::fromStdString(uri));
	if(index > 0) {
		QString box_text = combo_uri->lineEdit()->text();
		combo_uri->setItemText(index, NetworkHistoryItemText(uri, labels));
		combo_uri->lineEdit()->setText(box_text);
		FitNetworkHistoryList();
	}
}

void EDIScopeQt::OnUriActivated(int index) {
	if(combo_uri->itemText(index) != NETWORK_URI_BROWSE_ITEM)
		return;
	combo_uri->lineEdit()->clear();
	OpenFile();
}

void EDIScopeQt::OpenFile() {
	QString filename = QFileDialog::getOpenFileName(this, "Open EDI/ETI File", QString(), "ETI/EDI files (*.eti *.edi);;All files (*)");
	if(filename.isEmpty())
		return;

	// a proper file URI: "%" percent-encoded (it is decoded again by FilePathFromArg), and
	// "file:///C:/dir/file" on Windows - "file://" + "C:/dir/file" would read as a host "C:"
	combo_uri->lineEdit()->setText(QUrl::fromLocalFile(filename).toString());

	// same as pressing Enter in the URI box - start right away (restart, if already connected)
	if(btn_connect->isChecked())
		btn_connect->setChecked(false);
	btn_connect->setChecked(true);
}

void EDIScopeQt::OnConnectToggled(bool checked) {
	if(!checked) {
		StopEnsembleSource();
		combo_uri->setEnabled(true);
		btn_connect->setText("Connect");
		return;
	}

	// (should the box ever hold a listed entry's text, with its ensemble label: its URI is the item's data)
	QString text = combo_uri->currentText().trimmed();
	int history_index = combo_uri->findText(text);
	if(history_index > 0 && combo_uri->itemData(history_index).isValid())
		text = combo_uri->itemData(history_index).toString();
	std::string uri = text.toStdString();

	auto fail = [this](const QString& message) {
		QMessageBox::critical(this, "Connection error", message);
		btn_connect->blockSignals(true);
		btn_connect->setChecked(false);
		btn_connect->blockSignals(false);
	};

	// no source given: the last one (the network history's first entry - files aren't kept there)
	if(uri.empty()) {
		std::vector<std::string> history = LoadNetworkHistory();
		if(history.empty()) {
			fail("No source given, and none used before - enter an EDI URI (e.g. tcp://host:port) or open a file.");
			return;
		}
		uri = history.front();
		combo_uri->lineEdit()->setText(QString::fromStdString(uri));
	}

	static const std::string PREFIX_FILE = "file://";
	if(uri.compare(0, PREFIX_FILE.size(), PREFIX_FILE) == 0) {
		std::string path = StringTools::FilePathFromArg(uri);

		// no way to pick a format in this box - infer it from the extension (defaulting to ETI)
		std::string lower_path = path;
		std::transform(lower_path.begin(), lower_path.end(), lower_path.begin(), ::tolower);
		bool is_edi = lower_path.size() >= 4 && lower_path.compare(lower_path.size() - 4, 4, ".edi") == 0;

		StopEnsembleSource();
		EnsureEnsemblePlayer(is_edi ? EnsembleSource::FORMAT_EDI : EnsembleSource::FORMAT_ETI);
		if(is_edi)
			ShowEnsembleWaitingMessage(true);

		ensemble_player->SetIgnoreTimestamps(true);	// a file: fixed 24 ms pace (see EDIPlayer)
		if(is_edi)
			StartSource(new EDISource(path, this), QString::fromStdString(uri));
		else
			StartSource(new ETISource(path, this), QString::fromStdString(uri));

		combo_uri->setEnabled(false);
		btn_connect->setText("Disconnect");
		return;
	}

	static const std::string PREFIX_TCP = "tcp://";
	static const std::string PREFIX_UDP = "udp://";

	bool is_tcp;
	std::string rest;
	if(uri.compare(0, PREFIX_TCP.size(), PREFIX_TCP) == 0) {
		is_tcp = true;
		rest = uri.substr(PREFIX_TCP.size());
	} else if(uri.compare(0, PREFIX_UDP.size(), PREFIX_UDP) == 0) {
		is_tcp = false;
		rest = uri.substr(PREFIX_UDP.size());
	} else {
		fail("Unsupported URI - use tcp://host:port, udp://host:port or file:///path");
		return;
	}

	size_t colon_pos = rest.find_last_of(':');
	std::string host = colon_pos == std::string::npos ? "" : rest.substr(0, colon_pos);
	std::string port_str = colon_pos == std::string::npos ? "" : rest.substr(colon_pos + 1);

	int port = -1;
	if(!port_str.empty()) {
		try {
			size_t idx;
			port = std::stoi(port_str, &idx);
			if(idx != port_str.size())
				port = -1;
		} catch(const std::exception&) {
			port = -1;
		}
	}
	if(port <= 0 || port > 65535) {
		fail("Invalid or missing port in URI '" + QString::fromStdString(uri) + "'");
		return;
	}
	if(is_tcp && host.empty()) {
		fail("tcp:// requires a host");
		return;
	}

	// take over from whatever was running before (e.g. the initial command line source)
	StopEnsembleSource();
	EnsureEnsemblePlayer(EnsembleSource::FORMAT_EDI);
	sync_wait_pending = true;	// with the first frame (see EnsembleProcessFrame)

	ensemble_player->SetIgnoreTimestamps(false);
	history_pending_uri = uri;	// see EnsembleProcessFrame
	if(is_tcp)
		StartSource(new EDITCPSource(host, port, this), QString::fromStdString(uri));
	else
		StartSource(new EDIUDPSource(host, port, this), QString::fromStdString(uri));

	combo_uri->setEnabled(false);
	btn_connect->setText("Disconnect");
}


// --- recording, audio -----------------------------------------------------------------
QString EDIScopeQt::RecordingStartString(time_t start) {
	struct tm* start_tm = localtime(&start);
	char start_string[22] = "";
	if(start_tm)
		strftime(start_string, sizeof(start_string), "%F - %H-%M-%S", start_tm);
	else
		perror("EDIScopeQt: error while getting local time");
	return QString(start_string);
}

std::string EDIScopeQt::CleanFileName(std::string name) {
	// escape the forbidden '/' character
	std::replace(name.begin(), name.end(), '/', '_');
#ifdef _WIN32
	// and the other characters Windows forbids in a file name
	for(char c : std::string("\\:*?\"<>|"))
		std::replace(name.begin(), name.end(), c, '_');
#endif
	return name;
}

void EDIScopeQt::StartServiceRecording() {
	LISTED_SERVICE service;
	if(recording != REC_NONE || !GetSelectedService(service))
		return;

	// start timestamp: the prebuffer's, if available
	time_t start;
	{
		std::lock_guard<std::mutex> lock(rec_mutex);
		start = !rec_prebuffer.empty() ? rec_prebuffer.front().ts : time(nullptr);
	}

	std::string label = FICDecoder::ConvertLabelToUTF8(service.label, nullptr);
	std::string extension = ensemble_player->GetUntouchedStreamFileExtension();
	std::string new_rec_filename = options.recordings_path + "/" + RecordingStartString(start).toStdString() + " - " + CleanFileName(label) + "." + extension;
#ifdef _WIN32
	FILE* new_rec_file = FileTools::OpenUTF8(new_rec_filename, "wb");
#else
	FILE* new_rec_file = fopen(new_rec_filename.c_str(), "wb");
#endif
	if(!new_rec_file) {
		int fopen_errno = errno;	// save before overwrite
		QMessageBox::critical(this, "EDIScope", "Could not start recording into\n" + QString::fromStdString(new_rec_filename) + "\n\n" + QString(strerror(fopen_errno)));
		return;
	}

	// no service switch while recording a service
	services_view->setEnabled(false);
	cu_bar->setEnabled(false);

	fprintf(stderr, "EDIScopeQt: service recording started into '%s'\n", new_rec_filename.c_str());

	{
		std::lock_guard<std::mutex> lock(rec_mutex);

		rec_file = new_rec_file;
		rec_filename = new_rec_filename;

		// write prebuffer
		for(const EDIScopeQtRecSample& s : rec_prebuffer)
			if(fwrite(&s.data[0], s.data.size(), 1, rec_file) != 1)
				perror("EDIScopeQt: error while writing untouched stream prebuffer to file");
		rec_duration_ms = rec_prebuffer_filled_ms;

		// clear prebuffer
		rec_prebuffer.clear();
		rec_prebuffer_filled_ms = 0;
	}

	if(options.rec_prebuffer_size_s == 0)
		ensemble_player->AddUntouchedStreamConsumer(this);

	recording = REC_SERVICE;
	recording_start = start;
	recording_type = "Service \"" + QString::fromStdString(label) + "\" (SId " + QString::fromStdString(StringTools::SidToHex(service.sid)) +
			"), untouched audio stream (." + QString::fromStdString(extension) + ")";
	UpdateRecordingUI();
}

void EDIScopeQt::StartEnsembleRecording(bool as_eti) {
	if(recording != REC_NONE || !ensemble_source)
		return;

	bool source_edi = options.source_format == EnsembleSource::FORMAT_EDI;
	if(!as_eti && !source_edi)
		return;	// an ETI source can't be recorded as EDI

	time_t start = time(nullptr);
	std::string label = ensemble.IsNone() ? "ensemble" : FICDecoder::ConvertLabelToUTF8(ensemble.label, nullptr);
	std::string new_filename = options.recordings_path + "/" + RecordingStartString(start).toStdString() + " - " + CleanFileName(label) + (as_eti ? ".eti" : ".edi");
#ifdef _WIN32
	FILE* new_file = FileTools::OpenUTF8(new_filename, "wb");
#else
	FILE* new_file = fopen(new_filename.c_str(), "wb");
#endif
	if(!new_file) {
		int fopen_errno = errno;	// save before overwrite
		QMessageBox::critical(this, "EDIScope", "Could not start recording into\n" + QString::fromStdString(new_filename) + "\n\n" + QString(strerror(fopen_errno)));
		return;
	}

	fprintf(stderr, "EDIScopeQt: ensemble recording started into '%s'\n", new_filename.c_str());

	{
		std::lock_guard<std::mutex> lock(mux_rec_mutex);
		mux_rec_file = new_file;
		mux_rec_frames = 0;
		mux_rec_convert_to_eti = as_eti && source_edi;
		mux_rec_convert_errors = 0;
	}
	mux_rec_filename = new_filename;

	recording = REC_ENSEMBLE;
	recording_start = start;
	if(!as_eti)
		recording_type = "Full ensemble, EDI (AF packets as received, .edi)";
	else if(source_edi)
		recording_type = "Full ensemble, ETI-NI converted from EDI (.eti) - EDIScope can play it back";
	else
		recording_type = "Full ensemble, ETI-NI (frames as received, .eti) - EDIScope can play it back";
	UpdateRecordingUI();
}

void EDIScopeQt::StopRecording() {
	if(recording == REC_NONE)
		return;

	std::string filename;
	long int duration_ms = 0;

	if(recording == REC_SERVICE) {
		std::lock_guard<std::mutex> lock(rec_mutex);
		if(options.rec_prebuffer_size_s == 0)
			ensemble_player->RemoveUntouchedStreamConsumer(this);
		if(rec_file) {
			fclose(rec_file);
			rec_file = nullptr;
		}
		filename = rec_filename;
		duration_ms = rec_duration_ms;

		// service switch possible again
		services_view->setEnabled(true);
		cu_bar->setEnabled(true);
	} else {
		std::lock_guard<std::mutex> lock(mux_rec_mutex);
		if(mux_rec_file) {
			fclose(mux_rec_file);
			mux_rec_file = nullptr;
		}
		filename = mux_rec_filename;
		duration_ms = (long int) mux_rec_frames * 24;	// an ETI/EDI frame is 24 ms
		// only for this (ensemble) recording - the counter is reset when the next one starts
		if(mux_rec_convert_errors)
			recording_type += QString(" - %1 EDI packet(s) could not be converted").arg(mux_rec_convert_errors);
	}
	fprintf(stderr, "EDIScopeQt: recording stopped\n");

	recording = REC_NONE;
	UpdateRecordingUI();
	{
		std::lock_guard<std::mutex> lock(rec_mutex);
		UpdateRecStatus(true);
	}

	ShowRecordingSummary(QString::fromStdString(filename), duration_ms);
}

void EDIScopeQt::ShowRecordingSummary(const QString& filename, long int duration_ms) {
	QFileInfo info(filename);
	QString rows;
	auto add_row = [&](const QString& name, const QString& value) {
		rows += "<tr><td style=\"color: " + EDIScopeQtTheme::text_muted.name() + "; padding-right: 14px;\">" + name + "</td><td>" + value + "</td></tr>";
	};
	add_row("File", info.fileName().toHtmlEscaped());
	add_row("Folder", info.absolutePath().toHtmlEscaped());
	add_row("Type", recording_type.toHtmlEscaped());
	add_row("Started", RecordingStartString(recording_start).replace(" - ", " ").replace(QRegularExpression("(\\d\\d)-(\\d\\d)-(\\d\\d)$"), "\\1:\\2:\\3"));
	add_row("Duration", QString::fromStdString(StringTools::MsToTimecode(duration_ms)));
	add_row("Size", QString::fromStdString(StringTools::FormatByteSize(info.exists() ? (size_t) info.size() : 0)));

	QMessageBox box(this);
	box.setWindowTitle("Recording finished");
	box.setIcon(QMessageBox::Information);
	box.setTextFormat(Qt::RichText);
	box.setText("<b>Recording finished</b><br><br><table>" + rows + "</table>");
	box.setTextInteractionFlags(Qt::TextSelectableByMouse);
	QPushButton *open_folder = box.addButton("Open folder", QMessageBox::ActionRole);
	box.addButton(QMessageBox::Close);
	box.exec();
	if(box.clickedButton() == open_folder)
		QDesktopServices::openUrl(QUrl::fromLocalFile(info.absolutePath()));
}

void EDIScopeQt::UpdateRecordingUI() {
	LISTED_SERVICE service;
	bool idle = recording == REC_NONE;
	action_record_service->setEnabled(idle && GetSelectedService(service));
	action_record_edi->setEnabled(idle && ensemble_source != nullptr && options.source_format == EnsembleSource::FORMAT_EDI);
	action_record_eti->setEnabled(idle && ensemble_source != nullptr);
	action_stop_recording->setEnabled(!idle);

	// the toolbar button only stops a recording - shown while one is in progress
	btn_record->setVisible(!idle);
	if(!idle)
		btn_record->setToolTip("Stop recording\n" + recording_type + "\n" + QString::fromStdString(recording == REC_SERVICE ? rec_filename : mux_rec_filename));

	if(recording == REC_ENSEMBLE)
		UpdateEnsembleRecordingStatus();
	UpdateStopButton();
}

void EDIScopeQt::UpdateStopButton() {
	// a service played - unless it is being recorded (it can't be switched away from meanwhile)
	LISTED_SERVICE service;
	btn_stop->setEnabled(GetSelectedService(service) && service.is_audio && recording != REC_SERVICE);
}

void EDIScopeQt::UpdateEnsembleRecordingStatus() {
	if(recording != REC_ENSEMBLE)
		return;
	label_record->setText(QString::fromStdString(StringTools::MsToTimecode((long int) mux_rec_frames * 24)));
	EDIScopeQtTheme::SetRole(label_record, "error");
	label_record->setToolTip("File name: \"" + QString::fromStdString(mux_rec_filename) + "\"");
}

void EDIScopeQt::ShowSettings() {
	QDialog dialog(this);
	dialog.setWindowTitle("Settings");
	dialog.setMinimumWidth(520);
	QVBoxLayout *dialog_layout = new QVBoxLayout(&dialog);
	QTabWidget *tabs = new QTabWidget(&dialog);
	dialog_layout->addWidget(tabs);
	// a tab: its settings from the top, one under the other
	auto add_tab = [tabs](const QString& title) {
		QWidget *page = new QWidget(tabs);
		QVBoxLayout *page_layout = new QVBoxLayout(page);
		page_layout->setSpacing(12);
		tabs->addTab(page, title);
		return page_layout;
	};

	// --- General
	QVBoxLayout *layout = add_tab("General");

	// theme
	QLabel *theme_title = new QLabel("Theme", &dialog);
	theme_title->setStyleSheet("font-weight: 600;");
	layout->addWidget(theme_title);
	QComboBox *theme_combo = new QComboBox(&dialog);
	theme_combo->addItem("System (follows the desktop)", EDIScopeQtTheme::ThemeName(EDIScopeQtTheme::Theme::SYSTEM));
	theme_combo->addItem("Dark", EDIScopeQtTheme::ThemeName(EDIScopeQtTheme::Theme::DARK));
	theme_combo->addItem("Light", EDIScopeQtTheme::ThemeName(EDIScopeQtTheme::Theme::LIGHT));
	theme_combo->setCurrentIndex(theme_combo->findData(EDIScopeQtTheme::ThemeName(EDIScopeQtTheme::Current())));
	theme_combo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
	QHBoxLayout *theme_layout = new QHBoxLayout();
	theme_layout->addWidget(theme_combo);
	theme_layout->addStretch(1);
	layout->addLayout(theme_layout);

	// everything in one window
	QCheckBox *one_window_check = new QCheckBox("Everything in one window", &dialog);
	one_window_check->setChecked(one_window);
	layout->addWidget(one_window_check);
	QLabel *one_window_note = new QLabel("The tools open inside the main window, one at a time, picked from a bar of icons on its left.", &dialog);
	one_window_note->setWordWrap(true);
	EDIScopeQtTheme::SetRole(one_window_note, "muted");
	layout->addWidget(one_window_note);

	// new version check
	QCheckBox *update_check = new QCheckBox("Check for a new version at startup", &dialog);
	update_check->setChecked(QSettings().value("update/check", true).toBool());
	layout->addWidget(update_check);
	layout->addStretch(1);

	// --- Toolbar
	layout = add_tab("Toolbar");

	// toolbar shortcuts
	QLabel *shortcuts_title = new QLabel("Toolbar shortcuts (3 at most)", &dialog);
	shortcuts_title->setStyleSheet("font-weight: 600;");
	layout->addWidget(shortcuts_title);
	QStringList current = ToolbarShortcuts();
	std::vector<std::pair<QString, QCheckBox*>> boxes;
	for(const std::pair<const char*, const char*>& tool : std::vector<std::pair<const char*, const char*>>{
			{"links", "Links"}, {"rdns", "RadioDNS"}, {"spi", "SPI / EPG"}, {"ann", "Announcements"}, {"mnsc", "MNSC"}, {"fig", "FIG Analysis"}, {"stations", "Stations"}}) {
		QCheckBox *box = new QCheckBox(tool.second, &dialog);
		box->setChecked(current.contains(tool.first));
		layout->addWidget(box);
		boxes.emplace_back(tool.first, box);
	}
	QLabel *shortcuts_note = new QLabel("None in the one-window mode (General tab): the bar on the left has every tool.", &dialog);
	shortcuts_note->setWordWrap(true);
	EDIScopeQtTheme::SetRole(shortcuts_note, "muted");
	layout->addWidget(shortcuts_note);
	auto enforce_max = [boxes, one_window_check, shortcuts_note]() {
		int checked = 0;
		for(const auto& b : boxes)
			checked += b.second->isChecked();
		for(const auto& b : boxes)
			b.second->setEnabled(!one_window_check->isChecked() && (b.second->isChecked() || checked < 3));
		shortcuts_note->setVisible(one_window_check->isChecked());
	};
	for(const auto& b : boxes)
		connect(b.second, &QCheckBox::toggled, &dialog, enforce_max);
	connect(one_window_check, &QCheckBox::toggled, &dialog, enforce_max);
	enforce_max();
	layout->addStretch(1);

	// --- Saving
	layout = add_tab("Saving");

	// recordings folder
	QLabel *folder_title = new QLabel("Recordings folder", &dialog);
	folder_title->setStyleSheet("font-weight: 600;");
	layout->addWidget(folder_title);
	QHBoxLayout *folder_layout = new QHBoxLayout();
	QLineEdit *folder_edit = new QLineEdit(QString::fromStdString(options.recordings_path), &dialog);
	folder_edit->setFont(EDIScopeQtTheme::MonoFont());
	QPushButton *browse = new QPushButton("Browse...", &dialog);
	connect(browse, &QPushButton::clicked, &dialog, [&dialog, folder_edit]() {
		QString folder = QFileDialog::getExistingDirectory(&dialog, "Recordings folder", folder_edit->text());
		if(!folder.isEmpty())
			folder_edit->setText(folder);
	});
	folder_layout->addWidget(folder_edit, 1);
	folder_layout->addWidget(browse);
	layout->addLayout(folder_layout);
	if(options.recordings_path_given) {
		QLabel *note = new QLabel("Given with -r on the command line for this run - a folder chosen here is saved for the next runs.", &dialog);
		note->setWordWrap(true);
		EDIScopeQtTheme::SetRole(note, "muted");
		layout->addWidget(note);
	}

	// saving of the images received
	EDIScopeQtImageArchive::SETTINGS images = image_archive.Settings();
	QLabel *images_title = new QLabel("Save received images", &dialog);
	images_title->setStyleSheet("font-weight: 600; margin-top: 6px;");
	layout->addWidget(images_title);
	QHBoxLayout *images_folder_layout = new QHBoxLayout();
	QLineEdit *images_folder_edit = new QLineEdit(images.path, &dialog);
	images_folder_edit->setFont(EDIScopeQtTheme::MonoFont());
	QPushButton *images_browse = new QPushButton("Browse...", &dialog);
	connect(images_browse, &QPushButton::clicked, &dialog, [&dialog, images_folder_edit]() {
		QString folder = QFileDialog::getExistingDirectory(&dialog, "Images folder", images_folder_edit->text());
		if(!folder.isEmpty())
			images_folder_edit->setText(folder);
	});
	images_folder_layout->addWidget(images_folder_edit, 1);
	images_folder_layout->addWidget(images_browse);
	layout->addLayout(images_folder_layout);
	QCheckBox *images_slideshow = new QCheckBox("Slideshow (the service played)", &dialog);
	QCheckBox *images_spi = new QCheckBox("SPI logos", &dialog);
	QCheckBox *images_rdns = new QCheckBox("RadioDNS logos", &dialog);
	images_slideshow->setChecked(images.slideshow);
	images_spi->setChecked(images.spi);
	images_rdns->setChecked(images.rdns);
	for(QCheckBox *box : {images_slideshow, images_spi, images_rdns})
		layout->addWidget(box);
	QLabel *images_note = new QLabel("Saved as <folder>/eid-<EId>/sid-<SId>/slideshow, spi or radioDNS. A slide is named after its "
			"reception time; a logo keeps its own name, and is saved again only if its content changes.", &dialog);
	images_note->setWordWrap(true);
	EDIScopeQtTheme::SetRole(images_note, "muted");
	layout->addWidget(images_note);
	layout->addStretch(1);

	// --- Watermark
	layout = add_tab("Watermark");

	QLabel *wm_title = new QLabel("Decoder program", &dialog);
	wm_title->setStyleSheet("font-weight: 600;");
	layout->addWidget(wm_title);
	QHBoxLayout *wm_layout = new QHBoxLayout();
	QLineEdit *wm_edit = new QLineEdit(watermark_decoder->Program(), &dialog);
	wm_edit->setFont(EDIScopeQtTheme::MonoFont());
	wm_edit->setPlaceholderText("none");
	wm_edit->setClearButtonEnabled(true);
	QPushButton *wm_browse = new QPushButton("Browse...", &dialog);
	connect(wm_browse, &QPushButton::clicked, &dialog, [&dialog, wm_edit]() {
		QString file = QFileDialog::getOpenFileName(&dialog, "Watermark decoder program", QFileInfo(wm_edit->text()).absolutePath());
		if(!file.isEmpty())
			wm_edit->setText(QDir::toNativeSeparators(file));
	});
	wm_layout->addWidget(wm_edit, 1);
	wm_layout->addWidget(wm_browse);
	layout->addLayout(wm_layout);
	// what is wrong with the file given, as it is typed
	QHBoxLayout *wm_check_layout = new QHBoxLayout();
	wm_check_layout->setSpacing(6);
	QLabel *wm_check_icon = new QLabel(&dialog);
	wm_check_icon->setFixedSize(16, 16);
	QLabel *wm_check = new QLabel(&dialog);
	wm_check->setWordWrap(true);
	wm_check_layout->addWidget(wm_check_icon, 0, Qt::AlignTop);
	wm_check_layout->addWidget(wm_check, 1);
	layout->addLayout(wm_check_layout);

	// The profile to look for, as the program offers them: a watermark is only found by the profile
	// it was made with, so one has to be chosen before anything is decoded. The list comes from the
	// program's own answer, so it is empty until a working program is given.
	layout->addSpacing(8);
	QLabel *wm_profile_title = new QLabel("Profile", &dialog);
	wm_profile_title->setStyleSheet("font-weight: 600;");
	layout->addWidget(wm_profile_title);
	QComboBox *wm_profile = new QComboBox(&dialog);
	wm_profile->setMinimumWidth(260);
	QHBoxLayout *wm_profile_layout = new QHBoxLayout();
	wm_profile_layout->addWidget(wm_profile);
	wm_profile_layout->addStretch(1);
	layout->addLayout(wm_profile_layout);

	using K = EDIScopeQtToolIcon::StateKind;
	// the profiles offered, keeping what was chosen if it is still among them
	auto fill_profiles = [wm_profile](const QList<WATERMARK_PROFILE>& profiles) {
		QString chosen = wm_profile->currentData().toString();
		QSignalBlocker blocker(wm_profile);
		wm_profile->clear();
		wm_profile->addItem(profiles.isEmpty() ? "—" : "Choose a profile", QString());
		for(const WATERMARK_PROFILE& profile : profiles)
			wm_profile->addItem(profile.Text(), profile.name);
		int index = chosen.isEmpty() ? 0 : wm_profile->findData(chosen);
		wm_profile->setCurrentIndex(index < 0 ? 0 : index);
		wm_profile->setEnabled(!profiles.isEmpty());
	};
	fill_profiles(watermark_decoder->OfferedProfiles());
	{	// what is set now, before anything is checked again
		int index = wm_profile->findData(watermark_decoder->Profile());
		if(index > 0)
			wm_profile->setCurrentIndex(index);
	}

	// checked as typed (a moment after the last key): the file, then whether it answers as a
	// decoder must (see EDIScopeQtWatermarkProbe) - the program set already: its own check's result
	auto show_check = [wm_check, wm_check_icon](K kind, const QString& text) {
		wm_check_icon->setPixmap(EDIScopeQtToolIcon::State(kind, 16));
		wm_check->setText(text);
		EDIScopeQtTheme::SetRole(wm_check, kind == K::FAULT ? "error" : kind == K::OK ? "ok" : "muted");
	};
	auto show_result = [show_check, fill_profiles, wm_profile](bool ok, const QString& text, const QList<WATERMARK_PROFILE>& profiles) {
		fill_profiles(ok ? profiles : QList<WATERMARK_PROFILE>());
		if(!ok)
			show_check(K::FAULT, text + ". Nothing about the watermark is shown.");
		else if(wm_profile->currentData().toString().isEmpty())
			show_check(K::WARNING, "Answers as expected: " + text
					+ ". Choose a profile below: until then nothing is decoded.");
		else
			show_check(K::OK, "Answers as expected: " + text);
	};
	EDIScopeQtWatermarkProbe *wm_probe = new EDIScopeQtWatermarkProbe(&dialog);
	QTimer *wm_probe_delay = new QTimer(&dialog);
	wm_probe_delay->setSingleShot(true);
	wm_probe_delay->setInterval(400);
	connect(wm_probe_delay, &QTimer::timeout, &dialog, [wm_edit, wm_probe]() {wm_probe->Start(wm_edit->text().trimmed());});
	auto check_wm = [this, wm_edit, wm_probe, wm_probe_delay, show_check, show_result, fill_profiles]() {
		wm_probe_delay->stop();
		wm_probe->Cancel();
		QString path = wm_edit->text().trimmed();
		QFileInfo info(path);
		if(path.isEmpty()) {
			fill_profiles({});
			show_check(K::OFF, "No decoder: nothing is started, and no watermark information is shown.");
		} else if(!info.exists())
			show_result(false, "This file doesn't exist", {});
		else if(!info.isFile() || !info.isExecutable())
			show_result(false, "This file isn't a program (not executable)", {});
		else if(path == watermark_decoder->Program() && !watermark_decoder->IsChecking() && !watermark_decoder->CheckText().isEmpty())
			show_result(watermark_decoder->IsEnabled(), watermark_decoder->CheckText(), watermark_decoder->OfferedProfiles());
		else {
			fill_profiles({});
			show_check(K::OFF, "Checking...");
			if(path != watermark_decoder->Program())
				wm_probe_delay->start();
			// else: the program set, its check still running - its result comes (Changed)
		}
	};
	connect(wm_probe, &EDIScopeQtWatermarkProbe::Finished, &dialog,
			[wm_edit, wm_probe_delay, show_result](bool ok, const QString& text, const QList<WATERMARK_PROFILE>& profiles) {
		if(!wm_probe_delay->isActive())	// not for a path typed since
			show_result(ok, text, profiles);
	});
	connect(watermark_decoder, &EDIScopeQtWatermarkDecoder::Changed, &dialog, [this, wm_edit, check_wm]() {
		if(wm_edit->text().trimmed() == watermark_decoder->Program() && !watermark_decoder->IsChecking())
			check_wm();
	});
	connect(wm_edit, &QLineEdit::textChanged, &dialog, check_wm);
	// choosing one clears the "choose a profile" warning right away
	connect(wm_profile, QOverload<int>::of(&QComboBox::currentIndexChanged), &dialog, [wm_edit, check_wm]() {
		if(!wm_edit->text().trimmed().isEmpty())
			check_wm();
	});
	check_wm();
	QLabel *wm_note = new QLabel("An external program, not part of EDIScope, that decodes the audio watermark (audience measurement) "
			"of the service played: EDIScope feeds it the audio and shows what it finds in the status bar - a click there opens "
			"the Watermark window, with every detail. It looks for one profile at a time, so the right one has to be chosen: "
			"trying them in turn would cost as much per profile as finding the right one.", &dialog);
	wm_note->setWordWrap(true);
	EDIScopeQtTheme::SetRole(wm_note, "muted");
	layout->addWidget(wm_note);
	layout->addStretch(1);

	QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
	connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	dialog_layout->addWidget(buttons);

	if(dialog.exec() != QDialog::Accepted)
		return;

	QSettings settings;
	QString folder = folder_edit->text().trimmed();
	if(!folder.isEmpty() && folder.toStdString() != options.recordings_path) {
		options.recordings_path = folder.toStdString();
		settings.setValue("recordings/path", folder);
	}

	settings.setValue("update/check", update_check->isChecked());

	QString wm_program = wm_edit->text().trimmed();
	QString wm_profile_name = wm_profile->currentData().toString();
	settings.setValue("watermark/decoder", wm_program);
	settings.setValue("watermark/profile", wm_profile_name);

	images.path = images_folder_edit->text().trimmed();
	images.slideshow = images_slideshow->isChecked();
	images.spi = images_spi->isChecked();
	images.rdns = images_rdns->isChecked();
	EDIScopeQtImageArchive::Save(images);
	image_archive.SetSettings(images);
	// the logos already received, saved right away (slides: from the next one on)
	ArchiveSPILogos();
	for(const std::pair<const std::pair<int,int>, RDNS_RESULT>& kv : rdns_results) {
		std::map<std::pair<int,int>,std::pair<int,int>>::const_iterator params = rdns_tested_params.find(kv.first);
		if(params != rdns_tested_params.end())
			ArchiveRDNSLogos(params->second.second, kv.first.first, kv.second);
	}

	QStringList shortcuts;
	for(const auto& b : boxes)
		if(b.second->isChecked())
			shortcuts << b.first;
	settings.setValue("toolbar/shortcuts", shortcuts);
	ApplyToolbarShortcuts();
	ApplyWatermarkProgram(wm_program, wm_profile_name);

	settings.setValue("appearance/one_window", one_window_check->isChecked());
	if(one_window_check->isChecked() != one_window)
		SetOneWindow(one_window_check->isChecked());

	EDIScopeQtTheme::Theme theme = EDIScopeQtTheme::ThemeFromName(theme_combo->currentData().toString());
	settings.setValue("appearance/theme", EDIScopeQtTheme::ThemeName(theme));
	if(theme != EDIScopeQtTheme::Current())
		ApplyTheme(theme);
}

void EDIScopeQt::ApplyTheme(EDIScopeQtTheme::Theme theme) {
	EDIScopeQtTheme::Apply(*qApp, theme);

	// what isn't coloured by the style sheet itself, nor read from the theme when painted:
	// texts and table cells given a colour when they were filled
	services_model->RefreshAll();
	UpdateConnectionStatus();
	UpdateEnsembleDisplay();
	LISTED_SERVICE service;
	GetSelectedService(service);
	UpdateAnnouncementSupport(service);
	dl_plus->Refresh();
	rdns_window->ApplyTheme();
	fig_window->ApplyTheme();
	ann_window->ApplyTheme();
	mnsc_window->ApplyTheme();
	wm_window->ApplyTheme();
	UpdateWatermarkIndicator();
	stations_window->ApplyTheme();
	UpdateSideBarIcons();
}

QStringList EDIScopeQt::ToolbarShortcuts() {
	QSettings settings;
	if(!settings.contains("toolbar/shortcuts"))
		return {"links", "rdns", "spi"};
	return settings.value("toolbar/shortcuts").toStringList().mid(0, 3);
}

void EDIScopeQt::ApplyToolbarShortcuts() {
	// none in the one-window mode: the bar on the left has every tool
	QStringList shortcuts = one_window ? QStringList() : ToolbarShortcuts();
	bool any = false;
	for(const std::pair<const QString, QAction*>& kv : shortcut_actions) {
		kv.second->setVisible(shortcuts.contains(kv.first));
		any |= shortcuts.contains(kv.first);
	}
	shortcuts_separator->setVisible(any);
}


// --- everything in one window -----------------------------------------------------------------
void EDIScopeQt::InitSideBar() {
	side_bar = new QToolBar("Tools", this);
	side_bar->setObjectName("sideBar");
	// its own margins (style sheet): a tool bar reads them when built - not again when polished
	side_bar->ensurePolished();
	QEvent style_change(QEvent::StyleChange);
	QCoreApplication::sendEvent(side_bar, &style_change);
	side_bar->setMovable(false);
	side_bar->setFloatable(false);
	side_bar->setContextMenuPolicy(Qt::PreventContextMenu);
	side_bar->setOrientation(Qt::Vertical);
	side_bar->setIconSize(QSize(24, 24));
	side_bar->setToolButtonStyle(Qt::ToolButtonIconOnly);
	addToolBar(Qt::LeftToolBarArea, side_bar);

	// the icon alone - its name (and what it shows) in its tooltip
	using Kind = EDIScopeQtToolIcon::Kind;
	auto tooltip = [](const QString& name, const QString& details) {return name + (details.isEmpty() ? QString() : "\n" + details);};
	side_entries = {
		{nullptr, nullptr, nullptr, Kind::HOME},
		{nullptr, stations_window, btn_stations, Kind::STATIONS},
		{nullptr, spi_window, btn_spi, Kind::SPI},
		{nullptr, rdns_window, btn_rdns, Kind::RDNS},
		{nullptr, links_window, btn_links, Kind::LINKS},
		{nullptr, ann_window, btn_ann, Kind::ANNOUNCEMENTS},
		{nullptr, mnsc_window, btn_mnsc, Kind::MNSC},
		{nullptr, fig_window, btn_fig, Kind::FIG},
	};
	QActionGroup *group = new QActionGroup(side_bar);
	group->setExclusive(true);
	for(SIDE_ENTRY& entry : side_entries) {
		entry.action = side_bar->addAction(QString());
		entry.action->setCheckable(true);
		group->addAction(entry.action);
		if(!entry.window)
			entry.action->setToolTip(tooltip("Home", "The services, Dynamic Label, audio and slideshow"));
		else
			entry.action->setToolTip(tooltip(entry.button->text(), entry.button->toolTip()));

		EDIScopeQtToolWindow *window = entry.window;
		QPushButton *button = entry.button;
		connect(entry.action, &QAction::triggered, this, [this, window, button]() {
			if(!window) {
				// the tool shown closed: back to the main view
				if(EDIScopeQtToolWindow *shown = qobject_cast<EDIScopeQtToolWindow*>(pages->currentWidget()))
					shown->Dismiss();
			} else {
				button->setChecked(true);	// as from the Tools menu
			}
			UpdateSideBar();	// e.g. the page already shown clicked again: still checked
		});
	}
	UpdateSideBarIcons();
	UpdateSideBar();
}

void EDIScopeQt::UpdateSideBarIcons() {
	for(const SIDE_ENTRY& entry : side_entries)
		entry.action->setIcon(EDIScopeQtToolIcon::Make(entry.icon, side_bar->iconSize().width(), EDIScopeQtTheme::text_secondary, EDIScopeQtTheme::accent));
}

void EDIScopeQt::UpdateSideBar() {
	for(const SIDE_ENTRY& entry : side_entries)
		entry.action->setChecked(entry.window ? pages->currentWidget() == entry.window : pages->currentIndex() == 0);
}

void EDIScopeQt::SetOneWindow(bool enabled) {
	one_window = enabled;

	// the tools open are closed first: one at most is shown in this mode - and the other way
	// round, a page would come back as a window at an odd place
	for(const SIDE_ENTRY& entry : side_entries)
		if(entry.window && (entry.window->isVisible() || (entry.button && entry.button->isChecked())))
			entry.window->Dismiss();
	// the pages without an icon of their own (opened from the margin / watermark indicator, the Dynamic Label title)
	for(EDIScopeQtToolWindow *window : {static_cast<EDIScopeQtToolWindow*>(margin_window), static_cast<EDIScopeQtToolWindow*>(wm_window),
			static_cast<EDIScopeQtToolWindow*>(pad_window)})
		if(window->isVisible())
			window->Dismiss();

	for(const SIDE_ENTRY& entry : side_entries)
		if(entry.window)
			entry.window->SetEmbedded(enabled ? pages : nullptr);
	margin_window->SetEmbedded(enabled ? pages : nullptr);
	wm_window->SetEmbedded(enabled ? pages : nullptr);
	pad_window->SetEmbedded(enabled ? pages : nullptr);
	pages->setCurrentIndex(0);

	side_bar->setVisible(enabled);
	ApplyToolbarShortcuts();
	UpdateSideBar();
}

void EDIScopeQt::ShowToolWindow(EDIScopeQtToolWindow *window) {
	if(!window->IsEmbedded()) {
		window->AlignToParent();
		window->show();
		window->raise();
		return;
	}

	// one page at a time: the tool shown before is closed (its button un-toggled)
	EDIScopeQtToolWindow *previous = qobject_cast<EDIScopeQtToolWindow*>(pages->currentWidget());
	pages->setCurrentWidget(window);
	if(previous && previous != window)
		previous->Dismiss();
	UpdateSideBar();
}

void EDIScopeQt::HideToolWindow(EDIScopeQtToolWindow *window) {
	if(window->IsEmbedded() && pages->currentWidget() == window)
		pages->setCurrentIndex(0);
	window->hide();
	UpdateSideBar();
}


// --- FIG analysis window -----------------------------------------------------------------
void EDIScopeQt::OnFIGToggled(bool checked) {
	if(!checked) {
		HideToolWindow(fig_window);
		return;
	}
	if(!fig_analysis_running)
		StartFIGAnalysis();
	ShowToolWindow(fig_window);
}

// --- announcements window -----------------------------------------------------------------
void EDIScopeQt::OnAnnouncementsToggled(bool checked) {
	if(!checked) {
		HideToolWindow(ann_window);
		return;
	}
	ShowToolWindow(ann_window);
}

// --- ensemble information -----------------------------------------------------------------
QString EDIScopeQt::EnsembleInfoText(QString *ensemble_label) {
	QString text;
	auto section = [&text](const QString& title) {
		text += (text.isEmpty() ? "" : "\n") + title + "\n";
	};
	auto row = [&text](const QString& name, const QString& value) {
		text += QString("  %1 %2\n").arg(name, -22).arg(value);
	};
	auto yes_no = [](bool value) {return QString(value ? "yes" : "no");};

	// --- ensemble ---
	std::string charset_name;
	std::string label = FICDecoder::ConvertLabelToUTF8(ensemble.label, &charset_name);
	if(ensemble_label)
		*ensemble_label = QString::fromStdString(label);
	section("Ensemble");
	row("Label", QString::fromStdString(label));
	row("Short label", QString::fromStdString(FICDecoder::ShortLabelUTF8(ensemble.label)));
	row("Label charset", QString::fromStdString(charset_name));
	row("EId", QString::fromStdString(StringTools::IntToHex(ensemble.eid, 4).substr(2)));
	if(ensemble.ecc != FIC_ENSEMBLE::ecc_none) {
		const char *country = LookupECCCountry(ensemble.ecc, ensemble.eid >> 12);
		row("ECC", QString::fromStdString(StringTools::IntToHex(ensemble.ecc, 2).substr(2)) + (country ? " (" + QString(country) + ")" : QString()));
	}
	row("Alarm flag (Al)", yes_no(ensemble.al_flag));
	if(ensemble.lto != FIC_ENSEMBLE::lto_none)
		row("LTO", QString::fromStdString(FICDecoder::ConvertLTOToString(ensemble.lto)));
	if(ensemble.inter_table_id != FIC_ENSEMBLE::inter_table_id_none)
		row("International table", QString::fromStdString(StringTools::IntToHex(ensemble.inter_table_id, 2) + " (" + FICDecoder::ConvertInterTableIDToString(ensemble.inter_table_id) + ")"));
	if(!status_datetime->text().isEmpty())
		row("Date/time (local)", QString(status_datetime->text()).remove(QRegularExpression("^Date/time: ")));

	// --- source ---
	section("Source");
	if(!source_uri.isEmpty())
		row("URI", source_uri);
	if(edi_timing_valid) {
		row("EDI margin", QString::number((int) std::lround(last_edi_timing.margin_delay_ms)) + " ms");
		row("TIST@FCT0", QString::number((int) std::lround(last_edi_timing.tist_at_fct0_ms)) + " ms");
	}
	row("FIB CRC errors", QString::number(discarded_fibs.load()));

	// --- multiplex ---
	size_t audio_services = 0, data_rows = 0;
	for(const LISTED_SERVICE& service : services_model->Services())
		(service.is_audio ? audio_services : data_rows)++;
	size_t used = cu_bar->UsedCUs();
	section("Multiplex");
	row("Sub-channels", QString::number(known_subchannels.size()));
	row("Audio services", QString::number(audio_services));
	row("Data sub-channels", QString::number(data_rows));
	row("CUs", QString("%1 / %2 used, %3 free").arg(used).arg(EDIScopeQtCUBar::total_cus).arg(used < EDIScopeQtCUBar::total_cus ? EDIScopeQtCUBar::total_cus - used : 0));
	// the services designated as of public prominence (PP flag of FIG 0/2, EN 300 401 V2.2.1)
	QStringList prominent;
	for(const LISTED_SERVICE& service : services_model->Services())
		if(service.public_prominence && service.IsPrimary())
			prominent << QString::fromStdString(StringTools::SidToHex(service.sid) + " " + FICDecoder::ConvertLabelToUTF8(service.label, nullptr));
	row("Public prominence (PP)", prominent.isEmpty() ? QString("none") : prominent.join(", "));

	// --- sub-channels, with the services they carry ---
	section("Sub-channels");
	text += QString("  %1 %2 %3 %4 %5 %6 %7 %8 %9\n").arg("SubChId", -8).arg("CUs", -14).arg("Protection", -11).arg("Bit rate", -12)
			.arg("SId", -9).arg("Label", -18).arg("Short label", -12).arg("Language", -12).arg("PTY");
	for(const std::pair<const int, FIC_SUBCHANNEL>& kv : known_subchannels) {
		std::vector<const LISTED_SERVICE*> carried;
		for(const LISTED_SERVICE& service : services_model->Services())
			if(service.subchid == kv.first)
				carried.push_back(&service);
		const FIC_SUBCHANNEL& sc = kv.second;
		QString cus = sc.pl.empty() ? QString() : QString("%1-%2 (%3)").arg(sc.start).arg(sc.start + sc.size - 1).arg(sc.size);
		QString bitrate = sc.pl.empty() ? QString() : QString::number(sc.bitrate) + " kBit/s";
		if(carried.empty())
			carried.push_back(nullptr);
		bool first = true;
		for(const LISTED_SERVICE *service : carried) {
			auto cell = [this, service](int column) {return service ? QString::fromStdString(ServiceDetailCellText(*service, column)) : QString();};
			text += QString("  %1 %2 %3 %4 %5 %6 %7 %8 %9\n")
					.arg(first ? QString::number(kv.first) : QString(), -8).arg(first ? cus : QString(), -14)
					.arg(first ? QString::fromStdString(sc.pl) : QString(), -11).arg(first ? bitrate : QString(), -12)
					.arg(cell(EDIScopeQtServicesModel::COL_SID), -9).arg(cell(EDIScopeQtServicesModel::COL_LABEL), -18)
					.arg(cell(EDIScopeQtServicesModel::COL_SHORT_LABEL), -12).arg(cell(EDIScopeQtServicesModel::COL_LANGUAGE), -12)
					.arg(cell(EDIScopeQtServicesModel::COL_PTY));
			first = false;
		}
	}

	return text;
}

void EDIScopeQt::ShowEnsembleInfo() {
	QString label;
	QString text = EnsembleInfoText(&label);

	// --- dialog: selectable text, "Copy all" ---
	QDialog dialog(this);
	dialog.setWindowTitle("Ensemble - " + label);
	dialog.resize(980, 620);
	QVBoxLayout *layout = new QVBoxLayout(&dialog);
	QPlainTextEdit *view = new QPlainTextEdit(text, &dialog);
	view->setReadOnly(true);
	view->setFont(EDIScopeQtTheme::MonoFont());
	view->setLineWrapMode(QPlainTextEdit::NoWrap);
	view->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
	layout->addWidget(view, 1);

	QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
	QPushButton *copy = buttons->addButton("Copy all", QDialogButtonBox::ActionRole);
	connect(copy, &QPushButton::clicked, &dialog, [view]() {QApplication::clipboard()->setText(view->toPlainText());});
	connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	layout->addWidget(buttons);

	// kept up to date (margin, FIB errors, date/time, sub-channels...) - but not while text is
	// selected, so that it can be copied; the scroll position is kept
	QTimer refresh_timer;
	connect(&refresh_timer, &QTimer::timeout, &dialog, [this, view]() {
		if(ensemble.IsNone() || view->textCursor().hasSelection())
			return;
		QString new_text = EnsembleInfoText();
		if(new_text == view->toPlainText())
			return;
		int v = view->verticalScrollBar()->value(), h = view->horizontalScrollBar()->value();
		view->setPlainText(new_text);
		view->verticalScrollBar()->setValue(v);
		view->horizontalScrollBar()->setValue(h);
	});
	refresh_timer.start(1000);
	EDIScopeQtTheme::CenterOnWindow(&dialog, this);
	dialog.exec();
}


// --- EDI margin graph -----------------------------------------------------------------
void EDIScopeQt::ShowMarginGraph() {
	ShowPageFrom(margin_window);
	if(!margin_window->IsEmbedded())
		margin_window->activateWindow();
	margin_refresh();
}

void EDIScopeQt::ShowPageFrom(EDIScopeQtToolWindow *window) {
	// already shown (e.g. the PAD of another service): back to where it was opened from still
	QWidget *previous = pages->currentWidget();
	if(window->IsEmbedded() && previous != window) {
		EDIScopeQtToolWindow *tool = qobject_cast<EDIScopeQtToolWindow*>(previous);
		window->SetBackPage(previous, tool ? tool->windowTitle() : QString("Home"));
	}
	ShowToolWindow(window);
}

void EDIScopeQt::GoBack(EDIScopeQtToolWindow *window) {
	QWidget *target = window->BackPage();
	EDIScopeQtToolWindow *tool = qobject_cast<EDIScopeQtToolWindow*>(target);
	if(!tool) {
		window->Dismiss();	// back to the main view
		return;
	}

	// a tool with its own button (closed when this page was opened): opened again as from the bar
	for(const SIDE_ENTRY& entry : side_entries) {
		if(entry.window == tool && entry.button && !entry.button->isChecked()) {
			entry.button->setChecked(true);
			return;
		}
	}
	ShowToolWindow(tool);	// another such page: keeps its own way back
}

void EDIScopeQt::ShowPADGraph() {
	ShowPageFrom(pad_window);
	if(!pad_window->IsEmbedded())
		pad_window->activateWindow();
}

void EDIScopeQt::SetPADService(const LISTED_SERVICE& service) {
	pad_window->SetService(service.IsNone() ? AUDIO_SERVICE::subchid_none : service.audio_service.subchid,
			QString::fromStdString(FICDecoder::ConvertLabelToUTF8(service.label, nullptr)),
			!service.subchannel.IsNone() && !service.subchannel.pl.empty() ? service.subchannel.bitrate : 0);
}

void EDIScopeQt::UpdatePADColumn() {
	std::map<int, PAD_RATES> rates;
	for(const LISTED_SERVICE& service : services_model->Services()) {
		PAD_RATES r;
		if(service.is_audio && !service.audio_service.IsNone() && !rates.count(service.audio_service.subchid) &&
				stations_monitor->GetPADRates(service.audio_service.subchid, r))
			rates[service.audio_service.subchid] = r;
	}
	if(rates.empty() && pad_rates.empty())
		return;
	pad_rates = rates;
	services_model->RefreshColumn(EDIScopeQtServicesModel::COL_PAD);
}

void EDIScopeQt::InitMarginWindow() {
	margin_window = new EDIScopeQtToolWindow(this);
	connect(margin_window, &EDIScopeQtToolWindow::Closed, this, [this]() {HideToolWindow(margin_window);});
	margin_window->setWindowTitle("EDI margin");
	margin_window->resize(1150, 520);
	QVBoxLayout *layout = new QVBoxLayout(margin_window);

	QLabel *stats = new QLabel(margin_window);
	stats->setFont(EDIScopeQtTheme::MonoFont());
	stats->setTextFormat(Qt::RichText);
	stats->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(stats);

	QLabel *note = new QLabel("How far ahead of its own timestamp each EDI frame arrives (negative: early, as it should be). From now "
			"(left) to 3 hours ago (right): every value over the last minute, then one average per minute up to 30 minutes ago, "
			"then one per 5 minutes - each with the band between the minimum and maximum of its period. Recorded since the source started.", margin_window);
	note->setWordWrap(true);
	EDIScopeQtTheme::SetRole(note, "muted");
	layout->addWidget(note);

	EDIScopeQtMarginGraph *graph = new EDIScopeQtMarginGraph(margin_window);
	layout->addWidget(graph, 1);

	QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Close, margin_window);
	connect(buttons, &QDialogButtonBox::rejected, margin_window, &EDIScopeQtToolWindow::Dismiss);
	layout->addWidget(buttons);
	margin_window->AddBackButton(layout);
	connect(margin_window, &EDIScopeQtToolWindow::BackRequested, this, [this]() {GoBack(margin_window);});

	// real time: refreshed twice a second, while shown
	margin_refresh = [this, graph, stats]() {
		if(!margin_window->isVisible())
			return;
		int64_t now = SteadyNowMs();
		graph->SetData(margin_history, now, edi_timing_valid, last_edi_timing.margin_delay_ms, last_edi_timing.tist_at_fct0_ms);

		// averages over the last 1 and 5 minutes, extremes over everything kept
		auto average = [this, now](int64_t span_ms, bool& found) {
			double sum = 0;
			size_t count = 0;
			for(const std::pair<int64_t, double>& sample : margin_history)
				if(now - sample.first <= span_ms) {
					sum += sample.second;
					count++;
				}
			found = count > 0;
			return found ? sum / count : 0;
		};
		auto ms = [](double v) {return QString::number((int) std::lround(v)) + " ms";};
		if(margin_history.empty()) {
			stats->setText("No EDI margin yet.");
			return;
		}
		double min_v = margin_history.front().second, max_v = min_v;
		for(const std::pair<int64_t, double>& sample : margin_history) {
			min_v = std::min(min_v, sample.second);
			max_v = std::max(max_v, sample.second);
		}
		bool found_1, found_5;
		double avg_1 = average(60 * 1000, found_1), avg_5 = average(5 * 60 * 1000, found_5);
		double kept_min = (now - margin_history.front().first) / 60000.0;
		stats->setText(QString("Now: <b>%1</b> &nbsp;·&nbsp; Average 1 min: %2 &nbsp;·&nbsp; 5 min: %3 &nbsp;·&nbsp; Min/max over %4: %5 / %6")
				.arg(edi_timing_valid ? ms(last_edi_timing.margin_delay_ms) : QString("—"))
				.arg(found_1 ? ms(avg_1) : QString("—")).arg(found_5 ? ms(avg_5) : QString("—"))
				.arg(kept_min < 60 ? QString("%1 min").arg((int) std::ceil(kept_min)) : QString("%1 h").arg(kept_min / 60, 0, 'f', 1))
				.arg(ms(min_v)).arg(ms(max_v)));
	};
	QTimer *refresh_timer = new QTimer(margin_window);
	connect(refresh_timer, &QTimer::timeout, margin_window, [this]() {margin_refresh();});
	refresh_timer->start(500);
}


// --- new version check -----------------------------------------------------------------
// the X.Y.Z at the start of a version ("2.0.5", "2.0.5-3-g1234567-dirty"), as a comparable list
static std::vector<int> VersionNumbers(const QString& version) {
	QRegularExpressionMatch match = QRegularExpression("^(\\d+)\\.(\\d+)\\.(\\d+)").match(version);
	if(!match.hasMatch())
		return {};
	return {match.captured(1).toInt(), match.captured(2).toInt(), match.captured(3).toInt()};
}

void EDIScopeQt::CheckForNewVersion() {
	// GitHub's latest release, on a short-lived detached thread (network I/O); the result comes
	// back through the application object, as for RadioDNS (the window may be gone by then)
	QPointer<EDIScopeQt> self(this);
	std::thread([self]() {
		int status = 0;
		std::string content_type, body, error;
		bool ok = RadioDNSResolver::HttpGetUrl("https://api.github.com/repos/YoannQueret/ediscope/releases/latest", status, content_type, body, error);
		QString tag;
		if(ok && status == 200)
			tag = QJsonDocument::fromJson(QByteArray::fromStdString(body)).object().value("tag_name").toString();
		else
			fprintf(stderr, "EDIScopeQt: new version check failed: %s\n", ok ? ("HTTP status " + std::to_string(status)).c_str() : error.c_str());
		QMetaObject::invokeMethod(qApp, [self, tag]() {
			if(self && !tag.isEmpty())
				self->ShowNewVersion(tag);
		}, Qt::QueuedConnection);
	}).detach();
}

void EDIScopeQt::ShowNewVersion(const QString& version) {
	// only a plain version number is used (it ends up in the download link)
	if(!QRegularExpression("^\\d+\\.\\d+\\.\\d+$").match(version).hasMatch())
		return;
	std::vector<int> latest = VersionNumbers(version);
	std::vector<int> current = VersionNumbers(EDISCOPE_VERSION);
	if(current.empty() || !(latest > current))
		return;
	if(QSettings().value("update/ignored_version").toString() == version)
		return;

	update_version = version;
	update_label->setText("EDIScope <b>" + version + "</b> is available (this is " + QString(EDISCOPE_VERSION).toHtmlEscaped() + ").");
	update_banner->show();
}


// --- image archive -----------------------------------------------------------------
void EDIScopeQt::ArchiveSPILogos() {
	if(!image_archive.Enabled(EDIScopeQtImageArchive::Kind::SPI) || ensemble.IsNone())
		return;

	auto save = [this](int eid, uint32_t sid, const std::vector<SPI_LOGO>& logos) {
		for(const SPI_LOGO& logo : logos) {
			std::map<std::string, std::vector<uint8_t>>::const_iterator data = spi_logo_data.find(logo.content_name);
			if(data != spi_logo_data.end())
				image_archive.SaveLogo(EDIScopeQtImageArchive::Kind::SPI, eid, sid, data->second, logo.content_name, logo.mime);
		}
	};

	// a service's logos: under the service its DAB bearer names - in this ensemble if the service is
	// carried here (so all of its images end up together, whichever ensemble the bearer itself
	// names), else in the ensemble the bearer names
	std::set<uint32_t> sids_here;
	for(const LISTED_SERVICE& service : services_model->Services())
		if(service.is_audio && service.sid != LISTED_SERVICE::sid_none)
			sids_here.insert((uint32_t) service.sid);
	for(const SPI_SERVICE& s : spi_info.services)
		if(s.has_dab_bearer)
			save(sids_here.count(s.sid) || s.eid < 0 ? ensemble.eid : s.eid, s.sid, s.logos);

	// the logos not tied to a service (ensemble, programme groups): under the SPI data service itself
	std::map<int, uint32_t>::const_iterator spi_sid = known_data_service_sids.find(spi_subchid);
	if(spi_sid != known_data_service_sids.end()) {
		save(ensemble.eid, spi_sid->second, spi_info.ensemble_logos);
		for(const SPI_PROGRAMME_GROUP& group : spi_group_info.groups)
			save(ensemble.eid, spi_sid->second, group.logos);
	}
}

void EDIScopeQt::ArchiveRDNSLogos(int eid, int sid, const RDNS_RESULT& result) {
	if(!image_archive.Enabled(EDIScopeQtImageArchive::Kind::RDNS))
		return;

	// the SI.xml a receiver preferring TLS would have read (ETSI TS 102 818 clause 10.2.2.1) -
	// the other transport, when it answers too, almost always serves the very same logos
	const RDNS_SPI_BRANCH& branch = result.Best();

	std::vector<const RDNS_XML_LOGO*> logos;
	if(branch.si_service_matched)
		for(const RDNS_XML_LOGO& logo : branch.si_service.logos)
			logos.push_back(&logo);
	for(const RDNS_XML_LOGO& logo : branch.si_provider.logos)
		logos.push_back(&logo);
	for(const RDNS_XML_LOGO *logo : logos)
		image_archive.SaveLogo(EDIScopeQtImageArchive::Kind::RDNS, eid, (uint32_t) sid, logo->data, logo->url, logo->mime);
}


// --- Stations window -----------------------------------------------------------------
void EDIScopeQt::OnStationsToggled(bool checked) {
	// the label, slides and format are decoded all the time - the audio (levels) only while the
	// window is open, being by far the most expensive part
	stations_monitor->SetDecodeAudio(checked);
	if(!checked) {
		HideToolWindow(stations_window);
		return;
	}
	ShowToolWindow(stations_window);
}

void EDIScopeQt::UpdateStations() {
	// the audio services (primary components), in the order the services table shows them
	std::vector<EDIScopeQtStationsWindow::STATION_INFO> stations;
	for(int row = 0; row < services_proxy->rowCount(); row++) {
		QModelIndex source = services_proxy->mapToSource(services_proxy->index(row, 0));
		if(!source.isValid())
			continue;
		const LISTED_SERVICE& service = services_model->At(source.row());
		if(!service.is_audio || !service.IsPrimary() || service.audio_service.IsNone())
			continue;
		EDIScopeQtStationsWindow::STATION_INFO station;
		station.sid = service.sid;
		station.audio_service = service.audio_service;
		station.sls_app_type = service.sls_app_type;
		station.label = QString::fromStdString(FICDecoder::ConvertLabelToUTF8(service.label, nullptr));
		station.bitrate_kbps = !service.subchannel.IsNone() && !service.subchannel.pl.empty() ? service.subchannel.bitrate : 0;
		stations.push_back(station);
	}
	stations_window->SetStations(stations);
}


// --- MNSC window -----------------------------------------------------------------
void EDIScopeQt::OnMNSCToggled(bool checked) {
	if(!checked) {
		HideToolWindow(mnsc_window);
		return;
	}
	ShowToolWindow(mnsc_window);
}

// --- watermark -----------------------------------------------------------------
void EDIScopeQt::ShowWatermarkWindow() {
	ShowPageFrom(wm_window);
	if(!wm_window->IsEmbedded())
		wm_window->activateWindow();
}

void EDIScopeQt::ApplyWatermarkProgram(const QString& program, const QString& profile) {
	watermark_decoder->SetProgram(program);	// its check's result: Changed
	// the profile only takes effect once the check said the program offers it (see CheckDone)
	watermark_decoder->SetProfile(profile);
	UpdateWatermarkIndicator();
}

void EDIScopeQt::UpdateWatermarkIndicator() {
	// nothing of it without a program that passed its check (its window opened only from here)
	if(!watermark_decoder->IsEnabled() && wm_window->isVisible())
		wm_window->Dismiss();

	using State = EDIScopeQtWatermarkDecoder::State;
	const State state = watermark_decoder->GetState();
	// a program that works but no profile chosen: shown, so that it is clear one is still needed
	const bool needs_profile = watermark_decoder->IsEnabled() && !watermark_decoder->IsReady();
	if(!watermark_decoder->IsEnabled() || (state == State::IDLE && !needs_profile)) {
		wm_block->hide();
		return;
	}

	const EDIScopeQtWatermarkDecoder::FRAME *last = watermark_decoder->LastFrame();
	QString text;
	switch(state) {
	case State::OK:		text = last ? last->id_text : QString("present"); break;
	case State::WEAK:	text = (last ? last->id_text + " " : QString()) + "(weak)"; break;
	default:			text = watermark_decoder->StateText(); break;
	}
	status_wm->setText("WM: " + text);
	wm_icon->setPixmap(EDIScopeQtToolIcon::State(watermark_decoder->Severity(), 16));

	QString tooltip = "Watermark: " + watermark_decoder->StateText();
	QStringList warnings = watermark_decoder->Warnings();
	if(!warnings.isEmpty())
		tooltip += " - " + warnings.join(", ");
	if(state == State::FAILED && !watermark_decoder->Error().isEmpty())
		tooltip += "\n" + watermark_decoder->Error();
	if(last) {
		tooltip += "\nLast ID decoded: " + last->id_text;
		if(last->OffsetKnown())
			tooltip += "\nOffset (PC - watermark): " + EDIScopeQtWatermarkDecoder::OffsetText(last->OffsetMs());
	}
	tooltip += "\nClick for details";
	wm_block->setToolTip(tooltip);
	wm_block->show();
}

void EDIScopeQt::MNSCTSCMessage(const MNSC_TSC& tsc) {
	PostFromEngine([this, tsc]() {mnsc_window->AddTSC(tsc);});
}

void EDIScopeQt::MNSCCRCError() {
	PostFromEngine([this]() {mnsc_window->AddCRCError();});
}

void EDIScopeQt::UpdateAnnouncementServices() {
	std::vector<EDIScopeQtAnnouncementsWindow::SERVICE_ENTRY> list;
	for(const LISTED_SERVICE& service : services_model->Services()) {
		if(!service.is_audio || service.sid == LISTED_SERVICE::sid_none)
			continue;
		EDIScopeQtAnnouncementsWindow::SERVICE_ENTRY entry;
		entry.sid = service.sid;
		entry.primary = service.IsPrimary();
		entry.subchid = service.audio_service.subchid;
		entry.label = ServiceDetailCellText(service, EDIScopeQtServicesModel::COL_LABEL);
		entry.asu_flags = service.asu_flags;
		entry.cids = service.cids;
		list.push_back(entry);
	}
	ann_window->SetServices(list);
}

void EDIScopeQt::UpdateAnnouncementSubchannels() {
	std::set<int> subchids;
	for(const std::pair<const int, FIC_SUBCHANNEL>& kv : known_subchannels)
		subchids.insert(kv.first);
	ann_window->SetSubchannels(subchids);
}

void EDIScopeQt::UpdateAlarm() {
	// an alarm announcement in progress, in this ensemble (FIG 0/19, cluster 0xFF) or in another one
	// (FIG 0/26, OE cluster 0xFF) - only if alarm announcements are enabled (Al flag of FIG 0/0),
	// as receivers ignore them otherwise (ETSI EN 300 401 clause 8.1.6.0)
	QStringList where;
	if(ensemble.al_flag) {
		asw_clusters_t::const_iterator it = ensemble.asw_clusters.find(0xFF);
		if(it != ensemble.asw_clusters.cend() && it->second.IsActive() && (it->second.asw_flags & 0x0001)) {
			QString text = "SubChId " + QString::number(it->second.subchid);
			for(const LISTED_SERVICE& service : services_model->Services())
				if(service.is_audio && service.audio_service.subchid == it->second.subchid) {
					text += " (" + QString::fromStdString(ServiceDetailCellText(service, EDIScopeQtServicesModel::COL_LABEL)) + ")";
					break;
				}
			where << text;
		}
		for(const fic_oe_asw_clusters_t::value_type& kv : oe_asw_clusters)
			if(kv.second.oe_cid == 0xFF && kv.second.IsActive() && (kv.second.asw_flags & 0x0001))
				where << "other ensemble, EId " + QString::fromStdString(StringTools::IntToHex(kv.second.target_sid, 4).substr(2));
	}

	if(where.isEmpty())
		panel_services->SetAlert(QString());
	else
		panel_services->SetAlert("⚠ ALARM", "Alarm announcement in progress: " + where.join(", ") + "\nClick the Announcements indicator in the status bar for details");
}

void EDIScopeQt::StartFIGAnalysis() {
	fig_analyzer.Reset();
	fig_analysis_running = true;
}


void EDIScopeQt::ProcessUntouchedStream(const uint8_t* data, size_t len, size_t duration_ms) {
	std::lock_guard<std::mutex> lock(rec_mutex);

	bool update_status = false;

	// if recording in progress
	if(rec_file) {
		long int rec_duration_ms_old = rec_duration_ms;

		// write sample
		if(fwrite(data, len, 1, rec_file) != 1)
			perror("EDIScopeQt: error while writing untouched stream sample to file");
		rec_duration_ms += duration_ms;

		// update status only on seconds change
		update_status = rec_duration_ms / 1000 != rec_duration_ms_old / 1000;
	} else if(options.rec_prebuffer_size_s > 0) {
		long int rec_prebuffer_ms_old = rec_prebuffer_filled_ms;

		// append sample
		rec_prebuffer.emplace_back(data, len, duration_ms);
		rec_prebuffer_filled_ms += duration_ms;

		// remove samples while needed
		while(rec_prebuffer_filled_ms - (long int) rec_prebuffer.front().duration_ms >= (long int) options.rec_prebuffer_size_s * 1000) {
			rec_prebuffer_filled_ms -= rec_prebuffer.front().duration_ms;
			rec_prebuffer.pop_front();
		}

		// update status only on seconds change
		update_status = rec_prebuffer_filled_ms / 1000 != rec_prebuffer_ms_old / 1000;
	}

	if(update_status)
		PostFromEngine([this]() {
			std::lock_guard<std::mutex> lock(rec_mutex);
			UpdateRecStatus(true);
		});
}

void EDIScopeQt::UpdateRecStatus(bool decoding) {
	// if recording in progress
	if(rec_file) {
		label_record->setText(QString::fromStdString(StringTools::MsToTimecode(rec_duration_ms)));
		EDIScopeQtTheme::SetRole(label_record, "error");
		label_record->setToolTip("File name: \"" + QString::fromStdString(rec_filename) + "\"");
	} else if(options.rec_prebuffer_size_s > 0 && decoding) {
		// prebuffer enabled and currently decoding
		label_record->setText(QString::fromStdString(StringTools::MsToTimecode(rec_prebuffer_filled_ms)));
		EDIScopeQtTheme::SetRole(label_record, "muted");
		label_record->setToolTip("Prebuffer: " + QString::fromStdString(StringTools::MsToTimecode(options.rec_prebuffer_size_s * 1000)));
	} else {
		label_record->clear();
		label_record->setToolTip(QString());
	}
}

void EDIScopeQt::OnMuteToggled(bool checked) {
	ensemble_player->SetAudioMute(checked);
	btn_mute->setText(checked ? "Muted" : "Mute");
}

void EDIScopeQt::OnVolumeChanged(int value) {
	ensemble_player->SetAudioVolume(value / 100.0);

	// disable mute, if needed
	if(btn_mute->isChecked())
		btn_mute->setChecked(false);
}

void EDIScopeQt::ShowAbout() {
	QMessageBox::about(this, "About EDIScope",
			"<b>EDIScope " + QString(EDISCOPE_VERSION).toHtmlEscaped() + "</b><br>"
			"DAB+/EDI diagnostic player<br><br>"
			"AAC decoder: " + QString::fromStdString(AACDecoder::LibraryDescription()).toHtmlEscaped() + "<br><br>"
			"<a href=\"https://github.com/YoannQueret/ediscope\">github.com/YoannQueret/ediscope</a><br><br>"
			"Copyright (C) 2025-2026 Yoann Queret<br>"
			"Based on DABlin, Copyright (C) 2015-2024 Stefan Pöschel<br>"
			"<a href=\"https://github.com/Opendigitalradio/dablin\">github.com/Opendigitalradio/dablin</a><br><br>"
			"This program is free software: you can redistribute it and/or modify it under the terms of the "
			"GNU General Public License as published by the Free Software Foundation, either version 3 of the "
			"License, or (at your option) any later version.<br><br>"
			"The included FEC library by KA9Q has a separate license (LGPL).");
}


// --- window events -----------------------------------------------------------------
void EDIScopeQt::closeEvent(QCloseEvent *event) {
	// prevent exit while recording
	if(recording != REC_NONE) {
		QMessageBox::critical(this, "EDIScope", "Cannot exit while recording!\nThe recording has to be stopped first.");
		event->ignore();
		return;
	}
	event->accept();

	// the Links/RadioDNS/SPI windows only ever hide themselves when closed (to keep their content) -
	// so the application must not wait for them: it quits with the main window. exit() rather than
	// quit(), which in Qt 6 first asks every window to close and gives up as soon as one refuses
	links_window->hide();
	rdns_window->hide();
	spi_window->hide();
	fig_window->hide();
	ann_window->hide();
	mnsc_window->hide();
	wm_window->hide();
	stations_window->hide();
	margin_window->hide();
	pad_window->hide();
	QMetaObject::invokeMethod(qApp, []() {QCoreApplication::exit(0);}, Qt::QueuedConnection);
}

bool EDIScopeQt::eventFilter(QObject *watched, QEvent *event) {
	// the status bar's details (tooltips), the announcements indicator's (in the services title)
	// and the side bar icons' names, shown as soon as the pointer is on them - as a slide's
	// popup - and kept up to date while it stays there (e.g. the margin, updated 4 times a second)
	QWidget *label = nullptr;
	for(QWidget *instant : std::initializer_list<QWidget*>{status_connection, status_ensemble, status_datetime, margin_block, wm_block, status_asu, status_fib,
			panel_services->TitleBox(), panel_dl->TitleBox()})
		if(watched == instant)
			label = instant;
	if(!label && side_bar && watched->parent() == side_bar)
		label = qobject_cast<QToolButton*>(watched);
	if(label) {
		switch(event->type()) {
		case QEvent::Enter:
		case QEvent::ToolTip:	// instead of Qt's own, delayed one
			if(!label->toolTip().isEmpty())
				QToolTip::showText(QCursor::pos(), label->toolTip(), label, label->rect());
			if(event->type() == QEvent::ToolTip)
				return true;
			break;
		case QEvent::ToolTipChange:
			if(label->underMouse()) {
				if(label->toolTip().isEmpty())
					QToolTip::hideText();
				else
					QToolTip::showText(QCursor::pos(), label->toolTip(), label, label->rect());
			}
			break;
		case QEvent::Leave:
			QToolTip::hideText();
			break;
		default:
			break;
		}
	}

	if((watched == status_edi_delay || watched == margin_block) && event->type() == QEvent::MouseButtonRelease) {
		ShowMarginGraph();
		return true;
	}

	if((watched == wm_block || watched == status_wm || watched == wm_icon) && event->type() == QEvent::MouseButtonRelease) {
		ShowWatermarkWindow();
		return true;
	}

	// the PAD warning in the services list: that service's PAD graph - without selecting (playing) it
	if(watched == services_view->viewport()) {
		LISTED_SERVICE service;
		switch(event->type()) {
		case QEvent::MouseMove: {
			bool hovered = PADWarningAt(static_cast<QMouseEvent*>(event)->position().toPoint(), service);
			if(hovered != pad_warning_hovered) {
				pad_warning_hovered = hovered;
				if(hovered)
					services_view->viewport()->setCursor(Qt::PointingHandCursor);
				else
					services_view->viewport()->unsetCursor();
			}
			break; }
		case QEvent::Leave:
			if(pad_warning_hovered) {
				pad_warning_hovered = false;
				services_view->viewport()->unsetCursor();
			}
			break;
		case QEvent::MouseButtonPress:
		case QEvent::MouseButtonDblClick:
		case QEvent::MouseButtonRelease: {
			QMouseEvent *mouse = static_cast<QMouseEvent*>(event);
			if(mouse->button() != Qt::LeftButton || !PADWarningAt(mouse->position().toPoint(), service))
				break;
			if(event->type() == QEvent::MouseButtonRelease) {
				SetPADService(service);
				ShowPADGraph();
			}
			return true;	// not selected
			}
		default:
			break;
		}
	}

	if(watched == panel_dl->TitleBox() && event->type() == QEvent::MouseButtonRelease) {
		ShowPADGraph();
		return true;
	}

	if(watched == panel_services->TitleBox() && event->type() == QEvent::MouseButtonRelease) {
		if(!ensemble.IsNone())
			ShowEnsembleInfo();
		return true;
	}

	if(watched == status_asu && event->type() == QEvent::MouseButtonRelease && status_asu->property("link").toBool()) {
		if(btn_ann->isChecked())
			ShowToolWindow(ann_window);
		else
			btn_ann->setChecked(true);
		return true;
	}
	if(event->type() == QEvent::KeyPress && isActiveWindow()) {
		// typing into a text field keeps its keys - incl. the URI box: an editable combo box has
		// the focus itself (not its line edit), and forwards the keys to it
		QWidget *focus = QApplication::focusWidget();
		QComboBox *combo = qobject_cast<QComboBox*>(focus);
		bool text_input = qobject_cast<QLineEdit*>(focus) || (combo && combo->isEditable());
		if(!text_input && HandleKey(static_cast<QKeyEvent*>(event)))
			return true;
	}
	return QMainWindow::eventFilter(watched, event);
}

bool EDIScopeQt::HandleKey(QKeyEvent *key_event) {
	Qt::KeyboardModifiers modifiers = key_event->modifiers() & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
	int key = key_event->key();

	// 1 to 0 select the 1st to 10th service (11th to 20th with Alt), in the order shown
	int digit_index = -1;
	if(key >= Qt::Key_1 && key <= Qt::Key_9)
		digit_index = key - Qt::Key_1;
	else if(key == Qt::Key_0)
		digit_index = 9;

	// without Shift/Control/Alt/Meta (the keypad counts as no modifier)
	if(modifiers == Qt::NoModifier) {
		switch(key) {
		case Qt::Key_M:
			btn_mute->toggle();
			return true;
		case Qt::Key_Minus: {
			int index = GetSelectedServiceIndex();
			if(index != -1)
				TrySwitchService(index - 1);
			return true; }
		case Qt::Key_Plus: {
			int index = GetSelectedServiceIndex();
			if(index != -1)
				TrySwitchService(index + 1);
			return true; }
		}
		if(digit_index != -1) {
			TrySwitchService(digit_index);
			return true;
		}
	}

	// with Alt only
	if(modifiers == Qt::AltModifier && digit_index != -1) {
		TrySwitchService(digit_index + 10);
		return true;
	}

	// with Control only: copy DL to clipboard, if not empty
	if(modifiers == Qt::ControlModifier && key == Qt::Key_C) {
		if(!label_dl->hasSelectedText() && !label_dl->text().isEmpty()) {
			QApplication::clipboard()->setText(label_dl->text());
			return true;
		}
	}

	return false;
}


// --- engine reports (UI thread) -----------------------------------------------------------------
void EDIScopeQt::OnChangeFormat(const AUDIO_SERVICE_FORMAT& format) {
	current_audio_format = format;

	// remember which sub-channel this format applies to, so the services table can show it for that row only
	LISTED_SERVICE service;
	current_audio_format_subchid = GetSelectedService(service) ? service.audio_service.subchid : AUDIO_SERVICE::subchid_none;
	services_model->RefreshAll();
}

void EDIScopeQt::OnEDITiming(const EDI_TIMING& timing) {
	edi_timing_valid = timing.valid;
	last_edi_timing = timing;
	if(timing.valid) {
		int64_t now = SteadyNowMs();
		// the margin available again: just started, or after an interruption (no value for 2 s,
		// e.g. a reconnection - the player itself never reports it as invalid)
		if(!margin_valid_since_ms || now - margin_last_ms > 2000)
			margin_valid_since_ms = now;
		margin_last_ms = now;
		if(now - margin_valid_since_ms >= MARGIN_SETTLE_MS)
			margin_history.emplace_back(now, timing.margin_delay_ms);
		while(!margin_history.empty() && now - margin_history.front().first > EDIScopeQtMarginGraph::HISTORY_MS)
			margin_history.pop_front();

		status_edi_delay->setText("Margin: " + QString::number((int) std::lround(timing.margin_delay_ms)) + " ms");
		margin_block->show();
	} else {
		margin_valid_since_ms = 0;	// the next valid values settle again (e.g. after a reconnection)
		margin_block->hide();
		status_edi_delay->clear();
	}
}

void EDIScopeQt::OnChangeEnsemble(const FIC_ENSEMBLE& new_ensemble) {
	ensemble = new_ensemble;
	// the saved source's ensemble label (its full label), kept up to date
	if(!ensemble.label.IsNone() && (source_uri.startsWith("tcp://") || source_uri.startsWith("udp://"))) {
		source_label = QString::fromStdString(FICDecoder::ConvertLabelToUTF8(ensemble.label, nullptr)).simplified().toStdString();
		if(!source_label.empty())
			UpdateNetworkLabel(source_uri.toStdString(), source_label);
	}
	RescanRDNSServices();	// the ensemble's ECC (hence every service's GCC) may have just changed
	if(links_window->isVisible())
		links_window->SetEnsembleEid(ensemble.eid);
	if(rdns_window->isVisible())
		rdns_window->SetServices(BuildRDNSServiceList());	// the ECC/EId a manual test uses
	UpdateEnsembleDisplay();
	UpdateAlarm();
	ann_window->SetEnsemble(ensemble);
	services_model->RefreshAll();	// PTY names depend on the international table ID

	LISTED_SERVICE service;
	if(GetSelectedService(service))
		UpdateAnnouncementSupport(service);
}

void EDIScopeQt::OnChangeService(const LISTED_SERVICE& new_service) {
	std::string label = FICDecoder::ConvertLabelToUTF8(new_service.label, nullptr);
	if(!label.empty()) {
		known_service_names[(uint32_t) new_service.sid] = label;
		if(spi_window->isVisible())
			spi_window->SetKnownServiceNames(known_service_names);
	}

	bool add_new_row;
	int row = services_model->Upsert(new_service, &add_new_row);

	if(add_new_row) {
		// if first found service requested, adopt service params (for possible later changes)
		if(options.initial_first_found_service) {
			switch_service_sid = new_service.sid;
			switch_service_scids = new_service.scids;
			options.initial_first_found_service = false;
		}

		// set (initial) service
		if((!switch_service_label.empty() && label == switch_service_label) || (new_service.sid == switch_service_sid && new_service.scids == switch_service_scids))
			SelectSourceRow(row);
	} else {
		// set (updated) service
		LISTED_SERVICE selected;
		if(GetSelectedService(selected) && selected.sid == new_service.sid && selected.scids == new_service.scids)
			SetService(new_service);
	}

	RebuildDataSubchannelRows();
	UpdateCUBar();

	if(new_service.is_audio) {
		int test_scids = new_service.IsPrimary() ? 0 : new_service.scids;
		int test_ecc = new_service.ecc != LISTED_SERVICE::ecc_none ? new_service.ecc : ensemble.ecc;
		MaybeStartRDNSTest(new_service.sid, test_scids, test_ecc, ensemble.eid);
	}

	if(links_window->isVisible())
		links_window->SetServices(BuildLinksServiceList());
	if(rdns_window->isVisible())
		rdns_window->SetServices(BuildRDNSServiceList());
	UpdateAnnouncementServices();
	UpdateStations();
}

void EDIScopeQt::OnRemoveService(const fic_service_id_t& id) {
	int row = services_model->Find(id.first, id.second);
	if(row == -1)
		return;

	// if the removed service is currently selected, stop playback and deselect it first
	LISTED_SERVICE selected;
	if(GetSelectedService(selected) && selected.sid == id.first && selected.scids == id.second)
		services_view->selectionModel()->clearSelection();

	services_model->Remove(row);

	RebuildDataSubchannelRows();
	UpdateCUBar();

	std::pair<int,int> key(id.first, id.second == LISTED_SERVICE::scids_none ? 0 : id.second);
	rdns_results.erase(key);
	rdns_tested_params.erase(key);

	if(links_window->isVisible())
		links_window->SetServices(BuildLinksServiceList());
	if(rdns_window->isVisible())
		rdns_window->SetServices(BuildRDNSServiceList());
	UpdateAnnouncementServices();
	UpdateStations();
}

void EDIScopeQt::OnChangeSPIService(int subchid, int address, bool fec) {
	fprintf(stderr, "EDIScopeQt: SubChId %d: SPI service confirmed (packet address %d, FEC %s)\n",
			subchid, address, fec ? "applied" : "not applied");

	StopSPIService();

	spi_subchid = subchid;
	spi_mot_decoder = new MOTDirectoryDecoder(this);
	spi_demux = new MSCPacketDemux(address, spi_mot_decoder);
	ensemble_player->AddDataSink(spi_subchid, spi_demux);
	spi_window->SetSPIStatus(spi_subchid);
}

void EDIScopeQt::OnRemoveSPIService(int subchid) {
	fprintf(stderr, "EDIScopeQt: SubChId %d: SPI service removed\n", subchid);
	if(subchid == spi_subchid)
		StopSPIService();
}

void EDIScopeQt::StopSPIService() {
	if(spi_demux) {
		ensemble_player->RemoveDataSink(spi_subchid);
		delete spi_demux;
		spi_demux = nullptr;
		delete spi_mot_decoder;
		spi_mot_decoder = nullptr;
	}
	spi_subchid = -1;

	spi_info = SPI_SERVICE_INFORMATION();
	spi_logo_data.clear();
	spi_schedules.clear();
	spi_group_info = SPI_GROUP_INFORMATION();
	spi_window->Clear();
	spi_window->SetSPIStatus(-1);
}

void EDIScopeQt::OnChangeDynamicLabel(const DL_STATE& dl) {
	// consider clear display command
	if(dl.charset != -1) {
		std::string charset_name;
		std::string label = CharsetTools::ConvertTextToUTF8(&dl.raw[0], dl.raw.size(), dl.charset, false, &charset_name);

		// skip unsupported charsets
		if(!charset_name.empty()) {
			label_dl->setEnabled(true);
			label_dl->setText(QString::fromStdString(label));
			panel_dl->setToolTip("Charset: " + QString::fromStdString(charset_name));
		}
	} else {
		label_dl->setEnabled(true);
		label_dl->clear();
		panel_dl->setToolTip(QString());
	}

	// if present, forward DL Plus updates
	if(!dl.dl_plus_objects.empty())
		dl_plus->UpdateDLPlusInfo(dl);
}


// --- Links window -----------------------------------------------------------------
void EDIScopeQt::OnLinksToggled(bool checked) {
	if(!checked) {
		HideToolWindow(links_window);
		return;
	}

	links_window->SetEnsembleEid(ensemble.eid);
	// Service linking, Frequency Information and OE Services are decoded as soon as they're seen
	// on the FIC, independently of this window ever being open - replay whatever is already known
	for(const fic_service_linking_sets_t::value_type& kv : service_linking_sets)
		links_window->UpdateServiceLinking(kv.first, kv.second);
	for(const fic_frequency_infos_t::value_type& kv : frequency_infos)
		links_window->UpdateFrequencyInfo(kv.first, kv.second);
	for(const fic_oe_services_t::value_type& kv : oe_services)
		links_window->UpdateOEService(kv.first, kv.second);
	links_window->SetServices(BuildLinksServiceList());
	ShowToolWindow(links_window);
}

std::vector<EDIScopeQtLinksWindow::SERVICE_ENTRY> EDIScopeQt::BuildLinksServiceList() const {
	std::vector<EDIScopeQtLinksWindow::SERVICE_ENTRY> list;
	std::set<int> known_sids;

	for(const LISTED_SERVICE& service : services_model->Services()) {
		if(!service.is_audio || service.sid == LISTED_SERVICE::sid_none)
			continue;

		EDIScopeQtLinksWindow::SERVICE_ENTRY entry;
		entry.sid = service.sid;
		entry.scids = service.IsPrimary() ? 0 : service.scids;
		entry.label = ServiceDetailCellText(service, EDIScopeQtServicesModel::COL_LABEL);
		list.push_back(entry);
		known_sids.insert(service.sid);
	}

	// a FIG 0/6 linking set isn't necessarily only about services carried on this ensemble (its
	// key service and DAB_SID members can be elsewhere) - a placeholder entry for every such SId,
	// so its linking information can still be inspected
	for(const fic_service_linking_sets_t::value_type& kv : service_linking_sets) {
		const FIC_SERVICE_LINKING_SET& set = kv.second;
		if(set.is_data)
			continue;	// the Links window only navigates by (SId, SCIdS) as used for audio services

		std::vector<uint32_t> extra_sids;
		if(set.key_service_sid != FIC_SERVICE_LINKING_SET::sid_none)
			extra_sids.push_back(set.key_service_sid);
		for(const FIC_LINKED_SERVICE& member : set.members)
			if(member.type == FIC_LINKED_SERVICE::DAB_SID)
				extra_sids.push_back(member.id);

		for(uint32_t sid : extra_sids) {
			if(known_sids.count((int) sid))
				continue;
			known_sids.insert((int) sid);

			EDIScopeQtLinksWindow::SERVICE_ENTRY entry;
			entry.sid = (int) sid;
			entry.scids = 0;
			entry.label = "SId " + StringTools::SidToHex((int) sid) + " (not on this ensemble)";
			list.push_back(entry);
		}
	}

	return list;
}


// --- SPI window -----------------------------------------------------------------
void EDIScopeQt::OnSPIToggled(bool checked) {
	if(!checked) {
		HideToolWindow(spi_window);
		return;
	}

	// everything is decoded as soon as it's seen, independently of this window ever being open -
	// replay whatever is already known
	spi_window->SetKnownServiceNames(known_service_names);
	spi_window->Update(spi_info, spi_logo_data);
	for(const std::pair<const std::pair<uint32_t,std::string>,SPI_SCHEDULE>& kv : spi_schedules)
		spi_window->UpdateSchedule(kv.second);
	spi_window->UpdateGroupInformation(spi_group_info, spi_logo_data);
	ShowToolWindow(spi_window);
}


// --- RadioDNS -----------------------------------------------------------------
void EDIScopeQt::OnRDNSToggled(bool checked) {
	if(!checked) {
		HideToolWindow(rdns_window);
		return;
	}

	rdns_window->SetServices(BuildRDNSServiceList());
	// services are tested automatically as soon as they're known, independently of this window
	// ever being open - replay whatever was already found out about them in the meantime
	for(const std::pair<const std::pair<int,int>,RDNS_RESULT>& kv : rdns_results)
		rdns_window->UpdateResult(kv.first.first, kv.first.second, kv.second);
	ShowToolWindow(rdns_window);
}

std::vector<EDIScopeQtRDNSWindow::SERVICE_ENTRY> EDIScopeQt::BuildRDNSServiceList() const {
	std::vector<EDIScopeQtRDNSWindow::SERVICE_ENTRY> list;
	for(const LISTED_SERVICE& service : services_model->Services()) {
		if(!service.is_audio || service.sid == LISTED_SERVICE::sid_none)
			continue;

		EDIScopeQtRDNSWindow::SERVICE_ENTRY entry;
		entry.sid = service.sid;
		entry.scids = service.IsPrimary() ? 0 : service.scids;
		entry.ecc = service.ecc != LISTED_SERVICE::ecc_none ? service.ecc : ensemble.ecc;
		entry.eid = ensemble.eid;
		entry.label = ServiceDetailCellText(service, EDIScopeQtServicesModel::COL_LABEL);
		list.push_back(entry);
	}
	return list;
}

void EDIScopeQt::StartRDNSTest(int sid, int scids, int ecc, int eid) {
	std::pair<int,int> key(sid, scids);
	if(rdns_pending.find(key) != rdns_pending.end())
		return;
	rdns_pending.insert(key);
	rdns_tested_params[key] = std::make_pair(ecc, eid);

	// resolution itself (DNS + HTTP I/O) runs on a short-lived detached thread; its result is
	// handed back through the application object, which outlives this window - the window itself
	// may be gone by then, which the QPointer check (on the UI thread) catches
	QPointer<EDIScopeQt> self(this);
	unsigned int generation = engine_generation;
	std::thread([self, generation, sid, scids, ecc, eid]() {
		RDNS_RESULT result = RadioDNSResolver::Resolve(ecc, eid, (uint32_t) sid, false, scids);
		QMetaObject::invokeMethod(qApp, [self, generation, sid, scids, eid, result]() {
			// the window is gone, or the source changed in the meantime - a stale result then
			if(!self || generation != self->engine_generation)
				return;
			std::pair<int,int> key(sid, scids);
			self->rdns_pending.erase(key);
			self->rdns_results[key] = result;
			self->ArchiveRDNSLogos(eid, sid, result);
			if(self->rdns_window->isVisible())
				self->rdns_window->UpdateResult(sid, scids, result);
		}, Qt::QueuedConnection);
	}).detach();
}

void EDIScopeQt::MaybeStartRDNSTest(int sid, int scids, int ecc, int eid) {
	if(ecc == FIC_ENSEMBLE::ecc_none || sid == LISTED_SERVICE::sid_none)
		return;

	std::pair<int,int> key(sid, scids);
	if(rdns_pending.find(key) != rdns_pending.end())
		return;

	// already (being) tested with these exact broadcast parameters
	std::map<std::pair<int,int>,std::pair<int,int>>::const_iterator it = rdns_tested_params.find(key);
	if(it != rdns_tested_params.end() && it->second == std::make_pair(ecc, eid))
		return;

	StartRDNSTest(sid, scids, ecc, eid);
}

void EDIScopeQt::RescanRDNSServices() {
	for(const EDIScopeQtRDNSWindow::SERVICE_ENTRY& entry : BuildRDNSServiceList())
		MaybeStartRDNSTest(entry.sid, entry.scids, entry.ecc, entry.eid);
}


// --- date/time -----------------------------------------------------------------
void EDIScopeQt::ShowDateTime(bool scheduled) {
	// if scheduled, update
	if(scheduled)
		utc_dt_curr = utc_dt_next;

	// if UTC date/time and LTO set, show, if output changed
	if(!utc_dt_curr.IsNone() && dt_lto != FIC_ENSEMBLE::lto_none) {
		std::string dt_str = FICDecoder::ConvertDateTimeToString(utc_dt_curr, dt_lto, false);
		if(dt_str_prev != dt_str) {
			dt_str_prev = dt_str;
			PostFromEngine([this, dt_str]() {
				status_datetime->setText("Date/time: " + QString::fromStdString(dt_str));
				status_datetime->show();
			});
		}
	}

	// if scheduled, (re)schedule
	if(scheduled) {
		if(!utc_dt_next.IsMsNone()) {
			// long form
			dt_update += std::chrono::milliseconds(1000 - utc_dt_next.ms);
			utc_dt_next.dt.tm_sec++;
			utc_dt_next.ms = 0;
		} else {
			// short form
			dt_update += std::chrono::minutes(1);
			utc_dt_next.dt.tm_min++;
		}
		if(mktime(&utc_dt_next.dt) == (time_t) -1)
			throw std::runtime_error("EDIScopeQt: error while normalizing date/time");
	}
}


// --- EnsembleSourceObserver (source thread) -----------------------------------------------------------------
void EDIScopeQt::EnsembleProcessFrame(const uint8_t *data) {
	last_frame_ms = SteadyNowMs();

	// full ensemble recording: every frame - an EDI AF packet as received (its length is in its
	// header) or converted to ETI-NI, or an ETI-NI frame as received (always 6144 bytes)
	{
		std::lock_guard<std::mutex> lock(mux_rec_mutex);
		if(mux_rec_file) {
			bool is_af = data[0] == 'A' && data[1] == 'F';
			if(is_af && mux_rec_convert_to_eti) {
				if(EDIToETI::Convert(data, mux_rec_eti_frame)) {
					if(fwrite(&mux_rec_eti_frame[0], mux_rec_eti_frame.size(), 1, mux_rec_file) != 1)
						perror("EDIScopeQt: error while writing ETI frame to file");
					mux_rec_frames++;
				} else {
					mux_rec_convert_errors++;
				}
			} else {
				size_t len = is_af ? 10 + (size_t) (data[2] << 24 | data[3] << 16 | data[4] << 8 | data[5]) + 2 : EDIToETI::eti_frame_size;
				if(fwrite(data, len, 1, mux_rec_file) != 1)
					perror("EDIScopeQt: error while writing ensemble frame to file");
				mux_rec_frames++;
			}
		}
	}

	// the source really works: a pending network URI can join the history now, and a live EDI
	// source's frames now wait for their timestamp to come due before being decoded
	if(!first_frame_received.exchange(true))
		PostFromEngine([this]() {
			if(!history_pending_uri.empty()) {
				AddToNetworkHistory(history_pending_uri);
				history_pending_uri.clear();
			}
			if(sync_wait_pending) {
				sync_wait_pending = false;
				if(ensemble.IsNone())
					ShowEnsembleWaitingMessage(false);
			}
		});
	ensemble_player->ProcessFrame(data);
}

void EDIScopeQt::EnsembleConnectionState(SourceConnectionState state, const std::string& detail) {
	PostFromEngine([this, state, detail]() {
		// a retry after a failure keeps showing that failure until it has its own outcome
		bool failed = connection_state_known && (connection_state == SourceConnectionState::HOST_UNRESOLVED ||
				connection_state == SourceConnectionState::CONNECT_FAILED);
		if(failed && state == SourceConnectionState::CONNECTING && detail.empty())
			return;
		if(state == SourceConnectionState::CONNECTED)
			connection_established = true;
		bool failure = state == SourceConnectionState::HOST_UNRESOLVED || state == SourceConnectionState::CONNECT_FAILED;
		if(failure && !connection_established) {
			// the first connection failed - not retried (see EnsembleSource::Main): disconnect,
			// keeping the failure in view until the next connect
			btn_connect->setChecked(false);	// see OnConnectToggled
		}
		connection_state_known = true;
		connection_state = state;
		connection_detail = QString::fromStdString(detail);
		UpdateConnectionStatus();
	});
}

void EDIScopeQt::EnsembleUpdateProgress(const ENSEMBLE_PROGRESS& progress) {
	PostFromEngine([this, progress]() {
		progress_position->setValue((int) (progress.value * 1000));
		progress_position->setFormat(QString::fromStdString(progress.text));
		progress_position->setTextVisible(true);
		progress_position->show();
	});
}

void EDIScopeQt::EnsembleDoRegularWork() {
	// if UTC date/time set and scheduled time reached, update/show/reschedule
	if(!utc_dt_curr.IsNone() && std::chrono::steady_clock::now() >= dt_update)
		ShowDateTime(true);

	// detect services hot-removed from the ensemble (no longer listed in FIG 0/2)
	fic_decoder->CheckServiceTimeouts();
}


// --- EnsemblePlayerObserver (player threads) -----------------------------------------------------------------
void EDIScopeQt::EnsembleChangeFormat(const AUDIO_SERVICE_FORMAT& format) {
	PostFromEngine([this, format]() {OnChangeFormat(format);});
}

void EDIScopeQt::EnsembleAudioLevel(const std::vector<double>& channel_dbfs) {
	PostFromEngine([this, channel_dbfs]() {level_meter->SetLevels(channel_dbfs);});
}

void EDIScopeQt::EnsembleAudioSpectrum(const AUDIO_SPECTRUM& audio_spectrum) {
	PostFromEngine([this, audio_spectrum]() {spectrum->SetSpectrum(audio_spectrum);});
}

void EDIScopeQt::EnsembleAudioStereo(const AUDIO_STEREO_FRAME& stereo) {
	PostFromEngine([this, stereo]() {
		stereo_meter->AddPoints(stereo.points);
		if(stereo.valid)
			correlation_meter->SetCorrelation(stereo.correlation);
	});
}

void EDIScopeQt::EnsembleEDITiming(const EDI_TIMING& timing) {
	PostFromEngine([this, timing]() {OnEDITiming(timing);});
}


// --- FICDecoderObserver (player thread) -----------------------------------------------------------------
void EDIScopeQt::FICChangeEnsemble(const FIC_ENSEMBLE& new_ensemble) {
	PostFromEngine([this, new_ensemble]() {OnChangeEnsemble(new_ensemble);});

	// update LTO for date/time + show
	if(dt_lto != new_ensemble.lto) {
		dt_lto = new_ensemble.lto;
		ShowDateTime(false);
	}
}

void EDIScopeQt::FICChangeService(const LISTED_SERVICE& service) {
	PostFromEngine([this, service]() {OnChangeService(service);});
}

void EDIScopeQt::FICRemoveService(const fic_service_id_t& service_id) {
	PostFromEngine([this, service_id]() {OnRemoveService(service_id);});
}

void EDIScopeQt::FICChangeSubchannel(int subchid, const FIC_SUBCHANNEL& subchannel) {
	PostFromEngine([this, subchid, subchannel]() {
		known_subchannels[subchid] = subchannel;
		RebuildDataSubchannelRows();
		UpdateCUBar();
		UpdateAnnouncementSubchannels();
	});
}

void EDIScopeQt::FICRemoveSubchannel(int subchid) {
	PostFromEngine([this, subchid]() {
		known_subchannels.erase(subchid);
		RebuildDataSubchannelRows();
		UpdateCUBar();
		UpdateAnnouncementSubchannels();
	});
}

void EDIScopeQt::FICChangeDataServiceSID(int subchid, uint32_t sid) {
	PostFromEngine([this, subchid, sid]() {
		known_data_service_sids[subchid] = sid;
		RebuildDataSubchannelRows();
		UpdateCUBar();
	});
}

void EDIScopeQt::FICRemoveDataServiceSID(int subchid) {
	PostFromEngine([this, subchid]() {
		known_data_service_sids.erase(subchid);
		RebuildDataSubchannelRows();
		UpdateCUBar();
	});
}

void EDIScopeQt::FICChangeDataServiceUAType(uint32_t sid, int ua_type) {
	PostFromEngine([this, sid, ua_type]() {
		known_data_service_ua_types[sid] = ua_type;
		RebuildDataSubchannelRows();
		services_model->RefreshAll();
	});
}

void EDIScopeQt::FICChangeDataServiceLabel(uint32_t sid, const FIC_LABEL& label) {
	PostFromEngine([this, sid, label]() {
		known_data_service_labels[sid] = label;
		RebuildDataSubchannelRows();
		services_model->RefreshAll();
	});
}

void EDIScopeQt::FICChangeSPIService(int subchid, int address, bool fec) {
	PostFromEngine([this, subchid, address, fec]() {OnChangeSPIService(subchid, address, fec);});
}

void EDIScopeQt::FICRemoveSPIService(int subchid) {
	PostFromEngine([this, subchid]() {OnRemoveSPIService(subchid);});
}

void EDIScopeQt::FICChangeServiceLinking(int key, const FIC_SERVICE_LINKING_SET& set) {
	PostFromEngine([this, key, set]() {
		service_linking_sets[key] = set;
		if(links_window->isVisible()) {
			links_window->UpdateServiceLinking(key, set);
			// a linking set can name services not carried on this ensemble - listed as placeholders
			links_window->SetServices(BuildLinksServiceList());
		}
	});
}

void EDIScopeQt::FICChangeFrequencyInfo(int key, const FIC_FREQUENCY_INFO& info) {
	PostFromEngine([this, key, info]() {
		frequency_infos[key] = info;
		if(links_window->isVisible())
			links_window->UpdateFrequencyInfo(key, info);
	});
}

void EDIScopeQt::FICChangeOEService(int64_t key, const FIC_OE_SERVICE& service) {
	PostFromEngine([this, key, service]() {
		oe_services[key] = service;
		if(links_window->isVisible())
			links_window->UpdateOEService(key, service);
	});
}

void EDIScopeQt::FICChangeOEAnnouncementSupport(const FIC_OE_ANNOUNCEMENT_SUPPORT& support) {
	PostFromEngine([this, support]() {ann_window->UpdateOESupport(support);});
}

void EDIScopeQt::FICChangeOEAnnouncementSwitching(uint32_t key, const FIC_OE_ASW_CLUSTER& cluster) {
	PostFromEngine([this, key, cluster]() {
		oe_asw_clusters[key] = cluster;
		ann_window->UpdateOESwitching(key, cluster);
		UpdateAlarm();
	});
}

void EDIScopeQt::FICChangeUTCDateTime(const FIC_DAB_DT& utc_dt) {
	// (re)sync to DAB date/time + update/show/reschedule
	utc_dt_next = utc_dt;
	dt_update = std::chrono::steady_clock::now();

	if(dt_lto != FIC_ENSEMBLE::lto_none) {
		std::string dt_str = FICDecoder::ConvertDateTimeToString(utc_dt, dt_lto, true);
		PostFromEngine([this, dt_str]() {
			status_datetime->setToolTip("Local date/time (from the ensemble)\nLast synced: " + QString::fromStdString(dt_str));
		});
	}

	ShowDateTime(true);
}

void EDIScopeQt::FICChangeODRDabMux(const std::string& text) {
	PostFromEngine([this, text]() {
		label_odr->setToolTip("Multiplexer: " + QString::fromStdString(text));
		label_odr_action->setVisible(true);
	});
}

void EDIScopeQt::FICDiscardedFIB() {
	discarded_fibs++;
}


// --- StationsMonitorObserver (stations monitor thread) -----------------------------------------------------------------
// the selected service's PAD - dropped if another one is selected by the time it reaches the UI thread
void EDIScopeQt::FollowedDynamicLabel(int subchid, const DL_STATE& dl) {
	PostFromEngine([this, subchid, dl]() {
		if(subchid == followed_subchid)
			OnChangeDynamicLabel(dl);
	});
}

void EDIScopeQt::FollowedSlide(int subchid, const MOT_FILE& slide) {
	PostFromEngine([this, subchid, slide]() {
		if(subchid != followed_subchid)
			return;
		slideshow->UpdateSlide(slide);
		if(followed_sid != LISTED_SERVICE::sid_none && !ensemble.IsNone())
			image_archive.SaveSlide(ensemble.eid, (uint32_t) followed_sid, slide);
	});
}

void EDIScopeQt::FollowedSlideProgress(int subchid, double fraction) {
	PostFromEngine([this, subchid, fraction]() {
		if(subchid == followed_subchid)
			slideshow->UpdateFileProgress(fraction);
	});
}

void EDIScopeQt::FollowedPADLengthError(int /*subchid*/, size_t /*announced_xpad_len*/, size_t /*xpad_len*/) {
	fprintf(stderr, "\x1B[31m" "[X-PAD len]" "\x1B[0m" " ");
}


// --- MOTDirectoryDecoderObserver (player thread) -----------------------------------------------------------------
void EDIScopeQt::SPIObjectCompleted(const MOT_DIR_OBJECT& info, const std::vector<uint8_t>& data) {
	// ETSI TS 102 371 table 11: ContentSubType 0 = Service Information, 1 = Programme Information,
	// 2 = Group Information
	switch(info.content_sub_type) {
	case 0: {
		SPI_SERVICE_INFORMATION si;
		if(SPIDecoder::DecodeServiceInformation(data, si))
			PostFromEngine([this, si]() {
				spi_info = si;
				ArchiveSPILogos();
				if(spi_window->isVisible())
					spi_window->Update(spi_info, spi_logo_data);
			});
		break;
	}
	case 1: {
		SPI_SCHEDULE schedule;
		if(SPIDecoder::DecodeSchedule(data, schedule)) {
			// some encoders don't embed a <scope><serviceScope> in the schedule itself - fall
			// back to the MOT ScopeID parameter to still know which service this is for
			if(!schedule.has_scope_service)
				schedule.has_scope_service = SPIDecoder::DecodeScopeId(info.scope_id, schedule.ecc, schedule.eid, schedule.sid, schedule.sid_32bit, schedule.scids);
			// last resort: the ContentName convention
			if(!schedule.has_scope_service)
				schedule.has_scope_service = TryExtractSidFromLegacyContentName(info.content_name, schedule.sid, schedule.scids);

			SPIDecoder::DecodeScopeTime(info.scope_start, schedule.scope_start);
			SPIDecoder::DecodeScopeTime(info.scope_end, schedule.scope_end);
			// fall back to the first programme with a time, if the MOT ScopeStart parameter is missing
			if(!schedule.scope_start.valid)
				for(const SPI_PROGRAMME& p : schedule.programmes)
					if(p.time.valid) {
						schedule.scope_start = p.time;
						break;
					}

			PostFromEngine([this, schedule]() {
				if(schedule.has_scope_service) {
					spi_schedules[std::make_pair(schedule.sid, SPIDecoder::FormatDate(schedule.scope_start))] = schedule;
				}
				if(spi_window->isVisible())
					spi_window->UpdateSchedule(schedule);
			});
		}
		break;
	}
	case 2: {
		SPI_GROUP_INFORMATION gi;
		if(SPIDecoder::DecodeGroupInformation(data, gi))
			PostFromEngine([this, gi]() {
				spi_group_info = gi;
				ArchiveSPILogos();
				if(spi_window->isVisible())
					spi_window->UpdateGroupInformation(spi_group_info, spi_logo_data);
			});
		break;
	}
	}
}

void EDIScopeQt::SPIOtherObjectCompleted(const MOT_DIR_OBJECT& info, const std::vector<uint8_t>& data) {
	// expected: a service/ensemble logo (ContentType=image, JFIF or PNG)
	if(info.content_type != MOT_FILE::CONTENT_TYPE_IMAGE)
		return;

	std::string content_name = info.content_name;
	PostFromEngine([this, content_name, data]() {
		spi_logo_data[content_name] = data;
		ArchiveSPILogos();
		if(spi_window->isVisible()) {
			spi_window->Update(spi_info, spi_logo_data);
			spi_window->UpdateGroupInformation(spi_group_info, spi_logo_data);	// groups can have logos too
		}
	});
}
