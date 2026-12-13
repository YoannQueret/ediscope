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

#include "stations_monitor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <exception>


// at most this much data waits to be decoded (a few seconds of a whole ensemble): beyond, the
// decoding can't keep up, and new data is dropped
static const size_t QUEUE_MAX_BYTES = 4 * 1024 * 1024;
static const double SILENCE_DBFS = -60.0;
static const double FRAME_MS = 24.0;
static const size_t SUPERFRAME_FRAMES = 5;

static int64_t SteadyNowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}


// --- StationsMonitor::Station -----------------------------------------------------------------
StationsMonitor::Station::Station(const AUDIO_SERVICE& audio_service, bool loose, bool decode_audio) :
		audio_service(audio_service), loose(loose), decode_audio(decode_audio), sls_app_type(-1), channels(1),
		followed_observer(nullptr), pad_synced(false), frames_since_pad_sample(0), frames_since_pad_field(0) {
	Reset();
}

static SubchannelSink* CreateDecoder(const AUDIO_SERVICE& audio_service, SubchannelSinkObserver *observer, bool decode_audio) {
	// created on the UI thread, like the selected service's decoder (see EnsemblePlayer): mpg123's
	// initialisation is not thread safe with older versions
	try {
		if(audio_service.dab_plus)
			return new SuperframeFilter(observer, decode_audio);
		return new MP2Decoder(observer);	// its PAD only comes with the decoded frames
	} catch(const std::exception& e) {
		fprintf(stderr, "StationsMonitor: sub-channel %d not decoded: %s\n", audio_service.subchid, e.what());
		return nullptr;
	}
}

void StationsMonitor::Station::Reset() {
	dec.reset();
	dec.reset(CreateDecoder(audio_service, this, decode_audio));
	pad_decoder.reset(new PADDecoder(this, loose));
	pad_decoder->SetMOTAppType(sls_app_type);

	channels = 1;
	peaks_dbfs.clear();
	unsigned long dl_serial = state.dl_serial;
	unsigned long slide_serial = state.slide_serial;
	state = STATION_STATE();
	// the label and slide are gone: a new serial, so that the window clears them
	state.dl_serial = dl_serial + 1;
	state.slide_serial = slide_serial + 1;
	dls.clear();
	slides.clear();
	receptions.clear();

	pad_synced = false;
	frame_pad = PAD_USAGE();
	pad_frames.clear();
	frames_since_pad_sample = 0;
	pad_history.clear();
	pad_issue_frames.clear();
}

void StationsMonitor::Station::SetDecodeAudio(bool decode_audio) {
	if(this->decode_audio == decode_audio)
		return;
	this->decode_audio = decode_audio;
	if(!audio_service.dab_plus)
		return;

	// the same superframe decoder, still in sync: no AU - nor its PAD, e.g. a slide being received
	// - lost, the PAD measurement undisturbed
	if(SuperframeFilter *filter = dynamic_cast<SuperframeFilter*>(dec.get()))
		filter->SetDecodeAudio(decode_audio);
	peaks_dbfs.clear();
}

void StationsMonitor::Station::SetSLSAppType(int sls_app_type) {
	if(this->sls_app_type == sls_app_type)
		return;
	this->sls_app_type = sls_app_type;
	pad_decoder->SetMOTAppType(sls_app_type);
}

void StationsMonitor::Station::FormatChange(const AUDIO_SERVICE_FORMAT& format) {
	state.format = format;
	state.format_known = true;
}

void StationsMonitor::Station::StartAudio(int /*samplerate*/, int channels) {
	this->channels = std::max(channels, 1);
	peaks_dbfs.clear();
}

void StationsMonitor::Station::PutAudio(const uint8_t *data, size_t len) {
	// the same peak level as the selected service's meter (see EnsemblePlayer::PutAudio)
	const int16_t *samples = (const int16_t*) data;
	size_t num_samples = len / sizeof(int16_t);

	std::vector<int16_t> peaks(channels, 0);
	for(size_t i = 0; i < num_samples; i++) {
		int16_t sample = samples[i];
		int16_t abs_sample = sample == INT16_MIN ? INT16_MAX : (int16_t) std::abs(sample);
		int16_t& peak = peaks[i % channels];
		if(abs_sample > peak)
			peak = abs_sample;
	}

	if(peaks_dbfs.size() != (size_t) channels)
		peaks_dbfs.assign(channels, SILENCE_DBFS);
	for(int ch = 0; ch < channels; ch++) {
		double dbfs = peaks[ch] > 0 ? 20.0 * log10(peaks[ch] / 32768.0) : SILENCE_DBFS;
		peaks_dbfs[ch] = std::max(peaks_dbfs[ch], std::max(dbfs, SILENCE_DBFS));
	}
}

void StationsMonitor::Station::ProcessPAD(const uint8_t *xpad_data, size_t xpad_len, bool exact_xpad_len, const uint8_t *fpad_data) {
	// the PAD fields of a whole superframe (or more) lost: the X-PAD before is not the previous one
	if(frames_since_pad_field > SUPERFRAME_FRAMES)
		pad_decoder->ForgetPrevious();
	frames_since_pad_field = 0;

	pad_decoder->Process(xpad_data, xpad_len, exact_xpad_len, fpad_data);
	frame_pad.Add(pad_decoder->LastUsage());
	pad_synced = true;
}

void StationsMonitor::Station::AudioError(const std::string& /*hint*/) {
	// DAB+: an AU with a CRC error, its PAD field lost (MP2: its CRC doesn't cover the PAD, which
	// is processed anyway)
	if(audio_service.dab_plus)
		pad_decoder->ForgetPrevious();
}

void StationsMonitor::Station::Feed(const uint8_t *data, size_t len) {
	frames_since_pad_field++;
	if(dec)
		dec->Feed(data, len);
	RecordPADFrame();
}

void StationsMonitor::Station::RecordPADFrame() {
	if(!pad_synced)
		return;
	if(frame_pad.issues.Any()) {
		int64_t now = SteadyNowMs();
		pad_issue_frames.emplace_back(now, frame_pad.issues);
		while(now - pad_issue_frames.front().first > PAD_ISSUES_MS)
			pad_issue_frames.pop_front();
	}
	pad_frames.push_back(frame_pad);
	frame_pad = PAD_USAGE();
	while(pad_frames.size() > PAD_LONG_FRAMES)
		pad_frames.pop_front();

	if(++frames_since_pad_sample < PAD_SHORT_FRAMES)
		return;
	frames_since_pad_sample = 0;
	PAD_RATES rates;
	if(!GetPADRates(PAD_SHORT_FRAMES, rates))
		return;
	int64_t now = SteadyNowMs();
	pad_history.emplace_back(now, rates);
	while(!pad_history.empty() && now - pad_history.front().first > PAD_HISTORY_MS)
		pad_history.pop_front();
}

bool StationsMonitor::Station::GetPADRates(size_t frames, PAD_RATES& rates) const {
	// whole superframes only
	frames = std::min(frames, pad_frames.size()) / SUPERFRAME_FRAMES * SUPERFRAME_FRAMES;
	if(!frames)
		return false;
	PAD_USAGE sum;
	for(size_t i = pad_frames.size() - frames; i < pad_frames.size(); i++)
		sum.Add(pad_frames[i]);
	const double factor = 8.0 / (frames * FRAME_MS);	// bytes -> kbit/s
	rates.total = sum.total * factor;
	rates.dls = sum.dls * factor;
	rates.mot = sum.mot * factor;
	rates.other = sum.other * factor;
	rates.issues = sum.issues;
	return true;
}

PAD_ISSUES StationsMonitor::Station::GetRecentPADIssues() const {
	PAD_ISSUES issues;
	int64_t now = SteadyNowMs();
	for(const std::pair<int64_t, PAD_ISSUES>& frame : pad_issue_frames)
		if(now - frame.first <= PAD_ISSUES_MS)
			issues.Add(frame.second);
	return issues;
}

void StationsMonitor::Station::PADChangeDynamicLabel(const DL_STATE& dl) {
	state.dl = dl;
	state.dl_serial++;
	// the same text again (e.g. its DL Plus tags now complete, or sent again with the toggle bit
	// inverted): the same message
	if(!dls.empty() && dls.back().dl.raw == dl.raw && dls.back().dl.charset == dl.charset) {
		dls.back().dl = dl;
	} else {
		dls.push_back({dl, std::chrono::system_clock::now()});
		while(dls.size() > DLS_KEPT)
			dls.pop_front();
		AddReception(std::chrono::duration_cast<std::chrono::milliseconds>(dls.back().received.time_since_epoch()).count(), false);
	}
	if(followed_observer)
		followed_observer->FollowedDynamicLabel(audio_service.subchid, dl);
}

void StationsMonitor::Station::PADChangeSlide(const MOT_FILE& slide) {
	state.slide = slide;
	state.slide_serial++;
	slides.push_back(slide);
	while(slides.size() > SLIDES_KEPT)
		slides.pop_front();
	if(slide.reception_end.time_since_epoch().count())
		AddReception(std::chrono::duration_cast<std::chrono::milliseconds>(slide.reception_end.time_since_epoch()).count(), true);
	if(followed_observer)
		followed_observer->FollowedSlide(audio_service.subchid, slide);
}

void StationsMonitor::Station::AddReception(int64_t received_ms, bool slide) {
	receptions.push_back({received_ms, slide});
	while(!receptions.empty() && received_ms - receptions.front().received_ms > PAD_HISTORY_MS)
		receptions.pop_front();
}

void StationsMonitor::Station::GetPADReceptions(std::vector<PAD_RECEPTION>& receptions) const {
	receptions.assign(this->receptions.begin(), this->receptions.end());
}

void StationsMonitor::Station::PADFileProgress(const double fraction) {
	if(followed_observer)
		followed_observer->FollowedSlideProgress(audio_service.subchid, fraction);
}

void StationsMonitor::Station::PADLengthError(size_t announced_xpad_len, size_t xpad_len) {
	if(followed_observer)
		followed_observer->FollowedPADLengthError(audio_service.subchid, announced_xpad_len, xpad_len);
}

bool StationsMonitor::Station::GetDynamicLabel(DL_STATE& dl) const {
	if(dls.empty())
		return false;
	dl = state.dl;
	return true;
}

bool StationsMonitor::Station::GetDynamicLabels(std::vector<DL_RECEIVED>& dls) const {
	dls.assign(this->dls.begin(), this->dls.end());
	return !dls.empty();
}

void StationsMonitor::Station::TakeState(STATION_STATE& state) {
	state.format_known = this->state.format_known;
	state.format = this->state.format;

	state.levels_dbfs = peaks_dbfs;
	peaks_dbfs.clear();

	if(state.dl_serial != this->state.dl_serial) {
		state.dl = this->state.dl;
		state.dl_serial = this->state.dl_serial;
	}
	if(state.slide_serial != this->state.slide_serial) {
		state.slide = this->state.slide;
		state.slide_serial = this->state.slide_serial;
	}

	state.pad_known = GetPADRates(PAD_SHORT_FRAMES, state.pad);
	state.pad_issues = GetRecentPADIssues();
}


bool StationsMonitor::Station::GetSlides(std::vector<MOT_FILE>& slides) const {
	slides.assign(this->slides.begin(), this->slides.end());
	return !slides.empty();
}


// --- StationsMonitor -----------------------------------------------------------------
StationsMonitor::StationsMonitor(bool loose, StationsMonitorObserver *observer) :
		loose(loose), decode_audio(false), observer(observer), queue_bytes(0), queue_overflow(false), running(false) {
}

StationsMonitor::~StationsMonitor() {
	Stop();
}

void StationsMonitor::Start() {
	std::lock_guard<std::mutex> lock(queue_mutex);
	if(running)
		return;
	running = true;
	thread = std::thread(&StationsMonitor::Run, this);
}

void StationsMonitor::Stop() {
	{
		std::lock_guard<std::mutex> lock(queue_mutex);
		if(!running)
			return;
		running = false;
		queue.clear();
		queue_bytes = 0;
	}
	queue_cv.notify_all();
	thread.join();
}

void StationsMonitor::SetStations(const std::vector<STATION_CONFIG>& configs) {
	station_configs = configs;
	ApplyStations();
}

void StationsMonitor::SetFollowed(const STATION_CONFIG& config) {
	followed = config;
	ApplyStations();
}

void StationsMonitor::ApplyStations() {
	// the followed station last: one of the stations already, if on the same sub-channel
	std::vector<STATION_CONFIG> configs = station_configs;
	if(!followed.audio_service.IsNone())
		configs.push_back(followed);

	std::set<int> subchids;
	{
		std::lock_guard<std::mutex> lock(stations_mutex);

		std::map<int, std::unique_ptr<Station>> new_stations;
		for(const STATION_CONFIG& config : configs) {
			const AUDIO_SERVICE& audio_service = config.audio_service;
			if(audio_service.IsNone() || new_stations.count(audio_service.subchid))
				continue;
			std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(audio_service.subchid);
			if(it != stations.end() && it->second->GetAudioService() == audio_service)
				new_stations[audio_service.subchid] = std::move(it->second);
			else
				new_stations[audio_service.subchid].reset(new Station(audio_service, loose, decode_audio));
			// may only be signalled later on (FIG 0/13): applied to a station kept as well
			new_stations[audio_service.subchid]->SetSLSAppType(config.sls_app_type);
			subchids.insert(audio_service.subchid);
		}
		stations = std::move(new_stations);
		for(std::pair<const int, std::unique_ptr<Station>>& station : stations)
			station.second->SetFollowedObserver(!followed.audio_service.IsNone() && station.first == followed.audio_service.subchid ? observer : nullptr);
	}

	std::lock_guard<std::mutex> lock(queue_mutex);
	monitored_subchids = subchids;
}

void StationsMonitor::Reset() {
	{
		std::lock_guard<std::mutex> lock(queue_mutex);
		queue.clear();
		queue_bytes = 0;
	}
	std::lock_guard<std::mutex> lock(stations_mutex);
	for(std::pair<const int, std::unique_ptr<Station>>& station : stations)
		station.second->Reset();
}

void StationsMonitor::SetDecodeAudio(bool decode_audio) {
	std::lock_guard<std::mutex> lock(stations_mutex);
	this->decode_audio = decode_audio;
	for(std::pair<const int, std::unique_ptr<Station>>& station : stations)
		station.second->SetDecodeAudio(decode_audio);
}

bool StationsMonitor::GetState(int subchid, STATION_STATE& state) {
	std::lock_guard<std::mutex> lock(stations_mutex);
	std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(subchid);
	if(it == stations.end())
		return false;
	it->second->TakeState(state);
	return true;
}

bool StationsMonitor::GetDynamicLabel(int subchid, DL_STATE& dl) {
	std::lock_guard<std::mutex> lock(stations_mutex);
	std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(subchid);
	return it != stations.end() && it->second->GetDynamicLabel(dl);
}

bool StationsMonitor::GetDynamicLabels(int subchid, std::vector<DL_RECEIVED>& dls) {
	std::lock_guard<std::mutex> lock(stations_mutex);
	std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(subchid);
	return it != stations.end() && it->second->GetDynamicLabels(dls);
}

bool StationsMonitor::GetPADReceptions(int subchid, std::vector<PAD_RECEPTION>& receptions) {
	std::lock_guard<std::mutex> lock(stations_mutex);
	std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(subchid);
	if(it == stations.end())
		return false;
	it->second->GetPADReceptions(receptions);
	return true;
}

bool StationsMonitor::GetSlides(int subchid, std::vector<MOT_FILE>& slides) {
	std::lock_guard<std::mutex> lock(stations_mutex);
	std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(subchid);
	return it != stations.end() && it->second->GetSlides(slides);
}

bool StationsMonitor::GetPADRates(int subchid, PAD_RATES& rates) {
	std::lock_guard<std::mutex> lock(stations_mutex);
	std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(subchid);
	if(it == stations.end() || !it->second->GetPADRates(PAD_LONG_FRAMES, rates))
		return false;
	rates.issues = it->second->GetRecentPADIssues();	// not just since the last resync
	return true;
}

bool StationsMonitor::GetPADHistory(int subchid, pad_history_t& history, bool& now_known, PAD_RATES& now) {
	std::lock_guard<std::mutex> lock(stations_mutex);
	std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(subchid);
	if(it == stations.end())
		return false;
	history = it->second->GetPADHistory();
	now_known = it->second->GetPADRates(PAD_SHORT_FRAMES, now);
	return true;
}

void StationsMonitor::FeedSubchannel(int subchid, const uint8_t *data, size_t len) {
	{
		std::lock_guard<std::mutex> lock(queue_mutex);
		if(!running || !monitored_subchids.count(subchid))
			return;
		if(queue_bytes + len > QUEUE_MAX_BYTES) {
			if(!queue_overflow)
				fprintf(stderr, "StationsMonitor: the decoding of the stations can't keep up - data dropped\n");
			queue_overflow = true;
			return;
		}
		queue_overflow = false;
		queue.emplace_back(subchid, std::vector<uint8_t>(data, data + len));
		queue_bytes += len;
	}
	queue_cv.notify_one();
}

void StationsMonitor::Run() {
	while(true) {
		std::pair<int, std::vector<uint8_t>> item;
		{
			std::unique_lock<std::mutex> lock(queue_mutex);
			queue_cv.wait(lock, [this]() {return !running || !queue.empty();});
			if(!running)
				return;
			item = std::move(queue.front());
			queue.pop_front();
			queue_bytes -= item.second.size();
		}

		std::lock_guard<std::mutex> lock(stations_mutex);
		std::map<int, std::unique_ptr<Station>>::iterator it = stations.find(item.first);
		if(it != stations.end())
			it->second->Feed(item.second.data(), item.second.size());
	}
}
