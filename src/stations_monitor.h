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

#ifndef STATIONS_MONITOR_H_
#define STATIONS_MONITOR_H_

#include <stdint.h>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "ensemble_player.h"
#include "pad_decoder.h"


// --- PAD_RATES -----------------------------------------------------------------
// the PAD bit rates of a station (kbit/s), by content - see PAD_USAGE
struct PAD_RATES {
	float total = 0;	// capacity, F-PAD included - the rest up to it beyond dls + mot + other: padding
	float dls = 0;
	float mot = 0;
	float other = 0;
	PAD_ISSUES issues;	// the conformance faults over the same period
};
// one value per ~1 s: (steady clock ms, the rates over the ~1 s before), oldest first
typedef std::deque<std::pair<int64_t, PAD_RATES>> pad_history_t;


// --- STATION_STATE -----------------------------------------------------------------
// what the Stations window shows of one station, as decoded so far
struct STATION_STATE {
	bool format_known = false;
	AUDIO_SERVICE_FORMAT format;

	// the peak of each channel (dBFS) since the previous GetState - empty if no audio was decoded
	// meanwhile
	std::vector<double> levels_dbfs;

	// bumped on every change: GetState only copies the label/slide when they differ from the
	// caller's (0: none yet)
	unsigned long dl_serial = 0;
	DL_STATE dl;
	unsigned long slide_serial = 0;
	MOT_FILE slide;

	// the PAD over the last ~1 s - and its conformance faults over the last ~10 s
	bool pad_known = false;
	PAD_RATES pad;
	PAD_ISSUES pad_issues;
};


// --- DL_RECEIVED -----------------------------------------------------------------
// a Dynamic Label message as received: a new one each time its text changes (the same text sent
// again, even with the toggle bit inverted, is the same message)
struct DL_RECEIVED {
	DL_STATE dl;	// its DL Plus tags as last received
	std::chrono::system_clock::time_point received;	// when its text was first complete
};


// --- PAD_RECEPTION -----------------------------------------------------------------
// a new Dynamic Label message (see DL_RECEIVED) or a slide received, for the PAD graph
struct PAD_RECEPTION {
	int64_t received_ms;	// system clock
	bool slide;
};


// --- STATION_CONFIG -----------------------------------------------------------------
struct STATION_CONFIG {
	AUDIO_SERVICE audio_service;
	// the X-PAD application type of its slideshow (FIG 0/13), -1 if none: without it, the slides
	// are not decoded (see PADDecoder::SetMOTAppType)
	int sls_app_type = -1;
};


// --- StationsMonitorObserver -----------------------------------------------------------------
// the PAD of the followed station (see StationsMonitor::SetFollowed), as decoded - called on the
// monitor's thread, with its stations locked: to be handed over, not to call the monitor back
class StationsMonitorObserver {
public:
	virtual ~StationsMonitorObserver() {}

	virtual void FollowedDynamicLabel(int /*subchid*/, const DL_STATE& /*dl*/) {}
	virtual void FollowedSlide(int /*subchid*/, const MOT_FILE& /*slide*/) {}
	virtual void FollowedSlideProgress(int /*subchid*/, double /*fraction*/) {}
	virtual void FollowedPADLengthError(int /*subchid*/, size_t /*announced_xpad_len*/, size_t /*xpad_len*/) {}
};


// --- StationsMonitor -----------------------------------------------------------------
// decodes several audio services at once, independently of the one selected (which alone is
// played): their Dynamic Label, slideshow and audio format all the time - and, on demand (the
// Stations window open), their audio too, for its level only: by far the most expensive part, a
// DAB+ service's PAD and format being available without decoding its audio. Fed every sub-channel
// by the ensemble player (see SubchannelMonitor) - the data is only queued there, and decoded on
// this monitor's own thread, so the decoding of the selected service is never held up by it. The
// selected service's PAD comes from here too (see SetFollowed): decoded once, for every view
class StationsMonitor : public SubchannelMonitor {
private:
	class Station : SubchannelSinkObserver, PADDecoderObserver {
	private:
		AUDIO_SERVICE audio_service;
		bool loose;
		bool decode_audio;
		int sls_app_type;
		std::unique_ptr<SubchannelSink> dec;
		std::unique_ptr<PADDecoder> pad_decoder;
		int channels;
		std::vector<double> peaks_dbfs;	// since the previous TakeState
		STATION_STATE state;
		std::deque<DL_RECEIVED> dls;	// the last DLS_KEPT received, oldest first
		std::deque<MOT_FILE> slides;	// the last SLIDES_KEPT received, oldest first
		std::deque<PAD_RECEPTION> receptions;	// over the last PAD_HISTORY_MS, oldest first
		void AddReception(int64_t received_ms, bool slide);
		StationsMonitorObserver *followed_observer;	// told its PAD, if followed - else nullptr

		// the PAD of each frame (24 ms of the sub-channel) - recorded from the first PAD field on (a
		// decoder synced), the latest last; and its rates every PAD_SHORT_FRAMES frames
		bool pad_synced;
		PAD_USAGE frame_pad;
		std::deque<PAD_USAGE> pad_frames;
		size_t frames_since_pad_sample;
		pad_history_t pad_history;
		void RecordPADFrame();
		// the frames with conformance faults: (steady clock ms, its faults), the latest last - kept
		// apart from the frames above, as those are dropped on a superframe resync
		std::deque<std::pair<int64_t, PAD_ISSUES>> pad_issue_frames;
		// frames fed since the last PAD field: more than a superframe - PAD fields lost (superframe
		// sync lost)
		size_t frames_since_pad_field;

		// SubchannelSinkObserver
		void FormatChange(const AUDIO_SERVICE_FORMAT& format) override;
		void StartAudio(int samplerate, int channels) override;
		void PutAudio(const uint8_t *data, size_t len) override;
		void ProcessPAD(const uint8_t *xpad_data, size_t xpad_len, bool exact_xpad_len, const uint8_t *fpad_data) override;
		void AudioError(const std::string& hint) override;

		// PADDecoderObserver
		void PADChangeDynamicLabel(const DL_STATE& dl) override;
		void PADChangeSlide(const MOT_FILE& slide) override;
		void PADFileProgress(const double fraction) override;
		void PADLengthError(size_t announced_xpad_len, size_t xpad_len) override;
	public:
		Station(const AUDIO_SERVICE& audio_service, bool loose, bool decode_audio);

		const AUDIO_SERVICE& GetAudioService() const {return audio_service;}
		void SetSLSAppType(int sls_app_type);
		void SetFollowedObserver(StationsMonitorObserver *observer) {followed_observer = observer;}
		// the label and slide decoding goes on undisturbed (an MP2 service's audio is always decoded)
		void SetDecodeAudio(bool decode_audio);
		// starts decoding from scratch (a new source): no format, label or slide any more
		void Reset();
		void Feed(const uint8_t *data, size_t len);
		void TakeState(STATION_STATE& state);
		// the last slides received, oldest first - false if none yet
		bool GetSlides(std::vector<MOT_FILE>& slides) const;
		// the current Dynamic Label - false if none yet
		bool GetDynamicLabel(DL_STATE& dl) const;
		// the last Dynamic Label messages received, oldest first - false if none yet
		bool GetDynamicLabels(std::vector<DL_RECEIVED>& dls) const;
		void GetPADReceptions(std::vector<PAD_RECEPTION>& receptions) const;
		// over the last frames (as many as recorded, up to that): false if none yet
		bool GetPADRates(size_t frames, PAD_RATES& rates) const;
		// the conformance faults over the last PAD_ISSUES_MS
		PAD_ISSUES GetRecentPADIssues() const;
		const pad_history_t& GetPADHistory() const {return pad_history;}
	};

	bool loose;
	bool decode_audio;
	StationsMonitorObserver *observer;

	// the stations: those of the Stations window, and the followed one (if not among them), by
	// sub-channel - also locked while one is decoding
	std::vector<STATION_CONFIG> station_configs;
	STATION_CONFIG followed;
	void ApplyStations();
	std::mutex stations_mutex;
	std::map<int, std::unique_ptr<Station>> stations;

	// the data waiting to be decoded, of the stations' sub-channels only
	std::mutex queue_mutex;
	std::condition_variable queue_cv;
	std::set<int> monitored_subchids;
	std::deque<std::pair<int, std::vector<uint8_t>>> queue;
	size_t queue_bytes;
	bool queue_overflow;	// reported once until the queue has room again
	bool running;
	std::thread thread;

	void Run();
public:
	StationsMonitor(bool loose, StationsMonitorObserver *observer = nullptr);
	~StationsMonitor();

	// the decoding thread - nothing is queued while it is stopped
	void Start();
	void Stop();

	// the stations to decode (UI thread): a station kept keeps its decoding state, a new one starts
	// from scratch
	void SetStations(const std::vector<STATION_CONFIG>& configs);
	// the station whose PAD the observer is told (UI thread): the selected service - decoded even
	// if not among the stations (e.g. a secondary component); none: an AUDIO_SERVICE none
	void SetFollowed(const STATION_CONFIG& config);
	// drops the queued data and every station's decoding state (UI thread; a new source)
	void Reset();
	// the stations' audio decoded (for its level) or not - off at first (UI thread)
	void SetDecodeAudio(bool decode_audio);
	// false: not a station; state's dl/slide are only replaced when their serial changed
	bool GetState(int subchid, STATION_STATE& state);
	// the last slides of a station (the main window's slide and its history strip), oldest first -
	// false if none yet
	static const size_t SLIDES_KEPT = 5;
	bool GetSlides(int subchid, std::vector<MOT_FILE>& slides);
	// the current Dynamic Label of a station - false if none yet
	bool GetDynamicLabel(int subchid, DL_STATE& dl);
	// the last Dynamic Label messages of a station (the PAD window), oldest first - false if none yet
	static const size_t DLS_KEPT = 5;
	bool GetDynamicLabels(int subchid, std::vector<DL_RECEIVED>& dls);

	// the PAD rates are taken over a whole number of DAB+ superframes (5 frames, 120 ms), as a
	// superframe's AUs - and so their PAD - all come at once
	static const size_t PAD_SHORT_FRAMES = 40;		// 0.96 s: the "real time" value, and the history's
	static const size_t PAD_LONG_FRAMES = 420;		// 10.08 s
	static const int64_t PAD_ISSUES_MS = 10080;	// as PAD_LONG_FRAMES
	static const int64_t PAD_HISTORY_MS = 5 * 60 * 1000;	// as shown (see EDIScopeQtPADGraph)
	// a station's PAD over the last PAD_LONG_FRAMES - false: not a station, or nothing yet
	bool GetPADRates(int subchid, PAD_RATES& rates);
	// a station's new Dynamic Label messages and slides over the last PAD_HISTORY_MS, oldest first
	// - false: not a station
	bool GetPADReceptions(int subchid, std::vector<PAD_RECEPTION>& receptions);
	// a station's PAD history, and its PAD over the last PAD_SHORT_FRAMES - false: not a station
	bool GetPADHistory(int subchid, pad_history_t& history, bool& now_known, PAD_RATES& now);

	// SubchannelMonitor (player thread)
	void FeedSubchannel(int subchid, const uint8_t *data, size_t len) override;
};

#endif /* STATIONS_MONITOR_H_ */
