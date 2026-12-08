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

#ifndef ENSEMBLE_SOURCE_H_
#define ENSEMBLE_SOURCE_H_

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/select.h>
#endif
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <atomic>
#include <string>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>
#endif
#include <algorithm>
#include <vector>

#include "tools.h"


struct ENSEMBLE_PROGRESS {
	double value;
	std::string text;
};

struct SYNC_MAGIC {
	size_t offset;
	std::vector<uint8_t> bytes;
	std::string name;

	SYNC_MAGIC(size_t offset, std::vector<uint8_t> bytes, std::string name) : offset(offset), bytes(bytes), name(name) {}

	size_t len() const {return offset + bytes.size();}
	bool matches(const uint8_t* data) const {return !memcmp(data + offset, &bytes[0], bytes.size());}
};

typedef std::vector<SYNC_MAGIC> sync_magics_t;


// --- EnsembleSourceObserver -----------------------------------------------------------------
// state of a connected source (EDITCPSource) - the others (files, stdin, UDP) never report one
enum class SourceConnectionState {
	CONNECTING,		// a (re)connect attempt is in progress, or about to start
	HOST_UNRESOLVED,	// the host name can't be resolved - retried every few seconds
	CONNECT_FAILED,	// resolved, but the connection was refused or the host is unreachable - retried too
	CONNECTED
};

class EnsembleSourceObserver {
public:
	virtual ~EnsembleSourceObserver() {}

	virtual void EnsembleProcessFrame(const uint8_t* /*data*/) {}
	virtual void EnsembleUpdateProgress(const ENSEMBLE_PROGRESS& /*progress*/) {}
	virtual void EnsembleDoRegularWork() {}
	// the input was interrupted and is being reconnected: the next frame follows a discontinuity
	virtual void EnsembleInputInterrupted() {}
	// detail: why - the system's error message for HOST_UNRESOLVED and CONNECT_FAILED, empty or
	// the reason of a reconnect for CONNECTING
	virtual void EnsembleConnectionState(SourceConnectionState /*state*/, const std::string& /*detail*/) {}
};


// --- EnsembleSource -----------------------------------------------------------------
class EnsembleSource {
protected:
	std::string filename;
	EnsembleSourceObserver *observer;
	std::string format_name;
	size_t initial_frame_size;
	sync_magics_t sync_magics;
	size_t sync_magics_max_len;

	std::atomic<bool> do_exit;

	FILE *input_file;
#ifdef _WIN32
	// Windows: a socket can't be wrapped into a FILE (no fdopen() for sockets) - a network source
	// (EDITCPSource) hands its connected socket over here instead, read with recv() by ReadLoop
	SOCKET input_socket;
	enum {READ_NOTHING = -2, READ_ERROR = -1, READ_EOF = 0};
	// waits up to 100 ms for input: the number of bytes read, or one of the READ_* values
	int ReadInput(uint8_t *buf, size_t len);
	bool HasInput() const {return input_file || input_socket != INVALID_SOCKET;}
	void CloseInput();
#endif

	std::vector<uint8_t> ensemble_frame;
	size_t ensemble_frames_count;
	size_t ensemble_bytes_count;
	size_t ensemble_bytes_total;
	unsigned long int ensemble_progress_next_ms;

	void AddSyncMagic(size_t offset, std::vector<uint8_t> bytes, std::string name);
	bool OpenFile();
	bool UpdateTotalBytes();
	bool UpdateProgress();
	virtual void Init() {}
	virtual void PrintSource();

	// overridden by network sources (e.g. EDITCPSource) that should keep retrying - with a delay
	// between attempts, cooperatively interruptible via do_exit - instead of giving up for good the
	// first time Init() fails to (re)connect, or the connection is later lost mid-stream; a plain
	// file/stdin source has nothing to reconnect to, so this stays false for it
	virtual bool IsReconnectable() const {return false;}
	bool WaitBeforeReconnect();

	// one full "connect, read until EOF/error/do_exit" pass - extracted out of Main() so a
	// reconnectable source can repeat it, each time starting from fresh frame-sync state. A
	// reconnectable source's pass also ends when no frame has come for NO_DATA_TIMEOUT_S (since the
	// connection, or the last frame): the connection is open but silent - the server not sending on
	// it, or a connection left half-open by a network outage, which no EOF/error would ever end
	int ReadLoop();
	bool no_data_timeout = false;	// the last pass ended so

	virtual bool CheckFrameCompleted(const SYNC_MAGIC& matched_sync_magic) = 0;
	// set by CheckFrameCompleted when the header just read can't be right (e.g. an absurd length
	// after a false sync): ReadLoop then looks for the next sync instead
	bool frame_invalid = false;
	virtual void ProcessCompletedFrame(const SYNC_MAGIC& /*matched_sync_magic*/) {observer->EnsembleProcessFrame(&ensemble_frame[0]);}
public:
	EnsembleSource(std::string filename, EnsembleSourceObserver *observer, std::string format_name, size_t initial_frame_size);
	virtual ~EnsembleSource();

	virtual int Main();
	void DoExit() {do_exit = true;}

	static const std::string FORMAT_ETI;
	static const std::string FORMAT_EDI;
	static const int NO_DATA_TIMEOUT_S = 5;
	// delay between two (re)connect attempts of a reconnectable source
	static const int RECONNECT_DELAY_S = 5;
};

#endif /* ENSEMBLE_SOURCE_H_ */
