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

#ifndef EDISCOPE_QT_WATERMARK_H_
#define EDISCOPE_QT_WATERMARK_H_

#include <stdint.h>
#include <deque>
#include <mutex>
#include <atomic>
#include <utility>
#include <vector>

#include <QLabel>
#include <QObject>
#include <QPlainTextEdit>
#include <QProcess>
#include <QStringList>
#include <QTableWidget>
#include <QTimer>
#include <QWidget>

#include "ensemble_player.h"
#include "ediscope_qt_tool_window.h"


// A profile the decoder offers: a watermark is only found by a decoder set to the profile it was
// made with, so one has to be chosen. The decoder lists them in its "hello"; EDIScope passes the
// name back on its command line and shows the key only to help an operator recognise one.
struct WATERMARK_PROFILE {
	QString name;
	uint32_t key = 0;
	QString Text() const {return QString("%1 (key %2)").arg(name).arg(key);}
};

// --- EDIScopeQtWatermarkProbe -----------------------------------------------------------------
// checks that a program is a watermark decoder EDIScope can use: started as for a stream
// (48 kHz stereo), its first line must be a "hello" of the protocol supported, within 5 s - then
// it is stopped (its input closed). The "hello" is also where the profiles it offers are read, so
// this runs before one has been chosen
class EDIScopeQtWatermarkProbe : public QObject {
	Q_OBJECT
private:
	QProcess *process;
	QTimer timeout;
	QByteArray stdout_buffer;
	QString stderr_last;
	void Finish(bool ok, const QString& text, const QList<WATERMARK_PROFILE>& profiles = {});
	void ReadOutput();
public:
	EDIScopeQtWatermarkProbe(QObject *parent = nullptr);

	// a check running is abandoned first; the result comes later, always (Finished)
	void Start(const QString& program);
	void Cancel();
	bool IsRunning() const {return process != nullptr;}
signals:
	// ok: "ediscope-wm 2.0.0 (protocol 2)" and what it offers - else what is wrong
	void Finished(bool ok, const QString& text, const QList<WATERMARK_PROFILE>& profiles);
};

// stops a decoder program: its input closed, killed if it doesn't exit within 2 s - either way
// deleted once it is gone. Nothing it still says is listened to by receiver
void StopWatermarkProcess(QProcess *process, QObject *receiver);


// --- EDIScopeQtWatermarkDecoder -----------------------------------------------------------------
// the audio watermark of the service played, decoded by an external program - not part of
// EDIScope - set in the settings: it is fed the audio on its standard input and reports what it
// finds on its standard output (see doc/watermark-decoder.md). Without a program set, nothing is
// ever started. Lives on the UI thread; the audio comes from the decoding thread (AudioTap), queued
// and written to the program from the UI thread
class EDIScopeQtWatermarkDecoder : public QObject, public AudioTap {
	Q_OBJECT
public:
	// IDLE: no service played (or no program set); STARTING: started, its "hello" not received
	// yet; FAILED: the program couldn't start, stopped, or misbehaved (see Error) - started again
	// after a while; the others as reported by the program
	enum class State {IDLE, STARTING, SEARCHING, OK, WEAK, NONE, FAILED};

	struct STATUS {
		double level = -1;			// 0..1, -1: unknown
		double score = -1;			// the decoder's own measure behind it, its own scale; -1: unknown
		bool drift_known = false;
		double drift_ppm = 0;
	};
	struct FRAME {
		int64_t received_ms;		// system clock, when reported
		bool pc_known;
		int64_t pc_ms;				// system clock, when its start was played
		uint32_t id;
		QString id_text;
		int64_t counter;
		bool time_known;
		int64_t time_ms;			// the time it carries (ms since the epoch, UTC)
		double score;				// the decoder's measure for this one; -1: unknown
		bool symbol_ppm_known;
		double symbol_ppm;			// the symbol rate it was read at, against nominal
		bool OffsetKnown() const {return pc_known && time_known;}
		int64_t OffsetMs() const {return pc_ms - time_ms;}
	};
	typedef std::deque<std::pair<int64_t, double>> level_history_t;	// (steady clock ms, level), oldest first

	static const int PROTOCOL = 2;			// the interface version supported
	static const size_t MAX_FRAMES = 500;	// kept
private:
	// --- audio, from the decoding thread ---
	struct CHUNK {
		bool start;					// a new stream: rate and channels
		int rate;
		int channels;
		std::vector<int16_t> samples;
		int64_t pc_ms;				// system clock, when handed over (played)
	};
	std::atomic<bool> enabled;		// a program set, and checked: the audio is queued
	std::mutex queue_mutex;
	std::deque<CHUNK> queue;
	size_t queued_samples;
	int queue_channels;
	int queue_rate;
	bool queue_overflow;			// the UI thread stalled: the stream has a gap, restarted
	QTimer drain_timer;
	void Drain();

	// --- the program ---
	QString program;
	// checked when set (see EDIScopeQtWatermarkProbe): only a program that passed it is ever
	// started for a stream, and only then is anything about the watermark shown
	enum class Check {NONE, RUNNING, OK, FAILED};
	Check check;
	QString check_text;				// the program's name/version, or why the check failed
	QList<WATERMARK_PROFILE> offered;	// what the program said it can look for, from its check
	QString profile;				// the one chosen - empty: nothing is decoded
	EDIScopeQtWatermarkProbe *probe;
	void CheckDone(bool ok, const QString& text, const QList<WATERMARK_PROFILE>& profiles);
	QString service;				// played - empty: none
	bool waiting_start;				// a stream start expected: audio until then dropped
	bool stream_known;
	int rate;
	int channels;
	QProcess *process;
	bool hello_received;
	bool fatal;						// not started again until the service or the program changes
	QTimer hello_timer;
	QTimer restart_timer;
	int restart_delay_s;
	int64_t started_steady_ms;
	int64_t samples_written;		// sample frames, since the program started
	std::deque<std::pair<int64_t, int64_t>> checkpoints;	// (sample frame, system clock ms), oldest first
	QByteArray stdout_buffer;
	QByteArray stderr_buffer;
	QStringList stderr_lines;

	void BeginAudio();	// take the audio again, as if the stream started now
	void StopAudio();
	void StartProcess();
	void StopProcess();
	void Fail(const QString& reason, bool restart);
	void ScheduleRestart();
	void ReadOutput();
	void ReadErrors();
	void HandleEvent(const QByteArray& line);
	bool PCTimeAt(int64_t sample, int64_t& pc_ms) const;
	void ResetInfo();

	// --- what is known ---
	State state;
	QString error;					// why FAILED, or the program's last "error" event
	int64_t error_ms;				// system clock
	QString decoder_name;
	QString decoder_version;
	QString decoder_engine;		// what does the decoding inside it, for diagnosis - may be empty
	int decoder_protocol;
	STATUS status;
	std::deque<FRAME> frames;		// oldest first
	level_history_t level_history;
public:
	EDIScopeQtWatermarkDecoder(QObject *parent = nullptr);
	~EDIScopeQtWatermarkDecoder();

	// AudioTap (decoding thread)
	void TapStartAudio(int samplerate, int channels) override;
	void TapPutAudio(const int16_t *samples, size_t count) override;

	// the program - empty: none; the one running (if any) stopped right away. It is checked
	// first (again, if the same as before but its check failed): until it passed, nothing is
	// started, nothing shown
	void SetProgram(const QString& program);
	QString Program() const {return program;}
	// a program set, and checked: the watermark is shown
	bool IsEnabled() const {return check == Check::OK;}
	bool IsChecking() const {return check == Check::RUNNING;}
	bool CheckFailed() const {return check == Check::FAILED;}
	QString CheckText() const {return check_text;}

	// The profile looked for: a watermark is only found by the one it was made with, so until it is
	// chosen nothing is decoded - the program is never started, and no audio is taken. The names
	// the program offers come from its check, so they are known before anything is chosen.
	void SetProfile(const QString& profile);
	QString Profile() const {return profile;}
	const QList<WATERMARK_PROFILE>& OfferedProfiles() const {return offered;}
	bool IsReady() const {return check == Check::OK && !profile.isEmpty();}

	// the service played (its label) - empty: none. Its audio's start (TapStartAudio) starts the
	// program
	void SetService(const QString& service);
	QString Service() const {return service;}

	State GetState() const {return state;}
	const STATUS& Status() const {return status;}
	const std::deque<FRAME>& Frames() const {return frames;}
	const level_history_t& LevelHistory() const {return level_history;}
	// steady clock ms of the current analysis start (set on each process start), 0 while never started
	int64_t AnalysisStartMs() const {return started_steady_ms;}
	QString Error() const {return error;}
	int64_t ErrorMs() const {return error_ms;}
	QStringList StderrLines() const {return stderr_lines;}
	// "ediscope-wm 0.1.0 (protocol 1)" - empty while unknown
	QString DecoderText() const;
	// the stream decoded: "48000 Hz, 2 channels" - empty: none
	QString StreamText() const;

	// the indicator: its look (see EDIScopeQtToolIcon::State) and what it says
	EDIScopeQtToolIcon::StateKind Severity() const;
	QString StateText() const;			// "OK", "weak", "searching", ...
	QStringList Warnings() const;		// what makes an OK watermark a warning: inverted polarity, ...
	// the last frame decoded (nullptr: none)
	const FRAME* LastFrame() const {return frames.empty() ? nullptr : &frames.back();}

	static QString OffsetText(int64_t offset_ms);	// "+2.35 s"
signals:
	void Changed();
};


// --- EDIScopeQtWatermarkGraph -----------------------------------------------------------------
// the watermark level over the last 5 minutes, from now (left), on the history time axis (see
// EDIScopeQtHistoryAxis), each message decoded as a marker above it
class EDIScopeQtWatermarkGraph : public QWidget {
	Q_OBJECT
private:
	EDIScopeQtWatermarkDecoder::level_history_t history;
	std::vector<int64_t> markers;	// steady clock ms of each message decoded
	int64_t now_ms;
	int64_t start_ms;	// steady clock ms of the analysis start, marked by a moving vertical line; 0 none
protected:
	void paintEvent(QPaintEvent *event) override;
public:
	EDIScopeQtWatermarkGraph(QWidget *parent = nullptr);
	void SetData(const EDIScopeQtWatermarkDecoder::level_history_t& history, const std::vector<int64_t>& markers, int64_t now_ms, int64_t start_ms);
	QSize sizeHint() const override {return QSize(600, 180);}
};


// --- EDIScopeQtWatermarkWindow -----------------------------------------------------------------
// what the watermark decoder found for the service played: its ID, the time it carries and its
// offset to the PC clock, its level over time, and every message decoded
class EDIScopeQtWatermarkWindow : public EDIScopeQtToolWindow {
	Q_OBJECT
private:
	EDIScopeQtWatermarkDecoder *decoder;
	QLabel *state_icon;
	QLabel *id_label;
	QLabel *state_label;
	QLabel *details_label;
	EDIScopeQtWatermarkGraph *graph;
	QTableWidget *frames_view;
	size_t frames_shown;
	int64_t frames_shown_first;		// received_ms of the oldest one shown (the list changed: rebuilt)
	QLabel *decoder_label;
	QPlainTextEdit *stderr_view;
	QTimer refresh_timer;

	void Refresh();
	void FillFrames();
protected:
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;
public:
	EDIScopeQtWatermarkWindow(QWidget *main_window, EDIScopeQtWatermarkDecoder *decoder);

	// re-colours what was coloured when filled, after a theme change
	void ApplyTheme() {frames_shown = 0; if(isVisible()) Refresh();}
};

#endif /* EDISCOPE_QT_WATERMARK_H_ */
