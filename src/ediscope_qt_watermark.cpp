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

#include "ediscope_qt_watermark.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include <QDateTime>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPainterPath>
#include <QSplitter>
#include <QTimeZone>
#include <QVBoxLayout>

#include "ediscope_qt_history_axis.h"
#include "ediscope_qt_theme.h"


static int64_t SystemNowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

static int64_t SteadyNowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// the queue may hold this much audio before the UI thread is considered stalled
static const int QUEUE_MAX_S = 30;
// the program may lag this much behind before it is restarted (see doc/watermark-decoder.md)
static const int BACKLOG_MAX_S = 10;
static const int HELLO_TIMEOUT_MS = 5000;
static const int STOP_TIMEOUT_MS = 2000;
static const int RESTART_DELAY_MAX_S = 60;
// a program that ran this long before failing is started again after the shortest delay
static const int64_t RESTART_RESET_MS = 60 * 1000;
// how far back a message may be reported (frames combined): the sample/time pairs kept
static const int64_t CHECKPOINTS_KEPT_MS = 20 * 60 * 1000;
static const int64_t LEVEL_HISTORY_MS = 5 * 60 * 1000;
// in WEAK state, how recent a message must be to say some are being missed rather than none read
static const int64_t WEAK_READ_RECENT_MS = 30 * 1000;
static const int STDERR_LINES_KEPT = 20;
static const int LINE_MAX_BYTES = 64 * 1024;

// what turns an OK watermark into a warning
static const double DRIFT_WARNING_PPM = 100;


// --- EDIScopeQtWatermarkProbe -----------------------------------------------------------------
void StopWatermarkProcess(QProcess *process, QObject *receiver) {
	process->disconnect(receiver);
	if(process->state() == QProcess::NotRunning) {
		process->deleteLater();
		return;
	}
	QObject::connect(process, &QProcess::finished, process, &QObject::deleteLater);
	process->closeWriteChannel();
	QTimer::singleShot(STOP_TIMEOUT_MS, process, [process]() {
		if(process->state() != QProcess::NotRunning)
			process->kill();
	});
}

EDIScopeQtWatermarkProbe::EDIScopeQtWatermarkProbe(QObject *parent) : QObject(parent), process(nullptr) {
	timeout.setSingleShot(true);
	connect(&timeout, &QTimer::timeout, this, [this]() {
		Finish(false, QString("No \"hello\" within %1 s").arg(HELLO_TIMEOUT_MS / 1000));
	});
}

void EDIScopeQtWatermarkProbe::Cancel() {
	timeout.stop();
	if(process) {
		StopWatermarkProcess(process, this);
		process = nullptr;
	}
}

void EDIScopeQtWatermarkProbe::Finish(bool ok, const QString& text, const QList<WATERMARK_PROFILE>& profiles) {
	Cancel();
	emit Finished(ok, text, profiles);
}

// the profiles a "hello" offers, in the order it gives them; those without a name are skipped
static QList<WATERMARK_PROFILE> ProfilesOf(const QJsonObject& hello) {
	QList<WATERMARK_PROFILE> profiles;
	for(const QJsonValue& value : hello.value("profiles").toArray()) {
		WATERMARK_PROFILE profile;
		profile.name = value.toObject().value("name").toString();
		profile.key = (uint32_t) value.toObject().value("key").toDouble();
		if(!profile.name.isEmpty())
			profiles.append(profile);
	}
	return profiles;
}

void EDIScopeQtWatermarkProbe::Start(const QString& program) {
	Cancel();
	stdout_buffer.clear();
	stderr_last.clear();

	// what can be told without starting it - the result still comes later, as for any other
	QFileInfo info(program);
	QString wrong;
	if(!info.exists())
		wrong = "This file doesn't exist";
	else if(!info.isFile() || !info.isExecutable())
		wrong = "This file isn't a program (not executable)";
	if(!wrong.isEmpty()) {
		QTimer::singleShot(0, this, [this, wrong]() {emit Finished(false, wrong, {});});
		return;
	}

	process = new QProcess(this);
	process->setProgram(program);
	process->setArguments({"--rate", "48000", "--channels", "2"});
	connect(process, &QProcess::readyReadStandardOutput, this, &EDIScopeQtWatermarkProbe::ReadOutput);
	connect(process, &QProcess::readyReadStandardError, this, [this]() {
		QStringList lines = QString::fromUtf8(process->readAllStandardError()).split('\n', Qt::SkipEmptyParts);
		if(!lines.isEmpty())
			stderr_last = lines.last().trimmed();
	});
	connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
		if(e == QProcess::FailedToStart)
			Finish(false, "It could not be started: " + process->errorString());
	});
	connect(process, &QProcess::finished, this, [this](int exit_code, QProcess::ExitStatus exit_status) {
		ReadOutput();
		if(!process)	// done with what it said last
			return;
		QString why = exit_status == QProcess::CrashExit ? QString("It crashed") : QString("It stopped (exit code %1)").arg(exit_code);
		Finish(false, why + " without a \"hello\"" + (stderr_last.isEmpty() ? QString() : ": " + stderr_last));
	});
	timeout.start(HELLO_TIMEOUT_MS);
	process->start(QIODevice::ReadWrite);
}

void EDIScopeQtWatermarkProbe::ReadOutput() {
	if(!process)
		return;
	stdout_buffer += process->readAllStandardOutput();
	int newline;
	while((newline = stdout_buffer.indexOf('\n')) != -1) {
		QByteArray line = stdout_buffer.left(newline).trimmed();
		stdout_buffer.remove(0, newline + 1);
		if(line.isEmpty())
			continue;

		// the first line: the hello, or it isn't a decoder EDIScope can use
		QJsonObject hello = QJsonDocument::fromJson(line).object();
		if(hello.value("type").toString() != "hello") {
			Finish(false, "Its first line isn't a \"hello\": " + QString::fromUtf8(line.left(80)));
			return;
		}
		int protocol = hello.value("protocol").toInt();
		QString text = QString("%1 %2 (protocol %3)").arg(hello.value("name").toString(), hello.value("version").toString()).arg(protocol).simplified();
		if(protocol != EDIScopeQtWatermarkDecoder::PROTOCOL)
			Finish(false, QString("%1 - EDIScope speaks protocol %2: update one of them").arg(text).arg(EDIScopeQtWatermarkDecoder::PROTOCOL));
		else
			Finish(true, text, ProfilesOf(hello));
		return;
	}
	if(stdout_buffer.size() > LINE_MAX_BYTES)
		Finish(false, "Its first line is longer than 64 kB");
}


// --- EDIScopeQtWatermarkDecoder -----------------------------------------------------------------
EDIScopeQtWatermarkDecoder::EDIScopeQtWatermarkDecoder(QObject *parent) : QObject(parent),
		enabled(false), queued_samples(0), queue_channels(1), queue_rate(0), queue_overflow(false),
		check(Check::NONE), probe(nullptr), waiting_start(true), stream_known(false), rate(0), channels(0), process(nullptr), hello_received(false), fatal(false),
		restart_delay_s(1), started_steady_ms(0), samples_written(0), state(State::IDLE), error_ms(0), decoder_protocol(0) {
	probe = new EDIScopeQtWatermarkProbe(this);
	connect(probe, &EDIScopeQtWatermarkProbe::Finished, this, &EDIScopeQtWatermarkDecoder::CheckDone);

	drain_timer.setInterval(50);
	connect(&drain_timer, &QTimer::timeout, this, &EDIScopeQtWatermarkDecoder::Drain);

	hello_timer.setSingleShot(true);
	connect(&hello_timer, &QTimer::timeout, this, [this]() {
		Fail(QString("No \"hello\" from the decoder within %1 s").arg(HELLO_TIMEOUT_MS / 1000), true);
	});

	restart_timer.setSingleShot(true);
	connect(&restart_timer, &QTimer::timeout, this, [this]() {
		if(IsReady() && !service.isEmpty() && stream_known && !fatal)
			StartProcess();
	});
}

EDIScopeQtWatermarkDecoder::~EDIScopeQtWatermarkDecoder() {
	// only the programs started here: each is a child of this object, killed if still running
	for(QProcess *p : findChildren<QProcess*>()) {
		p->disconnect(this);
		if(p->state() != QProcess::NotRunning) {
			p->kill();
			p->waitForFinished(1000);
		}
	}
}

void EDIScopeQtWatermarkDecoder::TapStartAudio(int samplerate, int channels) {
	std::lock_guard<std::mutex> lock(queue_mutex);
	// the format kept even without a program: one set later on decodes the stream playing
	queue_channels = std::max(1, channels);
	queue_rate = samplerate;
	if(!enabled)
		return;
	CHUNK chunk;
	chunk.start = true;
	chunk.rate = samplerate;
	chunk.channels = channels;
	chunk.pc_ms = SystemNowMs();
	queue.push_back(std::move(chunk));
}

void EDIScopeQtWatermarkDecoder::TapPutAudio(const int16_t *samples, size_t count) {
	if(!enabled || count == 0)
		return;
	std::lock_guard<std::mutex> lock(queue_mutex);
	if(queue_rate > 0 && queued_samples + count > (size_t) QUEUE_MAX_S * queue_rate * queue_channels) {
		// nobody takes the audio: a gap, the program started again (see Drain)
		queue.clear();
		queued_samples = 0;
		queue_overflow = true;
		return;
	}
	CHUNK chunk;
	chunk.start = false;
	chunk.rate = 0;
	chunk.channels = 0;
	chunk.samples.assign(samples, samples + count);
	chunk.pc_ms = SystemNowMs();
	queued_samples += count;
	queue.push_back(std::move(chunk));
}

void EDIScopeQtWatermarkDecoder::Drain() {
	std::deque<CHUNK> chunks;
	bool overflow;
	{
		std::lock_guard<std::mutex> lock(queue_mutex);
		chunks.swap(queue);
		queued_samples = 0;
		overflow = queue_overflow;
		queue_overflow = false;
	}

	if(overflow && process) {
		Fail("Audio could not be handed to the decoder fast enough: a gap in the stream", true);
		return;
	}

	for(CHUNK& chunk : chunks) {
		if(chunk.start) {
			waiting_start = false;
			// the same format again (the audio decoder re-initialised): the same stream goes on
			if(stream_known && chunk.rate == rate && chunk.channels == channels && (process || restart_timer.isActive() || fatal))
				continue;
			stream_known = true;
			rate = chunk.rate;
			channels = std::max(1, chunk.channels);
			if(service.isEmpty() || !IsReady())
				continue;
			// a new stream: a new program
			StopProcess();
			fatal = false;
			restart_timer.stop();
			restart_delay_s = 1;
			StartProcess();
			continue;
		}

		if(waiting_start || !process || chunk.samples.empty())
			continue;

		process->write((const char*) chunk.samples.data(), (qint64) (chunk.samples.size() * sizeof(int16_t)));
		checkpoints.emplace_back(samples_written, chunk.pc_ms);
		samples_written += chunk.samples.size() / channels;
	}

	// the sample/time pairs of the messages that may still be reported
	int64_t now = SystemNowMs();
	while(checkpoints.size() > 1 && now - checkpoints[1].second > CHECKPOINTS_KEPT_MS)
		checkpoints.pop_front();

	if(process && process->bytesToWrite() > (qint64) BACKLOG_MAX_S * rate * channels * (qint64) sizeof(int16_t))
		Fail(QString("The decoder is more than %1 s behind the audio: restarted").arg(BACKLOG_MAX_S), true);
}

void EDIScopeQtWatermarkDecoder::SetProgram(const QString& program) {
	// the same again: checked again only if its check failed (e.g. installed since)
	if(program == this->program && check != Check::FAILED)
		return;
	StopProcess();
	restart_timer.stop();
	restart_delay_s = 1;
	fatal = false;
	this->program = program;
	ResetInfo();

	// nothing taken from the audio until the program passed its check
	StopAudio();
	check_text.clear();
	offered.clear();
	if(program.isEmpty()) {
		probe->Cancel();
		check = Check::NONE;
	} else {
		check = Check::RUNNING;
		probe->Start(program);
	}
	emit Changed();
}

void EDIScopeQtWatermarkDecoder::StopAudio() {
	enabled = false;
	drain_timer.stop();
	std::lock_guard<std::mutex> lock(queue_mutex);
	queue.clear();
	queued_samples = 0;
}

void EDIScopeQtWatermarkDecoder::BeginAudio() {
	// a service playing already: its stream decoded from now on, as if it started now
	{
		std::lock_guard<std::mutex> lock(queue_mutex);
		queue.clear();
		queued_samples = 0;
		if(queue_rate > 0) {
			CHUNK chunk;
			chunk.start = true;
			chunk.rate = queue_rate;
			chunk.channels = queue_channels;
			chunk.pc_ms = SystemNowMs();
			queue.push_back(std::move(chunk));
		}
	}
	waiting_start = true;
	stream_known = false;
	enabled = true;
	drain_timer.start();
}

// the profile looked for: the decoder is started again for it, as the interface requires
void EDIScopeQtWatermarkDecoder::SetProfile(const QString& profile) {
	if(profile == this->profile)
		return;
	StopProcess();
	restart_timer.stop();
	restart_delay_s = 1;
	fatal = false;
	this->profile = profile;
	ResetInfo();
	if(IsReady())
		BeginAudio();
	else
		StopAudio();
	emit Changed();
}

void EDIScopeQtWatermarkDecoder::CheckDone(bool ok, const QString& text, const QList<WATERMARK_PROFILE>& profiles) {
	check = ok ? Check::OK : Check::FAILED;
	check_text = text;
	offered = ok ? profiles : QList<WATERMARK_PROFILE>();
	// a profile this program doesn't offer cannot be looked for: it has to be chosen again
	if(!profile.isEmpty()) {
		bool known = false;
		for(const WATERMARK_PROFILE& p : offered)
			known = known || p.name == profile;
		if(!known)
			profile.clear();
	}
	if(IsReady())
		BeginAudio();
	emit Changed();
}

void EDIScopeQtWatermarkDecoder::SetService(const QString& service) {
	StopProcess();
	restart_timer.stop();
	restart_delay_s = 1;
	fatal = false;
	this->service = service;
	// the audio of the service before dropped: the next stream starts with its own start
	waiting_start = true;
	stream_known = false;
	{
		std::lock_guard<std::mutex> lock(queue_mutex);
		queue.clear();
		queued_samples = 0;
		queue_overflow = false;
		queue_rate = 0;	// the format of the next stream: told by its start
	}
	ResetInfo();
	emit Changed();
}

void EDIScopeQtWatermarkDecoder::ResetInfo() {
	state = State::IDLE;
	error.clear();
	error_ms = 0;
	status = STATUS();
	frames.clear();
	level_history.clear();
	stderr_lines.clear();
	decoder_name.clear();
	decoder_version.clear();
	decoder_protocol = 0;
}

void EDIScopeQtWatermarkDecoder::StartProcess() {
	StopProcess();

	process = new QProcess(this);
	process->setProgram(program);
	process->setArguments({"--profile", profile, "--rate", QString::number(rate), "--channels", QString::number(channels)});
	connect(process, &QProcess::readyReadStandardOutput, this, &EDIScopeQtWatermarkDecoder::ReadOutput);
	connect(process, &QProcess::readyReadStandardError, this, &EDIScopeQtWatermarkDecoder::ReadErrors);
	connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
		if(e == QProcess::FailedToStart)
			Fail("The decoder could not be started: " + process->errorString(), true);
	});
	QProcess *p = process;
	connect(process, &QProcess::finished, this, [this, p](int exit_code, QProcess::ExitStatus exit_status) {
		ReadErrors();
		ReadOutput();
		if(process != p)	// stopped by what it said last
			return;
		if(exit_status == QProcess::CrashExit)
			Fail("The decoder crashed", true);
		else
			Fail(QString("The decoder stopped (exit code %1)").arg(exit_code), true);
	});

	hello_received = false;
	samples_written = 0;
	checkpoints.clear();
	stdout_buffer.clear();
	stderr_buffer.clear();
	stderr_lines.clear();
	decoder_name.clear();
	decoder_version.clear();
	decoder_protocol = 0;
	status = STATUS();
	state = State::STARTING;
	started_steady_ms = SteadyNowMs();
	hello_timer.start(HELLO_TIMEOUT_MS);
	process->start(QIODevice::ReadWrite);
	emit Changed();
}

void EDIScopeQtWatermarkDecoder::StopProcess() {
	hello_timer.stop();
	if(!process)
		return;
	StopWatermarkProcess(process, this);
	process = nullptr;
}

void EDIScopeQtWatermarkDecoder::Fail(const QString& reason, bool restart) {
	bool ran_long = process && SteadyNowMs() - started_steady_ms >= RESTART_RESET_MS;
	StopProcess();
	state = State::FAILED;
	error = reason;
	error_ms = SystemNowMs();
	if(ran_long)
		restart_delay_s = 1;
	if(restart)
		ScheduleRestart();
	else
		fatal = true;
	emit Changed();
}

void EDIScopeQtWatermarkDecoder::ScheduleRestart() {
	if(!IsReady() || service.isEmpty() || !stream_known)
		return;
	restart_timer.start(restart_delay_s * 1000);
	restart_delay_s = std::min(RESTART_DELAY_MAX_S, restart_delay_s * 2);
}

void EDIScopeQtWatermarkDecoder::ReadOutput() {
	if(!process)
		return;
	QProcess *p = process;
	stdout_buffer += p->readAllStandardOutput();
	int newline;
	while((newline = stdout_buffer.indexOf('\n')) != -1) {
		QByteArray line = stdout_buffer.left(newline).trimmed();
		stdout_buffer.remove(0, newline + 1);
		if(!line.isEmpty())
			HandleEvent(line);
		if(process != p)	// stopped by what it said
			return;
	}
	if(stdout_buffer.size() > LINE_MAX_BYTES)
		Fail("The decoder sent a line longer than 64 kB", true);
}

void EDIScopeQtWatermarkDecoder::ReadErrors() {
	if(!process)
		return;
	stderr_buffer += process->readAllStandardError();
	int newline;
	bool changed = false;
	while((newline = stderr_buffer.indexOf('\n')) != -1) {
		QString line = QString::fromUtf8(stderr_buffer.left(newline)).trimmed();
		stderr_buffer.remove(0, newline + 1);
		if(line.isEmpty())
			continue;
		stderr_lines << line;
		changed = true;
	}
	if(stderr_buffer.size() > LINE_MAX_BYTES)
		stderr_buffer.clear();
	while(stderr_lines.size() > STDERR_LINES_KEPT)
		stderr_lines.removeFirst();
	if(changed)
		emit Changed();
}

bool EDIScopeQtWatermarkDecoder::PCTimeAt(int64_t sample, int64_t& pc_ms) const {
	if(checkpoints.empty() || rate <= 0 || sample < checkpoints.front().first)
		return false;
	// the last part written that starts at or before the sample
	auto it = std::upper_bound(checkpoints.begin(), checkpoints.end(), sample,
			[](int64_t s, const std::pair<int64_t, int64_t>& cp) {return s < cp.first;});
	--it;
	pc_ms = it->second + (int64_t) std::llround((sample - it->first) * 1000.0 / rate);
	return true;
}

void EDIScopeQtWatermarkDecoder::HandleEvent(const QByteArray& line) {
	QJsonParseError parse_error;
	QJsonDocument doc = QJsonDocument::fromJson(line, &parse_error);
	if(!doc.isObject())
		return;	// not an event: ignored (unknown content must not break anything)
	QJsonObject event = doc.object();
	QString type = event.value("type").toString();

	auto number = [&event](const char *name, double& value) {
		QJsonValue v = event.value(name);
		if(!v.isDouble())
			return false;
		value = v.toDouble();
		return true;
	};

	if(type == "hello") {
		hello_timer.stop();
		hello_received = true;
		decoder_name = event.value("name").toString();
		decoder_version = event.value("version").toString();
		decoder_protocol = event.value("protocol").toInt();
		decoder_engine = event.value("engine").toString();
		QList<WATERMARK_PROFILE> said = ProfilesOf(event);
		if(!said.isEmpty())
			offered = said;	// the program may have been replaced since its check
		if(decoder_protocol != PROTOCOL) {
			Fail(QString("The decoder speaks protocol %1, EDIScope protocol %2: update one of them").arg(decoder_protocol).arg(PROTOCOL), false);
			return;
		}
		state = State::SEARCHING;
		emit Changed();
		return;
	}
	if(!hello_received)
		return;	// nothing counts before it

	if(type == "status") {
		QString s = event.value("state").toString();
		if(s == "ok")
			state = State::OK;
		else if(s == "weak")
			state = State::WEAK;
		else if(s == "none")
			state = State::NONE;
		else
			state = State::SEARCHING;

		STATUS st;
		double v;
		if(number("level", v))
			st.level = v;
		if(number("score", v))
			st.score = v;
		if(number("drift_ppm", v)) {
			st.drift_known = true;
			st.drift_ppm = v;
		}
		status = st;

		int64_t now = SteadyNowMs();
		if(st.level >= 0)
			level_history.emplace_back(now, st.level);
		while(!level_history.empty() && now - level_history.front().first > LEVEL_HISTORY_MS)
			level_history.pop_front();
		emit Changed();
		return;
	}

	if(type == "frame") {
		FRAME frame;
		frame.received_ms = SystemNowMs();
		double sample = -1;
		frame.pc_known = number("sample", sample) && sample >= 0 && PCTimeAt((int64_t) sample, frame.pc_ms);
		if(!frame.pc_known)
			frame.pc_ms = 0;
		double v = 0;
		frame.id = number("id", v) ? (uint32_t) v : 0;
		frame.id_text = event.value("id_text").toString();
		if(frame.id_text.isEmpty())
			frame.id_text = QString::number(frame.id);
		frame.counter = number("counter", v) ? (int64_t) v : -1;
		QDateTime time = QDateTime::fromString(event.value("time").toString(), Qt::ISODateWithMs);
		frame.time_known = time.isValid();
		frame.time_ms = frame.time_known ? time.toMSecsSinceEpoch() : 0;
		frame.score = number("score", v) ? v : -1;
		frame.symbol_ppm_known = number("symbol_ppm", v);
		frame.symbol_ppm = frame.symbol_ppm_known ? v : 0;
		frames.push_back(frame);
		while(frames.size() > MAX_FRAMES)
			frames.pop_front();
		// it runs as it should: a later failure is retried soon
		restart_delay_s = 1;
		emit Changed();
		return;
	}

	if(type == "error") {
		error = event.value("message").toString();
		error_ms = SystemNowMs();
		emit Changed();
		return;
	}
}

QString EDIScopeQtWatermarkDecoder::DecoderText() const {
	if(decoder_name.isEmpty() && decoder_version.isEmpty())
		return QString();
	QString text = QString("%1 %2 (protocol %3)").arg(decoder_name.isEmpty() ? QString("decoder") : decoder_name, decoder_version).arg(decoder_protocol);
	if(!decoder_engine.isEmpty())
		text += ", engine " + decoder_engine;
	return text;
}

QString EDIScopeQtWatermarkDecoder::StreamText() const {
	if(!stream_known || service.isEmpty())
		return QString();
	return QString("%1 Hz, %2").arg(rate).arg(channels == 1 ? QString("mono") : QString("%1 channels").arg(channels));
}

QStringList EDIScopeQtWatermarkDecoder::Warnings() const {
	QStringList warnings;
	if(state != State::OK && state != State::WEAK)
		return warnings;
	if(state == State::WEAK) {
		// present, but the decoder is not reading every message, or only half of each
		const FRAME* last = frames.empty() ? nullptr : &frames.back();
		bool read_recently = last && SystemNowMs() - last->received_ms <= WEAK_READ_RECENT_MS;
		warnings << (read_recently ? "weak: messages are being missed"
			: "weak: present, not decoded yet");
	}
	if(status.drift_known && std::fabs(status.drift_ppm) > DRIFT_WARNING_PPM)
		warnings << QString("audio clock drift %1 ppm").arg(status.drift_ppm, 0, 'f', 0);
	return warnings;
}

EDIScopeQtToolIcon::StateKind EDIScopeQtWatermarkDecoder::Severity() const {
	using K = EDIScopeQtToolIcon::StateKind;
	switch(state) {
	case State::OK:
	case State::WEAK:
		return Warnings().isEmpty() ? K::OK : K::WARNING;
	case State::NONE:
	case State::FAILED:
		return K::FAULT;
	default:
		return K::OFF;
	}
}

QString EDIScopeQtWatermarkDecoder::StateText() const {
	switch(state) {
	case State::IDLE:		return program.isEmpty() ? "no decoder set"
									: profile.isEmpty() ? "no profile chosen" : "no service played";
	case State::STARTING:	return "starting";
	case State::SEARCHING:	return "searching";
	case State::OK:			return "present";
	case State::WEAK:		return "weak";
	case State::NONE:		return "none found";
	case State::FAILED:		return "decoder error";
	}
	return QString();
}

QString EDIScopeQtWatermarkDecoder::OffsetText(int64_t offset_ms) {
	double s = offset_ms / 1000.0;
	if(std::fabs(s) >= 3600 * 24)
		return QString("%1%2 d").arg(s < 0 ? "-" : "+").arg(std::fabs(s) / 86400, 0, 'f', 1);
	if(std::fabs(s) >= 600)
		return QString("%1%2 min").arg(s < 0 ? "-" : "+").arg(std::fabs(s) / 60, 0, 'f', 1);
	return QString("%1%2 s").arg(s < 0 ? "-" : "+").arg(std::fabs(s), 0, 'f', 2);
}


// --- EDIScopeQtWatermarkGraph -----------------------------------------------------------------
EDIScopeQtWatermarkGraph::EDIScopeQtWatermarkGraph(QWidget *parent) : QWidget(parent), now_ms(0), start_ms(0) {
	setMinimumHeight(150);
}

void EDIScopeQtWatermarkGraph::SetData(const EDIScopeQtWatermarkDecoder::level_history_t& history, const std::vector<int64_t>& markers, int64_t now_ms, int64_t start_ms) {
	this->history = history;
	this->markers = markers;
	this->now_ms = now_ms;
	this->start_ms = start_ms;
	update();
}

void EDIScopeQtWatermarkGraph::paintEvent(QPaintEvent* /*event*/) {
	QPainter painter(this);
	painter.fillRect(rect(), EDIScopeQtTheme::input_bg);

	QFont mono = EDIScopeQtTheme::MonoFont();
	QFontMetrics metrics(mono);
	painter.setFont(mono);

	const int marker_lane = 14;
	const int axis_width = metrics.horizontalAdvance("0.00") + 16;
	const int title_width = metrics.height() + 4;	// a rotated "Watermark level" label on the far left
	const int top = metrics.height() + 12 + marker_lane, bottom = metrics.height() + 10, right = 12;
	const QRect plot(title_width + axis_width, top, std::max(50, width() - title_width - axis_width - right), std::max(40, height() - top - bottom));
	EDIScopeQtHistoryAxis axis(plot, EDIScopeQtHistoryAxis::FIVE_MINUTES);

	// vertical scale: 0 to the highest level shown (at least 0.1), with a bit of room
	double max_v = 0.1;
	for(const std::pair<int64_t, double>& sample : history)
		if(now_ms - sample.first <= EDIScopeQtHistoryAxis::FIVE_MINUTES.span_ms)
			max_v = std::max(max_v, sample.second);
	double step = max_v * 1.1 > 0.5 ? 0.2 : max_v * 1.1 > 0.2 ? 0.1 : 0.05;
	max_v = std::ceil(max_v * 1.1 / step) * step;
	auto y_for = [&](double v) {return plot.bottom() - v / max_v * plot.height();};

	for(int i = 0; i * step <= max_v + step / 2; i++) {
		double v = i * step, gy = y_for(v);
		painter.setPen(EDIScopeQtTheme::border);
		painter.drawLine(QPointF(plot.left(), gy), QPointF(plot.right(), gy));
		painter.setPen(EDIScopeQtTheme::text_muted);
		painter.drawText(QRectF(title_width, gy - metrics.height() / 2.0, plot.left() - title_width - 6, metrics.height()), Qt::AlignRight | Qt::AlignVCenter, QString::number(v, 'f', 2));
	}
	axis.Draw(painter, metrics, width());

	// vertical axis title, read bottom-to-top on the far left
	painter.save();
	painter.setPen(EDIScopeQtTheme::text_muted);
	painter.translate(2 + metrics.ascent(), plot.center().y() + metrics.horizontalAdvance("Watermark level") / 2.0);
	painter.rotate(-90);
	painter.drawText(0, 0, "Watermark level");
	painter.restore();

	// the analysis start: a vertical line entering at "now" (left) and drifting right as it ages,
	// gone after 5 minutes - it shows from when the level started being tracked (time to lock)
	if(start_ms > 0) {
		int64_t age = now_ms - start_ms;
		if(age >= 0 && age <= EDIScopeQtHistoryAxis::FIVE_MINUTES.span_ms) {
			double x = axis.XForAge(age);
			painter.setPen(QPen(EDIScopeQtTheme::text_muted, 1.0, Qt::DashLine));
			painter.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
		}
	}

	// the level: joined from one status to the next, unless apart (no status for a while)
	QPainterPath line;
	bool first = true;
	int64_t prev = 0;
	for(const std::pair<int64_t, double>& sample : history) {
		int64_t age = now_ms - sample.first;
		if(age > EDIScopeQtHistoryAxis::FIVE_MINUTES.span_ms)
			continue;
		QPointF point(axis.XForAge(age), y_for(sample.second));
		if(first || sample.first - prev > 3000)
			line.moveTo(point);
		else
			line.lineTo(point);
		prev = sample.first;
		first = false;
	}
	painter.setRenderHint(QPainter::Antialiasing, true);
	painter.setPen(QPen(EDIScopeQtTheme::accent, 1.6));
	painter.setBrush(Qt::NoBrush);
	painter.drawPath(line);

	// the messages decoded, above the plot
	const double lane_y = plot.top() - marker_lane / 2.0;
	painter.setPen(QPen(EDIScopeQtTheme::text_strong, 1.2));
	painter.setBrush(QBrush(EDIScopeQtTheme::text_strong));
	for(int64_t marker : markers) {
		int64_t age = now_ms - marker;
		if(age < 0 || age > EDIScopeQtHistoryAxis::FIVE_MINUTES.span_ms)
			continue;
		double x = axis.XForAge(age);
		QPointF diamond[] = {{x, lane_y - 4.5}, {x + 4.5, lane_y}, {x, lane_y + 4.5}, {x - 4.5, lane_y}};
		painter.drawPolygon(diamond, 4);
	}
	painter.setRenderHint(QPainter::Antialiasing, false);

	if(history.empty()) {
		painter.setPen(EDIScopeQtTheme::text_muted);
		painter.drawText(plot, Qt::AlignCenter, "No watermark level");
	}

	painter.setPen(EDIScopeQtTheme::border);
	painter.setBrush(Qt::NoBrush);
	painter.drawRect(plot);
}


// --- EDIScopeQtWatermarkWindow -----------------------------------------------------------------
enum {COL_PLAYED, COL_ID, COL_TIME, COL_OFFSET, COL_COUNTER, COL_SCORE, COL_SYMBOL, COL_COUNT};

EDIScopeQtWatermarkWindow::EDIScopeQtWatermarkWindow(QWidget *main_window, EDIScopeQtWatermarkDecoder *decoder) :
		EDIScopeQtToolWindow(main_window), decoder(decoder), frames_shown(0), frames_shown_first(0) {
	setWindowTitle("Watermark");
	resize(1000, 860);
	QVBoxLayout *layout = new QVBoxLayout(this);

	// --- the state: its icon, the ID (large), what it is, the details below ---
	QHBoxLayout *head = new QHBoxLayout();
	head->setSpacing(10);
	state_icon = new QLabel(this);
	state_icon->setFixedSize(28, 28);
	head->addWidget(state_icon, 0, Qt::AlignTop);
	QVBoxLayout *head_text = new QVBoxLayout();
	head_text->setSpacing(2);
	id_label = new QLabel(this);
	QFont big = EDIScopeQtTheme::MonoFont();
	big.setPointSizeF(big.pointSizeF() * 1.8);
	big.setBold(true);
	id_label->setFont(big);
	id_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
	head_text->addWidget(id_label);
	state_label = new QLabel(this);
	state_label->setWordWrap(true);
	head_text->addWidget(state_label);
	head->addLayout(head_text, 1);
	layout->addLayout(head);

	details_label = new QLabel(this);
	details_label->setFont(EDIScopeQtTheme::MonoFont());
	details_label->setTextFormat(Qt::RichText);
	details_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
	layout->addWidget(details_label);

	QLabel *note = new QLabel("The offset is the PC clock minus the time the watermark carries, at the start of each message: it "
			"tells how late the audio is played compared to when it was marked - meaningful with a synchronised PC clock (NTP) and a "
			"live source only (for a recording, it tells how old it is). The level is the watermark's strength, from 0 to 1, where 0 "
			"means only just detectable rather than absent; each message decoded is marked above it. A message is reported a few "
			"seconds after it was played, but is dated by where it sits in the audio, so the offset is unaffected.", this);
	note->setWordWrap(true);
	EDIScopeQtTheme::SetRole(note, "muted");
	layout->addWidget(note);

	QSplitter *splitter = new QSplitter(Qt::Vertical, this);
	graph = new EDIScopeQtWatermarkGraph(splitter);
	splitter->addWidget(graph);

	frames_view = new QTableWidget(0, COL_COUNT, splitter);
	frames_view->setHorizontalHeaderLabels({"Played", "ID", "Watermark time (UTC)", "Offset", "Counter", "Score", "Symbol rate"});
	frames_view->verticalHeader()->hide();
	frames_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
	frames_view->setSelectionBehavior(QAbstractItemView::SelectRows);
	frames_view->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
	// the last column holds a number: stretching it would push it to the far right, away from the
	// rest of the row, so the columns stay as wide as they need and the space is left over
	frames_view->setFont(EDIScopeQtTheme::MonoFont());
	EDIScopeQtTheme::MakeTableCopyable(frames_view);
	splitter->addWidget(frames_view);
	splitter->setStretchFactor(0, 2);
	splitter->setStretchFactor(1, 3);
	splitter->setChildrenCollapsible(false);
	layout->addWidget(splitter, 1);

	// --- the decoder program ---
	decoder_label = new QLabel(this);
	decoder_label->setWordWrap(true);
	decoder_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
	EDIScopeQtTheme::SetRole(decoder_label, "muted");
	layout->addWidget(decoder_label);
	stderr_view = new QPlainTextEdit(this);
	stderr_view->setReadOnly(true);
	stderr_view->setFont(EDIScopeQtTheme::MonoFont());
	stderr_view->setMaximumHeight(90);
	stderr_view->setPlaceholderText("Decoder messages (standard error)");
	stderr_view->hide();
	layout->addWidget(stderr_view);

	QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
	connect(buttons, &QDialogButtonBox::rejected, this, &EDIScopeQtToolWindow::Dismiss);
	layout->addWidget(buttons);
	AddBackButton(layout);	// as a page: back to the one it was opened from

	// what changes on every event, but also with time (ages, the graph moving on): refreshed
	// twice a second, while shown
	refresh_timer.setInterval(500);
	connect(&refresh_timer, &QTimer::timeout, this, &EDIScopeQtWatermarkWindow::Refresh);
}

void EDIScopeQtWatermarkWindow::showEvent(QShowEvent *event) {
	EDIScopeQtToolWindow::showEvent(event);
	frames_shown = 0;
	Refresh();
	refresh_timer.start();
}

void EDIScopeQtWatermarkWindow::hideEvent(QHideEvent *event) {
	refresh_timer.stop();
	EDIScopeQtToolWindow::hideEvent(event);
}

void EDIScopeQtWatermarkWindow::Refresh() {
	using State = EDIScopeQtWatermarkDecoder::State;
	const State state = decoder->GetState();
	const EDIScopeQtWatermarkDecoder::FRAME *last = decoder->LastFrame();

	state_icon->setPixmap(EDIScopeQtToolIcon::State(decoder->Severity(), 28));
	id_label->setText(last ? last->id_text : QString("—"));

	// what the state is, and why it is a warning/error
	QString text = "Watermark: " + decoder->StateText();
	QStringList warnings = decoder->Warnings();
	if(!warnings.isEmpty())
		text += " - " + warnings.join(", ");
	if(state == State::FAILED && !decoder->Error().isEmpty())
		text += " - " + decoder->Error();
	if(last && state != State::OK && state != State::WEAK)
		text += " (the ID shown was decoded before)";
	state_label->setText(text);
	switch(decoder->Severity()) {
	case EDIScopeQtToolIcon::StateKind::OK:			EDIScopeQtTheme::SetRole(state_label, "ok"); break;
	case EDIScopeQtToolIcon::StateKind::WARNING:	EDIScopeQtTheme::SetRole(state_label, "warning"); break;
	case EDIScopeQtToolIcon::StateKind::FAULT:		EDIScopeQtTheme::SetRole(state_label, "error"); break;
	default:										EDIScopeQtTheme::SetRole(state_label, "muted"); break;
	}

	// details: service, time and offset, signal
	const EDIScopeQtWatermarkDecoder::STATUS& st = decoder->Status();
	const QString dash = "—";
	auto row = [](const QString& name, const QString& value) {
		return QString("<tr><td style='padding-right: 14px;'>%1</td><td><b>%2</b></td></tr>").arg(name.toHtmlEscaped(), value.toHtmlEscaped());
	};
	// the offset over the last messages: it moves with the audio buffering, so its median too
	QString offset_text = dash, offset_median_text;
	if(last && last->OffsetKnown()) {
		offset_text = EDIScopeQtWatermarkDecoder::OffsetText(last->OffsetMs());
		std::vector<int64_t> offsets;
		const std::deque<EDIScopeQtWatermarkDecoder::FRAME>& frames = decoder->Frames();
		for(auto it = frames.rbegin(); it != frames.rend() && offsets.size() < 10; ++it)
			if(it->OffsetKnown())
				offsets.push_back(it->OffsetMs());
		if(offsets.size() >= 3) {
			std::nth_element(offsets.begin(), offsets.begin() + offsets.size() / 2, offsets.end());
			offset_median_text = QString("   (median of the last %1: %2)").arg(offsets.size()).arg(EDIScopeQtWatermarkDecoder::OffsetText(offsets[offsets.size() / 2]));
		}
	}
	QString html = "<table cellspacing='0' cellpadding='1'>";
	html += row("Service", decoder->Service().isEmpty() ? dash : decoder->Service());
	html += row("Profile", decoder->Profile().isEmpty() ? QString("none chosen") : decoder->Profile());
	html += row("Watermark time", last && last->time_known ? QDateTime::fromMSecsSinceEpoch(last->time_ms, QTimeZone::UTC).toString("yyyy-MM-dd HH:mm:ss.zzz") + " UTC" : dash);
	html += row("Offset (PC - watermark)", offset_text + offset_median_text);
	html += row("Level", st.level >= 0 ? QString::number(st.level, 'f', 2) + (st.score >= 0 ? QString("   (score %1)").arg(st.score, 0, 'f', 1) : QString()) : dash);
	html += row("Clock drift", st.drift_known ? QString("%1 ppm").arg(st.drift_ppm, 0, 'f', 1) : dash);
	html += row("Messages decoded", QString::number(decoder->Frames().size()));
	html += "</table>";
	details_label->setText(html);

	// the graph: the level, and the messages decoded (on the steady clock, as the level)
	int64_t steady_now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	int64_t system_now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	std::vector<int64_t> markers;
	for(const EDIScopeQtWatermarkDecoder::FRAME& f : decoder->Frames()) {
		int64_t played = f.pc_known ? f.pc_ms : f.received_ms;
		markers.push_back(steady_now - (system_now - played));
	}
	graph->SetData(decoder->LevelHistory(), markers, steady_now, decoder->AnalysisStartMs());

	FillFrames();

	// the decoder program: what it is, and its messages if it failed (or said anything)
	QString decoder_text = "Decoder: " + decoder->Program();
	QString version = decoder->DecoderText();
	if(!version.isEmpty())
		decoder_text += " - " + version;
	QString stream = decoder->StreamText();
	if(!stream.isEmpty())
		decoder_text += " - fed " + stream;
	if(!decoder->Error().isEmpty() && state != State::FAILED)
		decoder_text += "\nLast message: " + decoder->Error() + " (" + QDateTime::fromMSecsSinceEpoch(decoder->ErrorMs()).toString("HH:mm:ss") + ")";
	decoder_label->setText(decoder_text);
	QStringList lines = decoder->StderrLines();
	stderr_view->setVisible(!lines.isEmpty());
	QString stderr_text = lines.join("\n");
	if(stderr_view->toPlainText() != stderr_text) {
		stderr_view->setPlainText(stderr_text);
		stderr_view->moveCursor(QTextCursor::End);
	}
}

void EDIScopeQtWatermarkWindow::FillFrames() {
	const std::deque<EDIScopeQtWatermarkDecoder::FRAME>& frames = decoder->Frames();
	int64_t first = frames.empty() ? 0 : frames.front().received_ms;
	// unchanged: nothing to do; only new ones: added on top; else (cleared, trimmed): rebuilt
	if(frames.size() == frames_shown && first == frames_shown_first)
		return;
	if(first != frames_shown_first || frames.size() < frames_shown) {
		frames_view->setRowCount(0);
		frames_shown = 0;
	}

	const QString dash = "—";
	for(size_t i = frames_shown; i < frames.size(); i++) {
		const EDIScopeQtWatermarkDecoder::FRAME& f = frames[i];
		frames_view->insertRow(0);
		auto set = [this](int column, const QString& text, Qt::Alignment align = Qt::AlignLeft | Qt::AlignVCenter) {
			QTableWidgetItem *item = new QTableWidgetItem(text);
			item->setTextAlignment(align);
			frames_view->setItem(0, column, item);
		};
		const Qt::Alignment right = Qt::AlignRight | Qt::AlignVCenter;
		set(COL_PLAYED, QDateTime::fromMSecsSinceEpoch(f.pc_known ? f.pc_ms : f.received_ms).toString("HH:mm:ss"));
		set(COL_ID, f.id_text);
		set(COL_TIME, f.time_known ? QDateTime::fromMSecsSinceEpoch(f.time_ms, QTimeZone::UTC).toString("yyyy-MM-dd HH:mm:ss.zzz") : dash);
		set(COL_OFFSET, f.OffsetKnown() ? EDIScopeQtWatermarkDecoder::OffsetText(f.OffsetMs()) : dash, right);
		set(COL_COUNTER, f.counter >= 0 ? QString::number(f.counter) : dash, right);
		set(COL_SCORE, f.score >= 0 ? QString::number(f.score, 'f', 1) : dash, right);
		set(COL_SYMBOL, f.symbol_ppm_known ? QString("%1 ppm").arg(f.symbol_ppm, 0, 'f', 0) : dash, right);
	}
	frames_shown = frames.size();
	frames_shown_first = first;
}
