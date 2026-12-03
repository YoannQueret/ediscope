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

#include "fig_analyzer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <iterator>
#include <set>

#include "fic_decoder.h"
#include "tools.h"


static const double FRAME_MS = 24.0;
// transmission mode I (the only one in EN 300 401 V2.2.1): a transmission frame of 96 ms carries 4
// CIFs and their 12 FIBs, all sent in the FIC symbols at its start - what a receiver gets on air
static const int FRAMES_PER_TF = 4;
static const double TF_MS = FRAMES_PER_TF * FRAME_MS;
// the events kept per check
static const size_t MAX_EVENTS_PER_CHECK = 100;
// the series of anomalies kept per kind, and how long one continues without a new anomaly
static const size_t MAX_ANOMALIES_PER_KIND = 100;
static const double ANOMALY_SERIES_MS = 10000;
// the window of the "last 60 s" verdicts
static const double LAST_MS = 60000;
// the shortest absence that makes an entity "no longer signalled" (see NoLongerSignalledLimit)
static const double NO_LONGER_SIGNALLED_MIN_MS = 10000;
// that many frames dropped in a row (duplicates, out of order): the frame index itself has jumped
// (e.g. a file made of several recordings) - the analysis resyncs on it
static const int RESYNC_AFTER_REJECTED = 8;
// how long missing data is remembered: beyond that, an interval reaching further back is taken as
// possibly spanning missing data
static const double MISSING_KEPT_MS = 30 * 60 * 1000;

// the entity keys pack their identifying fields into 64 bits, in full: a up to 16 bits, b up to 32
// bits (e.g. a 32-bit SId), c up to 16 bits - the check it belongs to is known from the map it is
// stored in
static uint64_t Key(uint64_t a, uint64_t b = 0, uint64_t c = 0) {return (a & 0xFFFF) << 48 | (b & 0xFFFFFFFF) << 16 | (c & 0xFFFF);}

// a 64-bit key from several values (FNV-1a) - for entities identified by more than Key() can pack
// (e.g. a database continuation and its content)
static uint64_t Hash64(const std::string& text, uint64_t value = 0, const uint8_t *bytes = nullptr, size_t len = 0) {
	uint64_t h = 1469598103934665603ULL;
	auto add = [&h](uint8_t b) {h = (h ^ b) * 1099511628211ULL;};
	for(char c : text)
		add((uint8_t) c);
	for(int i = 0; i < 8; i++)
		add((uint8_t) (value >> (8 * i)));
	for(size_t i = 0; i < len; i++)
		add(bytes[i]);
	return h;
}

static std::string Hex(uint32_t value, int nibbles) {
	char buf[16];
	snprintf(buf, sizeof(buf), "%0*X", nibbles, value);
	return buf;
}

// e.g. "FIG 0/1": the FIG type and, from the first byte of its data field (if any), its extension
static std::string FIGName(int type, const uint8_t *data, size_t len) {
	int ext = -1;
	if(len >= 1) {
		if(type == 0)
			ext = data[0] & 0x1F;
		else if(type == 1 || type == 2)
			ext = data[0] & 0x07;
	}
	return "FIG " + std::to_string(type) + (ext >= 0 ? "/" + std::to_string(ext) : "");
}


// --- FIGGapStats -----------------------------------------------------------------
void FIGGapStats::Occurred(double t_ms) {
	if(count == 0)
		first_ms = t_ms;
	last_ms = t_ms;
	count++;
}

void FIGGapStats::AddGap(double gap_ms) {
	if(gaps == 0 || gap_ms < min_gap_ms)
		min_gap_ms = gap_ms;
	if(gap_ms > max_gap_ms)
		max_gap_ms = gap_ms;
	sum_gap_ms += gap_ms;
	gaps++;
}


// a limit in whole transmission frames: rounded up (e.g. 1 s: 11 transmission frames, 1056 ms - a
// FIG sent exactly every second is 10 or 11 transmission frames apart)
static double RoundUpToTF(double ms) {
	return std::ceil(ms / TF_MS - 1e-9) * TF_MS;
}


// --- FIGHistogram -----------------------------------------------------------------
const double FIGHistogram::limits[FIGHistogram::classes - 1] = {1, 1.5, 2, 3, 5, 10};

double FIGHistogram::Limit(int c, double nominal_ms) {
	return RoundUpToTF(limits[c] * nominal_ms);
}

void FIGHistogram::Add(double gap_ms, double nominal_ms) {
	// rounded up as the verdicts, so "<= 1x" and "<= 3x" match them
	int c = 0;
	while(c < classes - 1 && gap_ms > Limit(c, nominal_ms))
		c++;
	counts[c]++;
}

void FIGHistogram::Merge(const FIGHistogram& other) {
	for(int c = 0; c < classes; c++)
		counts[c] += other.counts[c];
}

uint64_t FIGHistogram::Total() const {
	uint64_t total = 0;
	for(int c = 0; c < classes; c++)
		total += counts[c];
	return total;
}


// --- FIGAnalyzer -----------------------------------------------------------------
FIGAnalyzer::FIGAnalyzer() {
	Reset();
}

void FIGAnalyzer::AddCheck(const std::string& id, const std::string& fig, const std::string& usage, const std::string& requirement, CheckKind kind, double nominal_ms, double burst_window_ms, bool strict) {
	Check& check = checks[id];
	check.fig = fig;
	check.usage = usage;
	check.requirement = requirement;
	check.kind = kind;
	check.nominal_ms = nominal_ms;
	check.burst_window_ms = burst_window_ms;
	check.strict = strict;
	check.events = 0;
	check.order = (int) checks.size();
}

void FIGAnalyzer::InitChecks() {
	// ETSI TS 103 176 V2.6.1 clause 4: MCI every 96 ms (FIG 0/8 for data components and FIG 0/13:
	// at least every 1 s), SI once per second; table 1 for the complex SI FIGs
	const CheckKind P = CheckKind::PERIODIC;
	const CheckKind B = CheckKind::BURST;
	// EN 300 401 V2.2.1 clause 6.4.1: "In any 96 ms period, the FIG 0/0 shall be transmitted in a
	// fixed time position" - no "normally", no exception: judged strictly (TS 101 756 annex D.2.1:
	// "When there is a reconfiguration, these positions are maintained")
	AddCheck("0/0",    "FIG 0/0",  "MCI, ensemble information",                   "in every 96 ms period, strictly (EN 300 401 clause 6.4.1)", P, 96, 0, true);
	AddCheck("0/1",    "FIG 0/1",  "MCI, per sub-channel",                        "every 96 ms", P, 96);
	AddCheck("0/2",    "FIG 0/2",  "MCI, per service",                            "every 96 ms", P, 96);
	AddCheck("0/3",    "FIG 0/3",  "MCI, per packet mode component (SCId)",       "every 96 ms", P, 96);
	AddCheck("0/5",    "FIG 0/5",  "SI, language per component",                  "once per second", P, 1000);
	AddCheck("0/6db",  "FIG 0/6",  "Long form, database definition",              "all information at least every 2 minutes", P, 120000);
	AddCheck("0/6dbc", "FIG 0/6",  "Long form, database continuations",           "all information at least every 2 minutes", P, 120000);
	AddCheck("0/6act", "FIG 0/6",  "Activation state of each linkage set",        "at least every 10 seconds", P, 10000);
	AddCheck("0/6cei", "FIG 0/6",  "Short form, CEI",                             "once per second for 5 seconds", B, 1000, 5000);
	// TS 101 756 annex D.2.1: FIG 0/7 follows FIG 0/0, "When there is a reconfiguration, these positions
	// are maintained, but the FIG 0/7 alternately signals the Current and Next configurations in each
	// transmission frame. These rules apply even when repetition rates are lowered" - strictly, with the
	// reconfiguration allowance (the alternation)
	AddCheck("0/7",    "FIG 0/7",  "MCI, configuration information",              "in every 96 ms period, strictly; current and next alternate during a reconfiguration (TS 101 756 annex D.2.1)", P, 96, 0, true);
	// clause 4 asks for 96 ms here (only data components at 1 s), but the compliant example of
	// annex F signals FIG 0/8 for every component at 1 s - the latter is followed
	AddCheck("0/8p",   "FIG 0/8",  "MCI, per programme service component",        "at least every 1 s (annex F)", P, 1000);
	AddCheck("0/8d",   "FIG 0/8",  "MCI, per data service component",             "at least every 1 s", P, 1000);
	AddCheck("0/9",    "FIG 0/9",  "SI, country, LTO and international table",    "once per second", P, 1000);
	AddCheck("0/10",   "FIG 0/10", "SI, date and time",                           "once per second", P, 1000);
	AddCheck("0/13",   "FIG 0/13", "MCI, user applications per component",        "at least every 1 s", P, 1000);
	AddCheck("0/14",   "FIG 0/14", "MCI, FEC per packet mode sub-channel",        "every 96 ms", P, 96);
	AddCheck("0/17",   "FIG 0/17", "SI, programme type per service",              "once per second", P, 1000);
	AddCheck("0/18",   "FIG 0/18", "SI, announcement support per service",        "once per second", P, 1000);
	AddCheck("0/19s",  "FIG 0/19", "Start of announcement",                       "10 times per second for 5 seconds", B, 100, 5000);
	AddCheck("0/19c",  "FIG 0/19", "Continuation of announcement",                "once per second", P, 1000);
	AddCheck("0/19e",  "FIG 0/19", "End of announcement",                         "10 times per second for 2 seconds", B, 100, 2000);
	AddCheck("0/20",   "FIG 0/20", "SI, service component information",           "once per second", P, 1000);
	AddCheck("0/21db", "FIG 0/21", "Long form, database definition",              "all information at least every 2 minutes", P, 120000);
	AddCheck("0/21dbc","FIG 0/21", "Long form, database continuations",           "all information at least every 2 minutes", P, 120000);
	AddCheck("0/21cei","FIG 0/21", "Short form, CEI",                             "once per second for 5 seconds", B, 1000, 5000);
	AddCheck("0/24db", "FIG 0/24", "Long form, database definition",              "all information at least every 2 minutes", P, 120000);
	AddCheck("0/24dbc","FIG 0/24", "Long form, database continuations",           "all information at least every 2 minutes", P, 120000);
	AddCheck("0/24cei","FIG 0/24", "Short form, CEI",                             "once per second for 5 seconds", B, 1000, 5000);
	AddCheck("0/25",   "FIG 0/25", "SI, OE announcement support",                 "once per second", P, 1000);
	AddCheck("0/26s",  "FIG 0/26", "Start of OE announcement",                    "10 times per second for 5 seconds", B, 100, 5000);
	AddCheck("0/26c",  "FIG 0/26", "Continuation of OE announcement",             "once per second", P, 1000);
	AddCheck("0/26e",  "FIG 0/26", "End of OE announcement",                      "10 times per second for 2 seconds", B, 100, 2000);
	AddCheck("1",      "FIG 1/x",  "SI, labels (FIG 1/0, 1/1, 1/4, 1/5, 1/6)",    "once per second", P, 1000);
	AddCheck("2",      "FIG 2/x",  "SI, extended labels",                         "once per second", P, 1000);
	// TS 104 089 V1.1.1 clause 6.6.1: "The nominal repetition rate of FIG 0/15 is all information once per
	// second" - heartbeat, trigger, sustain or end alike
	AddCheck("0/15",   "FIG 0/15", "EWS information",                             "all information once per second (TS 104 089 clause 6.6.1)", P, 1000);
	// findings: each a non-compliance of its own, listed as events (doc/fig-analysis.md section 5.5)
	AddCheck("0/0pos", "FIG 0/0",  "Position in the FIC",                         "first FIG of the first FIB of every transmission frame (EN 300 401 clause 6.4.1)", B, 0);
	AddCheck("0/7pos", "FIG 0/7",  "Position in the FIC",                         "second FIG, in the FIB of FIG 0/0 (EN 300 401 clause 6.4.2)", B, 0);
	AddCheck("0/7cnt", "FIG 0/7",  "Reconfiguration counter (Count)",             "one more at each reconfiguration, unchanged otherwise (EN 300 401 clause 6.4.2)", B, 0);
	AddCheck("mcisvc", "FIG 0/7",  "MCI completeness, services",                  "FIG 0/7 Services = the services signalled by FIG 0/2 (EN 300 401 clause 6.4.2)", B, 0);
	AddCheck("mciref", "FIG 0/2",  "MCI completeness, components",                "every sub-channel (FIG 0/1) and packet mode component (FIG 0/3) of FIG 0/2 signalled (EN 300 401 clauses 6.2.1, 6.3.2)", B, 0);
	AddCheck("mcifec", "FIG 0/14", "MCI completeness, packet mode sub-channels",  "FIG 0/14 for every sub-channel carrying packet mode components (EN 300 401 clause 6.2.2)", B, 0);
	AddCheck("mci08",  "FIG 0/8",  "MCI completeness, FIG 0/8",                   "FIG 0/8 for every secondary component and every component with FIG 0/13 (EN 300 401 clause 6.3.5)", B, 0);
	// EN 300 401 clause 6.1: "During the six second period of the reconfiguration, the MCI that describes
	// the next configuration (...) shall be signalled within two consecutive 96ms periods" - FIG 0/8 and
	// 0/13 "within the one second repetition period"; judged while a reconfiguration is announced
	AddCheck("nmci",   "MCI next",  "MCI of the next configuration (C/N = 1)",    "within two consecutive 96 ms periods, during the reconfiguration (EN 300 401 clause 6.1)", P, 2 * 96);
	AddCheck("nmci1s", "MCI next",  "FIG 0/8 and 0/13 of the next configuration", "within the one second repetition period, during the reconfiguration (EN 300 401 clause 6.1)", P, 1000);
	// "should": a finding Degraded, not Not compliant (doc section 9.6)
	AddCheck("0/6e10", "FIG 0/6",  "Database entry within 10 s",                  "complete database entry of each key within 10 seconds (should, TS 103 176 clause 5.2.4.1)", B, 0);
	AddCheck("0/21e10","FIG 0/21", "Database entry within 10 s",                  "complete database entry of each key within 10 seconds (should, TS 103 176 clause 5.4.4.1)", B, 0);
	AddCheck("0/24e10","FIG 0/24", "Database entry within 10 s",                  "complete database entry of each key within 10 seconds (should, TS 103 176 clause 5.3.4.1)", B, 0);
	AddCheck("0/813",  "FIG 0/13", "FIG 0/8 and 0/13 in the same CIF",            "FIG 0/8 and FIG 0/13 of a component in the FIBs of the same CIF (should, EN 300 401 clause 6.1)", B, 0);
	// TS 101 756 annex D (normative), EN 300 401 V2.2.1: coding rules, each failure a finding (doc section 5.6)
	AddCheck("labels", "FIG 1/x",  "Labels of the services and components",       "a label for every service, every audio secondary component; none for a primary component (TS 101 756 annex D.2.2)", B, 0);
	AddCheck("c1",     "FIG 1/x",  "Coding",                                      "charset 0000, at most 8 characters in the short label (EN 300 401 clause 5.2.2.2)", B, 0);
	AddCheck("c0/6",   "FIG 0/6",  "Coding",                                      "no IdLQ 10 (TS 101 756 annex D.3.1.2)", B, 0);
	AddCheck("c0/9",   "FIG 0/9",  "Coding",                                      "a single FIG 0/9 (TS 101 756 annex D.3.1.3)", B, 0);
	AddCheck("c0/10",  "FIG 0/10", "Coding",                                      "the long form (TS 101 756 annex D.3.1.4)", B, 0);
	AddCheck("c0/17",  "FIG 0/17", "Coding",                                      "no language nor complementary code, a single PTy, static or dynamic (TS 101 756 annex D.3.1.5)", B, 0);
	AddCheck("c0/18",  "FIG 0/18", "Coding",                                      "at most 7 clusters, ASu bit 0 (alarm) not set (TS 101 756 annex D.3.1.6)", B, 0);
	AddCheck("c0/19",  "FIG 0/19", "Coding",                                      "no Cluster Id 0, no Region (TS 101 756 annex D.3.1.7, EN 300 401 clause 8.1.6.2)", B, 0);
	AddCheck("c0/21",  "FIG 0/21", "Coding",                                      "R&M and control field values defined only (TS 101 756 annex D.3.1.8, EN 300 401 clause 8.1.8)", B, 0);
	AddCheck("deprec", "FIG",      "Deprecated FIGs",                             "not signalled (strongly recommended, TS 101 756 annex D.3.3)", B, 0);
	checks["0/0"].no_allowance = true;
	// conformity, not repetition: rules on positions, counters, completeness, coding, the reconfiguration
	for(const char *id : {"reconf", "0/0pos", "0/7pos", "0/7cnt", "mcisvc", "mciref", "mcifec", "mci08", "0/6e10", "0/21e10", "0/24e10", "0/813",
			"labels", "c1", "c0/6", "c0/9", "c0/10", "c0/17", "c0/18", "c0/19", "c0/21", "deprec"})
		checks[id].conformity = true;
	for(const char *id : {"0/6dbc", "0/21dbc", "0/24dbc"})
		checks[id].no_first_wait = true;
	// "for the duration of the announcement" (EN 300 401 clause 8.1.6.2): an announcement in progress
	// without its continuation is a fault however long it lasts, not a signalling that stopped
	checks["0/19c"].announcement = true;
	checks["0/26c"].announcement = true;
	// EN 300 401 clauses 6.4.1 and 6.5 - one event per reconfiguration, judged over 1 s after the switch
	AddCheck("reconf", "FIG 0/0",  "Multiplex reconfiguration",                   "change flags 11, announced from 6 seconds in advance (recommended), stable for at least 6 seconds (EN 300 401)", B, 0, 1000);
}

void FIGAnalyzer::Reset() {
	std::lock_guard<std::mutex> lock(mutex);
	now_ms = 0;
	observed_ms = 0;
	frame_pos = 0;
	frame_index = -1;
	frame_modulus = 0;
	tf_offset = 0;
	tf = 0;
	next_config_tf = -1;
	prev_fct = -1;
	prev_fp = -1;
	fp_valid = true;
	discontinuity_pending = false;
	rejected_in_row = 0;
	frames = 0;
	frames_lost = 0;
	duplicates = 0;
	out_of_order = 0;
	discontinuities = 0;
	index_mismatches = 0;
	malformed_fields = 0;
	anomalies.clear();
	mismatch_open = false;
	mismatch_offset.clear();
	fib_in_frame = 0;
	fig_raw = nullptr;
	fig_raw_len = 0;
	fig_name.clear();
	missing.clear();
	missing_pruned_until_ms = 0;
	reconf = Reconfiguration();
	switches = 0;
	service_refs.clear();
	fig08_targets.clear();
	packet_subchannels.clear();
	fig07_services = -1;
	fig07_ms = 0;
	fig07_count = -1;
	fig07_switches = 0;
	completeness_tf = -1;
	pending_since.clear();
	open_findings.clear();
	fig_in_fib = 0;
	fib_starts_with_00 = false;
	fig08_in_frame.clear();
	fig13_in_frame.clear();
	fig09_last.clear();
	fig09_prev.clear();
	fig09_change_ms = 0;
	fig10_long_ms = -1;
	pty_sd.clear();
	last_switch_pos = -1;
	first_switch_ms = -1;
	last_switch_ms = -1;
	reconf_event = nullptr;
	fibs = 0;
	fib_crc_errors = 0;
	fig_bytes = 0;
	figs.clear();
	checks.clear();
	events.clear();
	open_cei.clear();
	clusters.clear();
	service_components.clear();
	InitChecks();
}

std::string FIGAnalyzer::FIGDescription(int type, int ext) {
	if(type == 0) {
		switch(ext) {
		case 0: return "Ensemble information";
		case 1: return "Basic sub-channel organization";
		case 2: return "Basic service and service component definition";
		case 3: return "Service component in packet mode";
		case 4: return "Service component with conditional access";
		case 5: return "Service component language";
		case 6: return "Service linking information";
		case 7: return "Configuration information";
		case 8: return "Service component global definition";
		case 9: return "Country, LTO and international table";
		case 10: return "Date and time";
		case 13: return "User application information";
		case 14: return "FEC sub-channel organization";
		case 15: return "EWS information";
		case 17: return "Programme Type";
		case 18: return "Announcement support";
		case 19: return "Announcement switching";
		case 20: return "Service component information";
		case 21: return "Frequency information";
		case 24: return "OE Services";
		case 25: return "OE Announcement support";
		case 26: return "OE Announcement switching";
		}
	} else if(type == 1 || type == 2) {
		std::string extended = type == 2 ? "extended " : "";
		switch(ext) {
		case 0: return "Ensemble " + extended + "label";
		case 1: return "Programme service " + extended + "label";
		case 4: return "Service component " + extended + "label";
		case 5: return "Data service " + extended + "label";
		case 6: return "X-PAD user application " + extended + "label";
		}
	} else if(type >= 3 && type <= 5) {
		return "Reserved";
	} else if(type == 6) {
		return "Conditional access";
	}
	return "";
}

std::string FIGAnalyzer::FormatInterval(double ms) {
	char buf[32];
	// in ms up to 10 s: the limits are whole transmission frames (e.g. 1056 ms for 1 s), which a
	// rounded "1.1 s" would blur
	if(ms < 10000)
		snprintf(buf, sizeof(buf), "%.0f ms", ms);
	else if(ms < 60000)
		snprintf(buf, sizeof(buf), "%.1f s", ms / 1000);
	else
		snprintf(buf, sizeof(buf), "%d:%02d min", (int) (ms / 60000), (int) (ms / 1000) % 60);
	return buf;
}

std::string FIGAnalyzer::AnnouncementTypeName(uint16_t asw) {
	if(!asw)
		return "none";
	std::string name;
	for(int type = 0; type < 16; type++)
		if(asw & (1 << type))
			name += (name.empty() ? "" : " + ") + FICDecoder::ConvertASuTypeToString(type);
	return name;
}


// --- anomalies -----------------------------------------------------------------
// a frame, by the frame index carried with it
std::string FIGAnalyzer::IndexText(int index, int modulus, int64_t pos) {
	switch(index >= 0 ? modulus : 0) {
	case 5000:
		return "DLFC " + std::to_string(index);
	case 1000:
		return "index " + std::to_string(index) + " (FCT " + std::to_string(index % 250) + ", FP " + std::to_string(index % 8) + ")";
	case 250:
		return "FCT " + std::to_string(index);
	default:
		return "frame #" + std::to_string(pos) + " (no frame index)";
	}
}

// the FIB being analysed: its number in its frame, and the frame
std::string FIGAnalyzer::FIBText() const {
	return "FIB " + std::to_string(fib_in_frame) + " of " + IndexText(frame_index, frame_modulus, frame_pos);
}

// the most recent series of that kind and key
FIGAnalyzer::Anomaly* FIGAnalyzer::LastAnomaly(AnomalyKind kind, const std::string& key) {
	for(std::list<Anomaly>::reverse_iterator it = anomalies.rbegin(); it != anomalies.rend(); ++it)
		if(it->kind == kind && it->key == key)
			return &*it;
	return nullptr;
}

// a new series - the oldest of its kind dropped beyond MAX_ANOMALIES_PER_KIND
FIGAnalyzer::Anomaly& FIGAnalyzer::NewAnomaly(AnomalyKind kind, const std::string& key) {
	size_t count = 0;
	for(const Anomaly& a : anomalies)
		if(a.kind == kind)
			count++;
	for(std::list<Anomaly>::iterator it = anomalies.begin(); count >= MAX_ANOMALIES_PER_KIND && it != anomalies.end();) {
		if(it->kind == kind) {
			it = anomalies.erase(it);
			count--;
		} else {
			++it;
		}
	}

	Anomaly anomaly;
	anomaly.id = ++anomaly_ids;
	anomaly.kind = kind;
	anomaly.key = key;
	anomaly.time = anomaly.last_time = time(nullptr);
	anomaly.t_ms = anomaly.last_ms = observed_ms;
	anomalies.push_back(anomaly);
	return anomalies.back();
}

void FIGAnalyzer::ExtendAnomaly(Anomaly& anomaly) {
	anomaly.last_time = time(nullptr);
	anomaly.last_ms = observed_ms;
}

// the series an anomaly belongs to: the most recent one of its kind and key if its last anomaly came
// less than ANOMALY_SERIES_MS ago (observation time), else a new one
FIGAnalyzer::Anomaly& FIGAnalyzer::AnomalySeries(AnomalyKind kind, const std::string& key) {
	Anomaly *last = LastAnomaly(kind, key);
	if(last && observed_ms - last->last_ms <= ANOMALY_SERIES_MS) {
		ExtendAnomaly(*last);
		return *last;
	}
	return NewAnomaly(kind, key);
}

// a malformed field (or a FIG running past its FIB) of the FIG being analysed: counted, and kept with
// the FIG's bytes (the first one of the series)
void FIGAnalyzer::Malformed(const std::string& what) {
	malformed_fields++;
	Anomaly& anomaly = AnomalySeries(AnomalyKind::MALFORMED, fig_name);
	if(anomaly.count++ == 0) {
		anomaly.what = what;
		anomaly.first = FIBText();
		for(size_t i = 0; i < fig_raw_len; i++)
			anomaly.bytes += (i ? " " : "") + Hex(fig_raw[i], 2);
	}
}

std::string FIGAnalyzer::AnomalyName(AnomalyKind kind) {
	switch(kind) {
	case AnomalyKind::CIF_COUNT:	return "FIG 0/0 CIF count mismatches";
	case AnomalyKind::FRAMES_LOST:	return "Frames lost";
	case AnomalyKind::DUPLICATES:	return "Duplicates dropped";
	case AnomalyKind::OUT_OF_ORDER:	return "Out of order frames dropped";
	case AnomalyKind::RECONNECTION:	return "Reconnections";
	case AnomalyKind::INDEX_JUMP:	return "Frame index jumps";
	case AnomalyKind::FIB_CRC:		return "FIB CRC errors";
	case AnomalyKind::MALFORMED:	return "Malformed fields";
	}
	return "";
}

std::string FIGAnalyzer::AnomalyDetail(const Anomaly& a) {
	bool several = a.count > 1;
	std::string first_last = several ? "first: " + a.first + ", last: " + a.last : a.first;
	switch(a.kind) {
	case AnomalyKind::CIF_COUNT:
		return several ? "offset " + a.key + " - " + first_last : a.first + " (offset " + a.key + ")";
	case AnomalyKind::FRAMES_LOST:
		if(a.groups <= 1)
			return a.first;
		return std::to_string(a.groups) + " gaps, the longest " + std::to_string(a.largest) + " frames - first: " + a.first + ", last: " + a.last;
	case AnomalyKind::RECONNECTION:
		return "signalled by the source - " + (several ? "first: before " + a.first + ", last: before " + a.last : "before " + a.first);
	case AnomalyKind::FIB_CRC:
		return several ? "in " + std::to_string(a.groups) + " frame" + (a.groups > 1 ? "s" : "") + " - " + first_last : a.first;
	case AnomalyKind::MALFORMED:
		return a.key + ": " + a.what + " - " + a.first + (several ? " (the first one)" : "") + ": " + a.bytes;
	default:
		return first_last;
	}
}


// --- time base -----------------------------------------------------------------
int FIGAnalyzer::FrameIndex(int dlfc, int fct, int fp, int& modulus) {
	// EDI: the DLFC, i.e. the CIF count modulo 5000
	if(dlfc >= 0 && dlfc < 5000) {
		modulus = 5000;
		return dlfc;
	}
	if(fct < 0 || fct >= 250) {
		modulus = 0;
		return -1;
	}

	// ETI: the CIF count modulo 1000, from FCT (CIF count mod 250) and FP (CIF count mod 8) - as long
	// as FP does follow the CIF count: FCT one on but FP not, or FCT and FP of different parity
	// (impossible for two counts of the same CIF), and FCT is used alone from then on
	if(fp_valid && fp >= 0) {
		bool fct_next = prev_fct >= 0 && (fct - prev_fct + 250) % 250 == 1;
		if((fct_next && prev_fp >= 0 && (fp - prev_fp + 8) % 8 != 1) || (fct & 1) != (fp & 1)) {
			fp_valid = false;
			fprintf(stderr, "FIGAnalyzer: FP doesn't follow the CIF count - frame index from FCT alone\n");
			// the FIG 0/0 cross-check so far was against an index now known to be wrong
			index_mismatches = 0;
			anomalies.remove_if([](const Anomaly& a) {return a.kind == AnomalyKind::CIF_COUNT;});
			mismatch_open = false;
		}
	}
	if(fp_valid && fp >= 0) {
		for(int index = fct; index < 1000; index += 250) {
			if(index % 8 == fp) {
				modulus = 1000;
				return index;
			}
		}
	}
	modulus = 250;
	return fct;
}

void FIGAnalyzer::AddMissing(int64_t first_tf, int64_t last_tf) {
	double start_ms = first_tf * TF_MS;
	double end_ms = last_tf * TF_MS;
	// merged with the previous range if it is the same or the next transmission frame
	if(!missing.empty() && start_ms <= missing.back().end_ms + TF_MS)
		missing.back().end_ms = std::max(missing.back().end_ms, end_ms);
	else
		missing.push_back({start_ms, end_ms});

	while(!missing.empty() && missing.front().end_ms < now_ms - MISSING_KEPT_MS) {
		missing_pruned_until_ms = missing.front().end_ms;
		missing.pop_front();
	}

	// a burst whose window contains missing data can't be judged
	for(Event& event : events) {
		if(!event.complete && event.judged && start_ms < event.t0_ms + event.window_ms + event.nominal_ms) {
			event.note = event.note.empty() ? "not judged (data missing)" : event.note + "; not judged (data missing)";
			event.judged = false;
		}
	}
}

// whether missing data may hide an occurrence between transmission frames a and b (excluded: an
// entity seen in a transmission frame is seen there, whatever else is missing in it)
bool FIGAnalyzer::MissingBetween(double a_ms, double b_ms) const {
	if(a_ms < missing_pruned_until_ms)
		return true;
	// the first range ending after a
	std::deque<MissingRange>::const_iterator it = std::upper_bound(missing.begin(), missing.end(), a_ms,
			[](double t, const MissingRange& r) {return t < r.end_ms;});
	return it != missing.end() && it->start_ms < b_ms;
}

// The interval from transmission frame a to b, as far as it can be measured. Missing data in between
// can only hide occurrences, i.e. make the interval look longer than it is: an interval within the
// limit is taken as is; a longer one spanning missing data is taken from its parts certainly free of
// missing data (up to the first transmission frame with missing data, from the last one) when one of
// them exceeds the limit too - a guaranteed lower bound; otherwise it isn't measurable.
double FIGAnalyzer::MeasureGap(double a_ms, double b_ms, double limit_ms, bool& measurable) const {
	measurable = true;
	double gap = b_ms - a_ms;
	if(gap <= limit_ms || !MissingBetween(a_ms, b_ms))
		return gap;

	// (a range may start before a or end after b: then the first/last transmission frame with missing
	// data in between is the one right after a/before b)
	double leading = 0;
	if(a_ms >= missing_pruned_until_ms) {
		std::deque<MissingRange>::const_iterator first = std::upper_bound(missing.begin(), missing.end(), a_ms,
				[](double t, const MissingRange& r) {return t < r.end_ms;});
		leading = std::max(first->start_ms - a_ms, TF_MS);
	}
	// the last range starting before b
	std::deque<MissingRange>::const_iterator last = std::lower_bound(missing.begin(), missing.end(), b_ms,
			[](const MissingRange& r, double t) {return r.start_ms < t;});
	double last_end_ms = last == missing.begin() ? missing_pruned_until_ms : std::prev(last)->end_ms;
	double trailing = b_ms - std::min(last_end_ms, b_ms - TF_MS);

	double part = std::max(leading, trailing);
	if(part > limit_ms)
		return part;
	measurable = false;
	return 0;
}

void FIGAnalyzer::Discontinuity() {
	std::lock_guard<std::mutex> lock(mutex);
	discontinuity_pending = true;
}


// --- feeding -----------------------------------------------------------------
void FIGAnalyzer::ProcessFIC(const uint8_t *data, size_t len, int dlfc, int fct, int fp) {
	std::lock_guard<std::mutex> lock(mutex);
	std::chrono::steady_clock::time_point clock = std::chrono::steady_clock::now();

	int modulus;
	int index = FrameIndex(dlfc, fct, fp, modulus);

	// frames since the previous one
	int64_t advance = 1;
	int64_t wraps = 0;		// whole wraps of the frame index, after a long outage
	bool jumped = false;	// the frame index has jumped
	bool discontinuity = discontinuity_pending;
	if(frames > 0 && index >= 0 && frame_index >= 0) {
		// FCT and FP, FCT alone and DLFC are counts of the same CIF with moduli dividing each other
		int m = std::min(modulus, frame_modulus);
		int d = (index % m - frame_index % m + m) % m;
		// the value congruent to d modulo m closest to the time elapsed since the previous frame: d
		// itself (normal, a few frames lost) or d - m (a frame older than the previous one) as long
		// as frames come in at their pace or faster (a file); whole wraps added after a long outage
		double elapsed_frames = std::chrono::duration<double, std::milli>(clock - frame_clock).count() / FRAME_MS;
		wraps = (int64_t) std::floor((elapsed_frames - d) / m + 0.5);
		advance = d + wraps * m;

		if(advance <= 0) {
			if(++rejected_in_row < RESYNC_AFTER_REJECTED) {
				bool duplicate = advance == 0;
				if(duplicate)
					duplicates++;
				else
					out_of_order++;
				std::string text = IndexText(index, modulus, frame_pos) + (duplicate ? "" : " after " + IndexText(frame_index, frame_modulus, frame_pos));
				Anomaly& anomaly = AnomalySeries(duplicate ? AnomalyKind::DUPLICATES : AnomalyKind::OUT_OF_ORDER, "");
				if(anomaly.count++ == 0)
					anomaly.first = text;
				anomaly.last = text;
				return;
			}
			// the frame index has jumped: resync on it, the time elapsed being all there is to go by
			advance = std::max<int64_t>(1, std::llround(elapsed_frames));
			discontinuity = true;
			jumped = true;
		}
		if(advance > 1) {
			frames_lost += advance - 1;
			discontinuity = true;
		}
	}
	rejected_in_row = 0;
	bool reconnected = discontinuity_pending;
	discontinuity_pending = false;

	int64_t prev_pos = frame_pos;
	if(frames > 0)
		frame_pos += advance;

	// the transmission frame: aligned on the CIF count (from the frame index if its modulus is a
	// multiple of 4, else from FIG 0/0 - see ProcessFIG0), never going back
	if(index >= 0 && modulus % FRAMES_PER_TF == 0)
		tf_offset = (int) (((index - frame_pos) % FRAMES_PER_TF + FRAMES_PER_TF) % FRAMES_PER_TF);
	int64_t prev_tf = tf;
	int64_t frame_tf = (frame_pos + tf_offset) / FRAMES_PER_TF;
	tf = frames > 0 ? std::max(frame_tf, prev_tf) : frame_tf;
	now_ms = tf * TF_MS;
	observed_ms = (frame_pos + 1) * FRAME_MS;

	if(frames > 0 && discontinuity) {
		discontinuities++;
		// the transmission frames of the frames lost - or, if none (e.g. a reconnection without
		// any), this one, so that intervals across the discontinuity are known to span it
		if(advance > 1)
			AddMissing(std::max(prev_tf, (prev_pos + 1 + tf_offset) / FRAMES_PER_TF), std::max(prev_tf, (frame_pos - 1 + tf_offset) / FRAMES_PER_TF));
		else
			AddMissing(tf, tf);

		// the anomalies, between the previous frame (frame_index: not updated yet) and this one
		std::string from = IndexText(frame_index, frame_modulus, prev_pos);
		std::string to = IndexText(index, modulus, frame_pos);
		if(reconnected) {
			Anomaly& anomaly = AnomalySeries(AnomalyKind::RECONNECTION, "");
			if(anomaly.count++ == 0)
				anomaly.first = to;
			anomaly.last = to;
		}
		if(jumped) {
			std::string text = from + " → " + to + ", resynced after " + std::to_string(RESYNC_AFTER_REJECTED) + " frames in a row behind " + from +
					"; from the time elapsed, " + (advance > 1 ? std::to_string(advance - 1) + " frame(s) lost" : "no frame lost");
			Anomaly& anomaly = AnomalySeries(AnomalyKind::INDEX_JUMP, "");
			if(anomaly.count++ == 0)
				anomaly.first = text;
			anomaly.last = text;
		} else if(advance > 1) {
			std::string text = from + " → " + to;
			if(wraps > 0)
				text += " over " + std::to_string(wraps) + " wrap(s) of the frame index, from the time elapsed";
			Anomaly& anomaly = AnomalySeries(AnomalyKind::FRAMES_LOST, "");
			if(anomaly.groups++ == 0)
				anomaly.first = text;
			anomaly.last = text;
			anomaly.count += advance - 1;
			anomaly.largest = std::max<uint64_t>(anomaly.largest, advance - 1);
		}
	}
	frame_index = index;
	frame_modulus = modulus;
	frame_clock = clock;
	prev_fct = fct;
	prev_fp = fp;
	frames++;

	// the first CIF of an announced next configuration: it applies from now on
	if(reconf.announced && frame_pos >= reconf.switch_pos)
		Reconfigure();

	// the bursts whose window is over: before this frame's FIBs, so that a repetition after the
	// window isn't counted in it
	CloseExpiredEvents();

	// the completeness of the MCI, once per transmission frame - at its first frame, the previous
	// transmission frame being complete
	if(frames > 1 && tf != completeness_tf)
		CheckCompleteness();
	completeness_tf = tf;

	size_t fib_count = len / 32;
	fig08_in_frame.clear();
	fig13_in_frame.clear();
	for(fib_in_frame = 0; fib_in_frame < fib_count; fib_in_frame++)
		ProcessFIB(data + fib_in_frame * 32);
	CheckSameCIF();

	CloseExpiredEvents();
}

void FIGAnalyzer::ProcessFIB(const uint8_t *fib) {
	fibs++;

	uint16_t crc_stored = fib[30] << 8 | fib[31];
	uint16_t crc_calced = CalcCRC::CalcCRC_CRC16_CCITT.Calc(fib, 30);
	if(crc_stored != crc_calced) {
		fib_crc_errors++;
		AddMissing(tf, tf);
		std::string text = FIBText();
		Anomaly& anomaly = AnomalySeries(AnomalyKind::FIB_CRC, "");
		if(anomaly.count++ == 0)
			anomaly.first = text;
		anomaly.last = text;
		if(anomaly.last_pos != frame_pos) {
			anomaly.groups++;
			anomaly.last_pos = frame_pos;
		}
		return;
	}

	fib_starts_with_00 = false;
	fig_in_fib = 0;
	for(size_t offset = 0; offset < 30 && fib[offset] != 0xFF; fig_in_fib++) {
		int type = fib[offset] >> 5;
		size_t len = fib[offset] & 0x1F;
		fig_raw = fib + offset;
		offset++;
		if(offset + len > 30) {
			// a FIG running past the end of the FIB data field: the rest of the FIB is skipped
			fig_raw_len = 30 - (offset - 1);
			fig_name = FIGName(type, fib + offset, 30 - offset);
			Malformed("FIG of " + std::to_string(1 + len) + " bytes at byte " + std::to_string(offset - 1) + " of the FIB, past the end of its data field (30 bytes)");
			break;
		}

		fig_raw_len = 1 + len;
		fig_bytes += 1 + len;
		if(type == 0 && len >= 1) {
			if(fig_in_fib == 0 && (fib[offset] & 0x1F) == 0)
				fib_starts_with_00 = true;
			CheckPositions(fib + offset, len);
		}
		ProcessFIG(type, fib + offset, len);
		offset += len;
	}
}

void FIGAnalyzer::ProcessFIG(int type, const uint8_t *data, size_t len) {
	if(len < 1)
		return;

	// the FIG itself, whatever its content
	int ext = -1;
	if(type == 0)
		ext = data[0] & 0x1F;
	else if(type == 1 || type == 2)
		ext = data[0] & 0x07;
	std::string name = FIGName(type, data, len);
	fig_name = name;
	Fig& fig = figs[name];
	if(fig.gaps.count == 0) {
		fig.description = FIGDescription(type, ext);
	} else if(now_ms != fig.gaps.last_ms) {
		// no requirement at this level: any interval spanning missing data from its certain parts
		bool measurable;
		double gap = MeasureGap(fig.gaps.last_ms, now_ms, 0, measurable);
		if(measurable)
			fig.gaps.AddGap(gap);
		else
			fig.gaps.unmeasurable++;
	}
	fig.gaps.Occurred(now_ms);
	fig.bytes += 1 + len;

	// "It is strongly recommended NOT to signal these FIGs" (TS 101 756 annex D.3.3)
	checks["deprec"].evaluated = true;
	if((type == 0 && (ext == 11 || ext == 12 || ext == 16 || ext == 22 || ext == 27 || ext == 28)) || ((type == 1 || type == 2) && ext == 3) || (type == 2 && ext == 7))
		Finding("deprec", name, "Deprecated FIG signalled", name + " is deprecated", false, FIGVerdict::DEGRADED);

	switch(type) {
	case 0:
		ProcessFIG0(data, len);
		break;
	case 1:
		ProcessFIG1(data, len);
		break;
	case 2:
		ProcessFIG2(data, len);
		break;
	}
}

void FIGAnalyzer::ProcessFIG0(const uint8_t *data, size_t len) {
	bool cn = data[0] & 0x80;
	bool oe = data[0] & 0x40;
	bool pd = data[0] & 0x20;
	int ext = data[0] & 0x1F;
	data++;
	len--;

	size_t sid_len = pd ? 4 : 2;
	auto read_sid = [&](size_t offset) -> uint32_t {
		return pd ? (uint32_t) data[offset] << 24 | data[offset + 1] << 16 | data[offset + 2] << 8 | data[offset + 3] :
				(uint32_t) (data[offset] << 8 | data[offset + 1]);
	};
	auto sid_name = [&](uint32_t sid) {return "SId " + Hex(sid, pd ? 8 : 4);};
	// a field cut short by the end of the FIG can't be decoded reliably: not counted, but counted as
	// a malformed field (the rest of the FIG is then skipped) - its bytes counted from the FIG header
	// (byte 0), data[0] being byte 2
	auto fits = [&](size_t offset, size_t field_len) {
		if(offset + field_len <= len)
			return true;
		Malformed("field at bytes " + std::to_string(offset + 2) + " to " + std::to_string(offset + field_len + 1) +
				", past the end of the FIG (" + std::to_string(len + 2) + " bytes)");
		return false;
	};

	// MCI of the next configuration: a reconfiguration is being prepared (see VerdictGap)
	if(cn && !oe && (ext == 1 || ext == 2 || ext == 3 || ext == 4 || ext == 7 || ext == 8 || ext == 13 || ext == 14))
		next_config_tf = tf;

	// FIG 0/6, 0/21, 0/24 use C/N and OE for their own purposes (database start/continuation,
	// other ensemble); 0/19 and 0/26 are temporary signalling - handled first
	switch(ext) {
	case 6:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, 2))
				break;
			bool id_list_flag = data[offset] & 0x80;
			bool sh = data[offset] & 0x20;
			bool ils = data[offset] & 0x10;
			int lsn = (data[offset] & 0x0F) << 8 | data[offset + 1];
			uint64_t key = Key(pd, (sh ? 2 : 0) | (ils ? 1 : 0), lsn);
			std::string name = "LSN " + Hex(lsn, 3) + (sh ? ", hard" : ", soft") + (ils ? ", international" : "") + (pd ? ", data" : "");

			if(!id_list_flag) {
				offset += 2;
				// short form: activation state (C/N = 1, a control function) or CEI (C/N = 0)
				if(cn)
					Occurrence("0/6act", key, name);
				else
					CEI("0/6cei", key, name);
				continue;
			}

			// long form: start of database (C/N = 0) or continuation; both carry the activation state
			if(!fits(offset, 3))
				break;
			size_t field_len = 3 + (data[offset + 2] & 0x0F) * (pd ? 4 : (ils ? 3 : 2));
			if(!fits(offset, field_len))
				break;
			const uint8_t *field = data + offset;
			offset += field_len;

			// "linkage sets shall not have Ids for FM without RDS or AM without AMSS (i.e. IdLQ = 10 is not
			// used; no dummy identifiers)" (TS 101 756 annex D.3.1.2)
			checks["c0/6"].evaluated = true;
			if(((field[2] >> 5) & 0x03) == 2)
				Finding("c0/6", name, "IdLQ 10 (reserved)", "an Id list with IdLQ 10 - no Ids for FM without RDS or AM without AMSS", false);

			Occurrence("0/6act", key, name);
			if(cn) {
				Continuation("0/6db", key, name);
				// its content without the LA flag (the activation state may change)
				DatabaseContinuation("0/6dbc", key, name + ", " + std::to_string(field[2] & 0x0F) + " Id(s)", field, field_len, 0, 0x40);
			} else {
				Occurrence("0/6db", key, name);
			}
		}
		return;
	case 21:
		for(size_t group_offset = 0; group_offset < len;) {
			if(!fits(group_offset, 2))
				break;
			size_t length_of_fi_list = data[group_offset + 1] & 0x1F;
			group_offset += 2;
			if(!fits(group_offset, length_of_fi_list))
				break;
			size_t fi_list_end = group_offset + length_of_fi_list;

			for(size_t offset = group_offset; offset < fi_list_end;) {
				size_t length_of_freq_list = offset + 3 <= fi_list_end ? data[offset + 2] & 0x07 : 0;
				if(offset + 3 + length_of_freq_list > fi_list_end) {
					Malformed("frequency list at bytes " + std::to_string(offset + 2) + " to " + std::to_string(offset + length_of_freq_list + 4) +
							", past the end of its FI list (byte " + std::to_string(fi_list_end + 1) + ")");
					break;
				}
				uint16_t id = data[offset] << 8 | data[offset + 1];
				int rm = (data[offset + 2] >> 4) & 0x0F;
				const uint8_t *fi = data + offset;
				// only the R&M codes defined (TS 101 756 annex D.3.1.8: no FM without RDS, no AM) and, for a DAB
				// ensemble, the control fields defined (no Region Id, no transmission mode II, III or IV)
				checks["c0/21"].evaluated = true;
				if(rm != 0 && rm != 6 && rm != 8 && rm != 14)
					Finding("c0/21", "Id " + Hex(id, 4), "R&M " + std::to_string(rm >> 3) + std::to_string((rm >> 2) & 1) + std::to_string((rm >> 1) & 1) + std::to_string(rm & 1) + " (reserved)",
							"only DAB (0000), DRM (0110), FM with RDS (1000) and AMSS (1110) are defined", false);
				else if(rm == 0)
					for(size_t f = 0; f + 3 <= length_of_freq_list; f += 3)
						if((fi[3 + f] >> 3) > 3)
							Finding("c0/21", "EId " + Hex(id, 4), "Control field reserved", "control field " + std::to_string(fi[3 + f] >> 3) +
									" - only geographically adjacent or not, with or without transmission mode I, are defined", false);
				offset += 3 + length_of_freq_list;

				static const char *ranges[16] = {"DAB", "?", "?", "?", "?", "?", "DRM", "?", "FM", "?", "?", "?", "?", "?", "AMSS", "?"};
				uint64_t key = Key(oe, id, rm);
				std::string name = std::string(rm == 8 ? "PI " : rm == 0 ? "EId " : "Id ") + Hex(id, 4) + " (" + ranges[rm] + ")" + (oe ? ", other ensemble/service" : "");

				// no frequencies: a CEI with C/N = 0, a control function with C/N = 1
				if(length_of_freq_list == 0) {
					if(!cn)
						CEI("0/21cei", key, name);
				} else if(cn) {
					Continuation("0/21db", key, name);
					// its content without the continuity flag
					DatabaseContinuation("0/21dbc", key, name + ", list of " + std::to_string(length_of_freq_list) + " byte(s)", fi, 3 + length_of_freq_list, 2, 0x08);
				} else {
					Occurrence("0/21db", key, name);
				}
			}
			group_offset = fi_list_end;
		}
		return;
	case 24:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, sid_len + 1))
				break;
			uint32_t sid = read_sid(offset);
			int number_of_eids = data[offset + sid_len] & 0x0F;
			size_t field_len = sid_len + 1 + number_of_eids * 2;
			if(!fits(offset, field_len))
				break;
			const uint8_t *field = data + offset;
			offset += field_len;

			uint64_t key = Key(oe ? 2 | pd : pd, sid);
			std::string name = sid_name(sid) + (oe ? ", not in tuned ensemble" : "");

			// no EIds: a CEI with C/N = 0, a control function with C/N = 1
			if(number_of_eids == 0) {
				if(!cn)
					CEI("0/24cei", key, name);
			} else if(cn) {
				Continuation("0/24db", key, name);
				std::string eids;
				for(int e = 0; e < number_of_eids; e++)
					eids += (e ? " " : "") + Hex(field[sid_len + 1 + 2 * e] << 8 | field[sid_len + 2 + 2 * e], 4);
				DatabaseContinuation("0/24dbc", key, name + ", EId(s) " + eids, field, field_len, -1, 0);
			} else {
				Occurrence("0/24db", key, name);
			}
		}
		return;
	case 19:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, 4))
				break;
			// b6 of the last byte is Rfa in EN 300 401 V2; in V1 it was the Region flag, adding a byte
			size_t field_len = data[offset + 3] & 0x40 ? 5 : 4;
			if(!fits(offset, field_len))
				break;
			uint8_t cid = data[offset];
			uint16_t asw = data[offset + 1] << 8 | data[offset + 2];
			bool new_flag = data[offset + 3] & 0x80;
			// "ClusterID = 0 is no longer permitted" (TS 101 756 annex D.3.1.7); no Region (V1)
			checks["c0/19"].evaluated = true;
			if(cid == 0)
				Finding("c0/19", "Cluster 00", "Cluster Id 0", "Cluster Id 0 is no longer permitted", false);
			if(field_len == 5)
				Finding("c0/19", "Cluster " + Hex(cid, 2), "Region signalled (Rfa bit set)", "the Region flag and Region Id of EN 300 401 V1 were removed", false);
			offset += field_len;
			Announcement("0/19", Key(0, cid), "Cluster " + Hex(cid, 2), asw, new_flag);
		}
		return;
	case 15:
		// EWS: any FIG 0/15 (heartbeat, trigger, sustain, end; C/N and OE have their own meaning)
		Occurrence("0/15", 0, "EWS signalling");
		return;
	case 26:
		// one entity per OE cluster and target service (an announcement can be signalled for
		// several other ensembles at once, each with its own target)
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, 6))
				break;
			uint8_t cid = data[offset];
			uint16_t asw = data[offset + 1] << 8 | data[offset + 2];
			bool new_flag = data[offset + 3] & 0x80;
			uint16_t target_sid = data[offset + 4] << 8 | data[offset + 5];
			offset += 6;
			Announcement("0/26", Key(cid, target_sid), "OE cluster " + Hex(cid, 2) + ", target SId " + Hex(target_sid, 4), asw, new_flag);
		}
		return;
	}

	// the remaining FIGs: only the tuned ensemble - and for MCI, the next configuration too (C/N = 1),
	// collected while a reconfiguration is announced (see MCI)
	bool next_mci = ext == 1 || ext == 2 || ext == 3 || ext == 8 || ext == 13 || ext == 14;
	// FIG 0/7 of the next configuration, while a reconfiguration is announced: checked at the switch
	if(ext == 7 && cn && !oe && len >= 2 && reconf.announced) {
		reconf.next07_services = data[0] >> 2;
		reconf.next07_count = (data[0] & 0x03) << 8 | data[1];
		Occurrence("nmci", Hash64("0/7"), "FIG 0/7");
	}
	if(oe || (cn && !next_mci))
		return;

	switch(ext) {
	case 0:
		if(!fits(0, 4))
			break;
		Occurrence("0/0", 0, "Ensemble");
		// cross-check: the CIF count (EN 300 401 clause 6.4.1) is the one of the frame carrying it; with
		// FCT alone (modulus 250), it gives the alignment of the transmission frames
		if((data[2] & 0x1F) < 20 && data[3] < 250 && frame_index >= 0 && frame_modulus % FRAMES_PER_TF)
			tf_offset = (int) ((((data[2] & 0x1F) * 250 + data[3] - frame_pos) % FRAMES_PER_TF + FRAMES_PER_TF) % FRAMES_PER_TF);
		if(frame_index >= 0) {
			int cif_high = data[2] & 0x1F;
			int cif_low = data[3];
			int cif = cif_high * 250 + cif_low;
			if(cif_high < 20 && cif_low < 250 && cif % frame_modulus != frame_index) {
				if(index_mismatches == 0)
					fprintf(stderr, "FIGAnalyzer: FIG 0/0 CIF count %d doesn't match the frame index %d (modulo %d)\n",
							cif, frame_index, frame_modulus);
				index_mismatches++;

				// a series as long as the FIG 0/0 that follow mismatch by the same offset (from -M/2 + 1 to M/2)
				int offset = ((cif - frame_index) % frame_modulus + frame_modulus) % frame_modulus;
				if(offset > frame_modulus / 2)
					offset -= frame_modulus;
				std::string key = (offset > 0 ? "+" : "") + std::to_string(offset);
				std::string text = "CIF count " + std::to_string(cif) + " vs " + IndexText(frame_index, frame_modulus, frame_pos);
				Anomaly *anomaly = mismatch_open && mismatch_offset == key ? LastAnomaly(AnomalyKind::CIF_COUNT, key) : nullptr;
				if(anomaly)
					ExtendAnomaly(*anomaly);
				else
					anomaly = &NewAnomaly(AnomalyKind::CIF_COUNT, key);
				if(anomaly->count++ == 0)
					anomaly->first = text;
				anomaly->last = text;
				mismatch_open = true;
				mismatch_offset = key;
			} else if(cif_high < 20 && cif_low < 250) {
				mismatch_open = false;
			}
		}
		// a reconfiguration announced (change flags "11"; "01" and "10", legacy, are recognized - but
		// no longer allowed in transmission, see Reconfigure) with the occurrence change, or no longer
		if(data[2] >> 6) {
			if(fits(0, 5))
				ReconfigurationAnnounced(data[2] >> 6, data[4], data[3]);
		} else if(reconf.announced) {
			ReconfigurationWithdrawn();
		}
		break;
	case 1:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, 3))
				break;
			int subchid = data[offset] >> 2;
			size_t field_len = data[offset + 2] & 0x80 ? 4 : 3;	// long/short form
			if(!fits(offset, field_len))
				break;
			offset += field_len;
			MCI(cn, "0/1", Key(0, subchid), "SubChId " + std::to_string(subchid));
		}
		break;
	case 2:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, sid_len + 1))
				break;
			uint32_t sid = read_sid(offset);
			int number_of_comps = data[offset + sid_len] & 0x0F;
			size_t field_len = sid_len + 1 + number_of_comps * 2;
			if(!fits(offset, field_len))
				break;
			// the components: TMId, then the SubChId (stream mode) or the SCId (packet mode)
			std::vector<ComponentRef> refs;
			for(int c = 0; c < number_of_comps; c++) {
				const uint8_t *comp = data + offset + sid_len + 1 + 2 * c;
				int tmid = comp[0] >> 6;
				bool primary = comp[1] & 0x02;
				if(tmid == 0 || tmid == 1)
					refs.push_back({tmid, comp[1] >> 2, primary});
				else if(tmid == 3)
					refs.push_back({tmid, (comp[0] & 0x3F) << 6 | comp[1] >> 2, primary});
			}
			offset += field_len;
			MCI(cn, "0/2", Key(pd, sid), sid_name(sid));
			if(!cn) {
				service_components[Key(pd, sid)] = number_of_comps;
				service_refs[Key(pd, sid)] = refs;
			}
		}
		break;
	case 3:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, 5))
				break;
			int scid = data[offset] << 4 | data[offset + 1] >> 4;
			size_t field_len = data[offset + 1] & 0x01 ? 7 : 5;	// with CAOrg
			if(!fits(offset, field_len))
				break;
			if(!cn)
				packet_subchannels[scid] = data[offset + 3] >> 2;
			offset += field_len;
			MCI(cn, "0/3", Key(0, scid), "SCId " + std::to_string(scid));
		}
		break;
	case 5:
		for(size_t offset = 0; offset < len;) {
			if(data[offset] & 0x80) {
				// long form: SCId
				if(!fits(offset, 3))
					break;
				int scid = (data[offset] & 0x0F) << 8 | data[offset + 1];
				Occurrence("0/5", Key(2, scid), "SCId " + std::to_string(scid));
				offset += 3;
			} else {
				// short form: SubChId - its Rfu bit (b6, the MSC/FIC flag of EN 300 401 V1, for a FIDCId)
				// "reserved for future use of the SubChId field": set, it is a feature not known here
				if(!fits(offset, 2))
					break;
				bool rfu = data[offset] & 0x40;
				int id = data[offset] & 0x3F;
				if(!rfu)
					Occurrence("0/5", Key(0, id), "SubChId " + std::to_string(id));
				offset += 2;
			}
		}
		break;
	case 7:
		if(fits(0, 2)) {
			Occurrence("0/7", 0, "Ensemble");
			// Services (MCI completeness, see CheckCompleteness) and Count: "this modulo-1 024 binary counter
			// increments by one for every multiplex reconfiguration" (EN 300 401 clause 6.4.2)
			int count = (data[0] & 0x03) << 8 | data[1];
			fig07_services = data[0] >> 2;
			fig07_ms = now_ms;
			if(fig07_count >= 0) {
				checks["0/7cnt"].evaluated = true;
				int reconfigurations = switches - fig07_switches;
				int expected = (fig07_count + reconfigurations) % 1024;
				if(count != expected)
					Finding("0/7cnt", "Ensemble", reconfigurations == 0 ? "Count changed without a reconfiguration" :
							count == fig07_count ? "Count not incremented at the reconfiguration" : "Count not incremented by one at the reconfiguration",
							"Count " + std::to_string(fig07_count) + " → " + std::to_string(count) + " (expected " + std::to_string(expected) + ") after " +
							std::to_string(reconfigurations) + " reconfiguration(s)", false);
			}
			fig07_count = count;
			fig07_switches = switches;
		}
		break;
	case 8:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, sid_len + 2))
				break;
			uint32_t sid = read_sid(offset);
			bool ext_flag = data[offset + sid_len] & 0x80;
			int scids = data[offset + sid_len] & 0x0F;
			bool ls_flag = data[offset + sid_len + 1] & 0x80;
			size_t field_len = sid_len + 1 + (ls_flag ? 2 : 1) + (ext_flag ? 1 : 0);
			if(!fits(offset, field_len))
				break;
			offset += field_len;
			MCI(cn, pd ? "0/8d" : "0/8p", Key(0, sid, scids), sid_name(sid) + ", SCIdS " + std::to_string(scids));
			if(!cn) {
				fig08_in_frame.insert(Key(pd, sid, scids));
				// the component it defines: short form: SubChId (b6 Rfu), long form: SCId
				const uint8_t *comp = data + offset - field_len + sid_len + 1;
				fig08_targets[Key(pd, sid, scids)] = ls_flag ? std::make_pair(true, (comp[0] & 0x0F) << 8 | comp[1]) : std::make_pair(false, comp[0] & 0x3F);
			}
		}
		break;
	case 9:
		if(fits(0, 3)) {
			Occurrence("0/9", 0, "Ensemble");
			// "there shall be a single FIG 0/9 per ensemble" (TS 101 756 annex D.3.1.3): two contents
			// alternating (A, B, A within 10 s) are more than one FIG 0/9
			std::vector<uint8_t> content(data, data + len);
			checks["c0/9"].evaluated = true;
			if(content != fig09_last) {
				if(content == fig09_prev && now_ms - fig09_change_ms <= 10000)
					Finding("c0/9", "Ensemble", "More than one FIG 0/9", "different FIG 0/9 alternating", false);
				fig09_prev = fig09_last;
				fig09_last = content;
				fig09_change_ms = now_ms;
			}
		}
		break;
	case 10:
		// short form, or long form (UTC flag) with seconds and milliseconds
		if(fits(0, 4) && fits(0, data[2] & 0x08 ? 6 : 4)) {
			Occurrence("0/10", 0, "Date and time");
			if(data[2] & 0x08)
				fig10_long_ms = now_ms;
		}
		break;
	case 13:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, sid_len + 1))
				break;
			uint32_t sid = read_sid(offset);
			int scids = data[offset + sid_len] >> 4;
			int number_of_uas = data[offset + sid_len] & 0x0F;
			size_t field_len = sid_len + 1;
			bool complete = true;
			for(int i = 0; i < number_of_uas && complete; i++) {
				complete = fits(offset, field_len + 2) && fits(offset, field_len + 2 + (data[offset + field_len + 1] & 0x1F));
				if(complete)
					field_len += 2 + (data[offset + field_len + 1] & 0x1F);
			}
			if(!complete)
				break;
			offset += field_len;
			MCI(cn, "0/13", Key(pd, sid, scids), sid_name(sid) + ", SCIdS " + std::to_string(scids));
			if(!cn)
				fig13_in_frame.insert(Key(pd, sid, scids));
		}
		break;
	case 14:
		for(size_t offset = 0; offset < len; offset++) {
			int subchid = data[offset] >> 2;
			MCI(cn, "0/14", Key(0, subchid), "SubChId " + std::to_string(subchid));
		}
		break;
	case 17:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, 4))
				break;
			uint32_t sid = data[offset] << 8 | data[offset + 1];
			// b5/b4 are Rfu in EN 300 401 V2; in V1 they were the L and CC flags, adding a byte each
			size_t field_len = 4 + (data[offset + 2] & 0x20 ? 1 : 0) + (data[offset + 2] & 0x10 ? 1 : 0);
			if(!fits(offset, field_len))
				break;
			// TS 101 756 annex D.3.1.5: no language field nor complementary code, "only a single programme
			// type per service, either static or dynamic (but not both)" - S/D going back and forth within
			// 10 s is both
			checks["c0/17"].evaluated = true;
			if(data[offset + 2] & 0x30)
				Finding("c0/17", "SId " + Hex(sid, 4), "Language or complementary code (removed)", "the L and CC flags of EN 300 401 V1 set", false);
			int sd = data[offset + 2] >> 7;
			std::map<uint32_t, std::pair<int, double>>::iterator pty = pty_sd.find(sid);
			if(pty == pty_sd.end()) {
				pty_sd[sid] = std::make_pair(sd, -1.0);
			} else if(pty->second.first != sd) {
				if(pty->second.second >= 0 && now_ms - pty->second.second <= 10000)
					Finding("c0/17", "SId " + Hex(sid, 4), "Both a static and a dynamic PTy", "the S/D flag alternating", false);
				pty->second = std::make_pair(sd, now_ms);
			}
			offset += field_len;
			Occurrence("0/17", Key(0, sid), "SId " + Hex(sid, 4));
		}
		break;
	case 18:
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, 5))
				break;
			uint32_t sid = data[offset] << 8 | data[offset + 1];
			// number of clusters: 3 bits after 5 Rfa bits (zero) in EN 300 401 V2, 5 bits in V1 - read
			// as 5 bits, right for both
			size_t field_len = 5 + (data[offset + 4] & 0x1F);
			if(!fits(offset, field_len))
				break;
			// TS 101 756 annex D.3.1.6: at most 7 clusters (3 bits), "the ASu bit 0 (alarm) shall not be set"
			checks["c0/18"].evaluated = true;
			if((data[offset + 4] & 0x1F) > 7)
				Finding("c0/18", "SId " + Hex(sid, 4), "More than 7 clusters", std::to_string(data[offset + 4] & 0x1F) + " clusters", false);
			if(data[offset + 3] & 0x01)
				Finding("c0/18", "SId " + Hex(sid, 4), "ASu bit 0 (alarm) set", "alarm support is signalled by FIG 0/0 (Al flag)", false);
			offset += field_len;
			Occurrence("0/18", Key(0, sid), "SId " + Hex(sid, 4));
		}
		break;
	case 20:
		// service component information: per service component, while signalled
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, sid_len + 1))
				break;
			uint32_t sid = read_sid(offset);
			int scids = data[offset + sid_len] >> 4;
			bool sc_flag = data[offset + sid_len] & 0x01;
			// then the SC description (if SC flag), the date-time with the SId and EId flags (3 bytes)
			size_t flags_end = sid_len + 1 + (sc_flag ? 1 : 0) + 3;
			if(!fits(offset, flags_end))
				break;
			bool sid_flag = data[offset + flags_end - 1] & 0x02;
			bool eid_flag = data[offset + flags_end - 1] & 0x01;
			size_t field_len = flags_end + (sid_flag ? sid_len : 0) + (eid_flag ? 2 : 0);
			if(!fits(offset, field_len))
				break;
			offset += field_len;
			Occurrence("0/20", Key(pd, sid, scids), sid_name(sid) + ", SCIdS " + std::to_string(scids));
		}
		break;
	case 25:
		// OE announcement support: per service
		for(size_t offset = 0; offset < len;) {
			if(!fits(offset, 5))
				break;
			uint32_t sid = data[offset] << 8 | data[offset + 1];
			size_t field_len = 5 + ((data[offset + 4] & 0x03) + 1) * 3;	// 1 to 4 targets
			if(!fits(offset, field_len))
				break;
			offset += field_len;
			Occurrence("0/25", Key(0, sid), "SId " + Hex(sid, 4));
		}
		break;
	}
}

// the identifier field of a label (FIG 1, FIG 2), as a key and a name; false if truncated
static bool LabelIdentifier(int ext, const uint8_t *data, size_t len, size_t& id_len, uint64_t& key, std::string& name) {
	switch(ext) {
	case 0:
		id_len = 2;
		if(len < id_len)
			return false;
		key = Key(0, data[0] << 8 | data[1]);
		name = "Ensemble label, EId " + Hex(data[0] << 8 | data[1], 4);
		return true;
	case 1:
		id_len = 2;
		if(len < id_len)
			return false;
		key = Key(1, data[0] << 8 | data[1]);
		name = "Service label, SId " + Hex(data[0] << 8 | data[1], 4);
		return true;
	case 4:
	case 6: {
		// P/D, SCIdS and the SId (16 or 32 bits) - then for FIG x/6 the X-PAD application type
		if(len < 1)
			return false;
		bool pd = data[0] & 0x80;
		int scids = data[0] & 0x0F;
		size_t sid_len = pd ? 4 : 2;
		id_len = 1 + sid_len + (ext == 6 ? 1 : 0);
		if(len < id_len)
			return false;
		uint32_t sid = pd ? (uint32_t) data[1] << 24 | data[2] << 16 | data[3] << 8 | data[4] : (uint32_t) (data[1] << 8 | data[2]);
		std::string id_name = "SId " + Hex(sid, pd ? 8 : 4) + ", SCIdS " + std::to_string(scids);
		if(ext == 4) {
			key = Key(4, sid, (pd ? 0x1000 : 0) | scids << 8);
			name = "Component label, " + id_name;
		} else {
			int type = data[1 + sid_len] & 0x1F;
			key = Key(6, sid, (pd ? 0x1000 : 0) | scids << 8 | type << 3);
			name = "X-PAD application label, " + id_name + ", X-PAD type " + std::to_string(type);
		}
		return true; }
	case 5:
		id_len = 4;
		if(len < id_len)
			return false;
		key = Key(5, (uint32_t) data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3]);
		name = "Data service label, SId " + Hex((uint32_t) data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3], 8);
		return true;
	default:
		// not defined: one entity per extension
		id_len = 0;
		key = Key(ext);
		name = "Extension " + std::to_string(ext) + " labels";
		return true;
	}
}

void FIGAnalyzer::ProcessFIG1(const uint8_t *data, size_t len) {
	bool oe = data[0] & 0x08;
	int ext = data[0] & 0x07;
	data++;
	len--;

	// labels of other ensembles aren't covered by the once-per-second rate
	if(oe)
		return;

	// the identifier, then the label (16 bytes) and the character flag field (2 bytes)
	size_t id_len;
	uint64_t key;
	std::string name;
	// (the FIG: its header, the byte with the extension, then data - len + 2 bytes)
	if(!LabelIdentifier(ext, data, len, id_len, key, name)) {
		Malformed("identifier cut short, FIG of " + std::to_string(len + 2) + " bytes");
		return;
	}
	if(len < id_len + 18) {
		Malformed("FIG of " + std::to_string(len + 2) + " bytes, " + std::to_string(id_len + 20) + " expected (identifier, label, character flag field)");
		return;
	}
	// "This field shall be set to 0000"; "Not more than 8 of the bi may be set to "1"" (EN 300 401 clause 5.2.2.2)
	checks["c1"].evaluated = true;
	int charset = fig_raw[1] >> 4;
	if(charset != 0)
		Finding("c1", name, "Charset not 0000", "charset " + std::to_string(charset) + " - FIG 1 labels use the Complete EBU Latin based repertoire only (FIG 2 for other scripts)", false);
	int flags = 0;
	for(uint16_t f = data[id_len + 16] << 8 | data[id_len + 17]; f; f &= f - 1)
		flags++;
	if(flags > 8)
		Finding("c1", name, "More than 8 characters in the short label", std::to_string(flags) + " character flags set", false);
	if(ext == 4 && (data[0] & 0x0F) == 0)
		Finding("labels", name, "Label of a primary component", "service component labels shall not be signalled for primary service components (SCIdS 0)", false);
	Occurrence("1", key, name);
}

void FIGAnalyzer::ProcessFIG2(const uint8_t *data, size_t len) {
	int segment = (data[0] >> 4) & 0x07;
	int ext = data[0] & 0x07;
	data++;
	len--;

	// each segment of a label is an entity: all of them have to come round once per second
	size_t id_len;
	uint64_t key;
	std::string name;
	if(!LabelIdentifier(ext, data, len, id_len, key, name)) {
		Malformed("identifier cut short, FIG of " + std::to_string(len + 2) + " bytes");
		return;
	}
	name[0] = (char) tolower(name[0]);
	if(ext == 4 && (data[0] & 0x0F) == 0 && segment == 0)
		Finding("labels", "Extended " + name, "Label of a primary component", "service component labels shall not be signalled for primary service components (SCIdS 0)", false);
	Occurrence("2", key | segment, "Extended " + name + ", segment " + std::to_string(segment));
}


// --- checks and events -----------------------------------------------------------------
void FIGAnalyzer::Occurrence(const std::string& check_id, uint64_t key, const std::string& name) {
	std::map<std::string, Check>::iterator it = checks.find(check_id);
	if(it == checks.end())
		return;
	const Check& check = it->second;
	Entity& entity = it->second.entities[key];
	if(entity.gaps.count == 0 && entity.anchor_ms < 0) {
		entity.name = name;
	} else if(entity.removal == Removal::RECONFIGURATION) {
		// removed by a reconfiguration, yet signalled: for MCI right after the switch, the next
		// configuration wasn't applied as announced (SI and labels needn't stop at that very CIF);
		// later, added again (by another reconfiguration) - either way judged again from its next interval
		entity.removal = Removal::NONE;
		bool mci = check_id == "0/1" || check_id == "0/2" || check_id == "0/3" || check_id == "0/8p" || check_id == "0/8d" || check_id == "0/13" || check_id == "0/14";
		if(mci && reconf_event && !reconf_event->complete) {
			reconf_event->fixed_verdict = FIGVerdict::FAIL;
			std::string finding = "still signalled after the switch, though not in the next configuration: " + check.fig + " " + entity.name;
			if(reconf_event->note.find("still signalled after the switch") == std::string::npos)
				reconf_event->note += (reconf_event->note.empty() ? "" : "; ") + finding;
		}
	} else if(entity.removal == Removal::CEI) {
		// its database entry deleted by a CEI, now defined again: judged again from its next interval
		entity.removal = Removal::NONE;
	} else if(entity.suspended) {
		// an announcement continuation not expected (e.g. its start burst no longer known): judged
		// from its next interval
		entity.suspended = false;
	} else if(entity.anchor_ms >= 0) {
		// the first continuation after the start burst: measured from its last repetition
		if(now_ms > entity.anchor_ms)
			Interval(check_id, check, entity, entity.anchor_ms);
	} else {
		// one occurrence per transmission frame
		if(now_ms == entity.gaps.last_ms)
			return;
		Interval(check_id, check, entity, entity.gaps.last_ms);
	}
	entity.anchor_ms = -1;
	entity.suspended = false;
	entity.gaps.Occurred(now_ms);
	entity.last_seen = time(nullptr);
}

// an interval of an entity, from from_ms to now, ended (by an occurrence, or by the end of an
// announcement for its continuation)
void FIGAnalyzer::Interval(const std::string& check_id, const Check& check, Entity& entity, double from_ms) {
	bool measurable;
	double gap = MeasureGap(from_ms, now_ms, OKLimit(check.nominal_ms), measurable);
	if(measurable && gap > NoLongerSignalledLimit(check.nominal_ms) && !check.announcement) {
		// back after being no longer signalled: judged again from its next interval on
		Event& event = OpenEvent(check_id, entity.name, "Signalled again after " + FormatInterval(gap), 0, check.nominal_ms, false);
		event.judged = false;
		AddToEvent(event);
		event.complete = true;
	} else if(measurable) {
		double verdict_gap = VerdictGap(gap, from_ms, check);
		entity.gaps.AddGap(gap);
		entity.verdict_gap_ms = std::max(entity.verdict_gap_ms, verdict_gap);
		entity.histogram.Add(gap, check.nominal_ms);
		entity.last_closed_ms = verdict_gap;
		entity.recent.emplace_back(now_ms, verdict_gap);
		while(!entity.recent.empty() && entity.recent.front().first < now_ms - LAST_MS)
			entity.recent.pop_front();
	} else {
		entity.gaps.unmeasurable++;
	}
}

// The continuation of an announcement (once per second, EN 300 401 clause 8.1.6.2: "for the duration
// of the announcement") isn't expected during the start burst, nor between announcements; its
// history is kept. close: the announcement ends (or a new one starts) now - the interval since the
// last continuation (or since the start burst) ends here.
void FIGAnalyzer::SuspendContinuation(const std::string& check_id, uint64_t key, bool close) {
	std::map<std::string, Check>::iterator it = checks.find(check_id);
	if(it == checks.end())
		return;
	std::map<uint64_t, Entity>::iterator eit = it->second.entities.find(key);
	if(eit == it->second.entities.end())
		return;
	Entity& entity = eit->second;
	if(close && !entity.suspended) {
		double from_ms = entity.anchor_ms >= 0 ? entity.anchor_ms : entity.gaps.last_ms;
		if((entity.gaps.count || entity.anchor_ms >= 0) && now_ms > from_ms)
			Interval(check_id, it->second, entity, from_ms);
	}
	entity.suspended = true;
	entity.anchor_ms = -1;
}

// the start burst of an announcement still in progress is over: its continuation is expected from
// the last repetition of the burst on
void FIGAnalyzer::ResumeContinuation(const std::string& check_id, uint64_t key, const std::string& name, double from_ms) {
	std::map<std::string, Check>::iterator it = checks.find(check_id);
	if(it == checks.end())
		return;
	Entity& entity = it->second.entities[key];
	entity.name = name;
	entity.suspended = false;
	entity.anchor_ms = from_ms;
}

// a database key in a continuation (C/N = 1): not a cycle occurrence, but a key never seen with a
// start of database is a finding (receivers wait for the start of database)
void FIGAnalyzer::Continuation(const std::string& check_id, uint64_t key, const std::string& name) {
	std::map<std::string, Check>::iterator it = checks.find(check_id);
	if(it == checks.end())
		return;
	Entity& entity = it->second.entities[key];
	if(entity.gaps.count == 0 && !entity.continuation) {
		entity.name = name;
		entity.continuation = true;
		// a key first seen after a reconfiguration may have come with it: awaited from then on
		entity.wait_from_ms = std::max(last_switch_ms, 0.0);
	}

	// "The complete database entry for each database key should be transmitted within 10 seconds"
	// (TS 103 176 clauses 5.2.4.1, 5.3.4.1, 5.4.4.1): from its start of database to each of its
	// continuations - a continuation later than that spreads the entry over more than 10 s
	if(entity.gaps.count && entity.removal == Removal::NONE) {
		std::string e10 = check_id == "0/6db" ? "0/6e10" : check_id == "0/21db" ? "0/21e10" : "0/24e10";
		checks[e10].evaluated = true;
		double span_ms = now_ms - entity.gaps.last_ms;
		if(span_ms > OKLimit(10000))
			Finding(e10, entity.name, "Database entry over more than 10 s", "a continuation " + FormatInterval(span_ms) +
					" after its start of database", false, FIGVerdict::DEGRADED);
	}
}

// "When the slower rate is used, the FIG 0/8 and FIG 0/13 for the same service component should be
// signalled in the FIBs corresponding to the same CIF" (EN 300 401 clause 6.1): at the end of each frame
// (the FIBs of one CIF), each FIG 0/13 of the current configuration without the FIG 0/8 of its
// component - if that component has a FIG 0/8, at the slower rate (not in every transmission frame)
void FIGAnalyzer::CheckSameCIF() {
	for(uint64_t key : fig13_in_frame) {
		bool pd = key >> 48;
		uint64_t key08 = Key(0, (key >> 16) & 0xFFFFFFFF, key & 0xFFFF);
		const char *check08 = pd ? "0/8d" : "0/8p";
		if(!Alive(check08, key08))
			continue;
		// FIG 0/8 sent in every transmission frame: not the slower rate
		if(checks[check08].entities[key08].last_closed_ms <= TF_MS)
			continue;
		checks["0/813"].evaluated = true;
		if(!fig08_in_frame.count(key)) {
			const std::string& name = checks["0/13"].entities[key].name;
			Finding("0/813", name, "FIG 0/13 without FIG 0/8 in its CIF", "FIG 0/13 in " + IndexText(frame_index, frame_modulus, frame_pos) +
					", its FIG 0/8 in other CIFs", false, FIGVerdict::DEGRADED);
		}
	}
}

// --- multiplex reconfiguration (EN 300 401 clause 6.5) -----------------------------------------------------------------
// an MCI entity: of the current configuration (C/N = 0), or of the next one (C/N = 1) - collected
// while a reconfiguration is announced, to tell at the switch which entities it removes
void FIGAnalyzer::MCI(bool cn, const std::string& check_id, uint64_t key, const std::string& name) {
	if(!cn) {
		Occurrence(check_id, key, name);
		return;
	}
	if(!reconf.announced)
		return;
	reconf.next_entities[check_id].insert(key);
	if(reconf.next_first_ms < 0)
		reconf.next_first_ms = now_ms;
	// its repetition, while the reconfiguration is announced (see SuspendNextConfiguration)
	bool slow = check_id == "0/8p" || check_id == "0/8d" || check_id == "0/13";
	Occurrence(slow ? "nmci1s" : "nmci", Hash64(check_id, key), checks[check_id].fig + " " + name);
}

// the reconfiguration is over (switched, or withdrawn): the MCI of the next configuration is no longer
// expected - the interval since the last occurrence of each of its entities ends here
void FIGAnalyzer::SuspendNextConfiguration() {
	for(const char *id : {"nmci", "nmci1s"}) {
		std::vector<uint64_t> keys;
		for(const std::pair<const uint64_t, Entity>& kv : checks[id].entities)
			keys.push_back(kv.first);
		for(uint64_t key : keys)
			SuspendContinuation(id, key, true);
	}
}

// A database continuation (C/N = 1): its content, recurring like all information of the database "at
// least every 2 minutes" - an entity per key and content (a content changing without a CEI is a new
// one: the former one is overdue). mask_byte/mask: bits of the field left out (a flag that may change).
void FIGAnalyzer::DatabaseContinuation(const std::string& check_id, uint64_t key, const std::string& name, const uint8_t *field, size_t field_len, int mask_byte, uint8_t mask) {
	std::vector<uint8_t> content(field, field + field_len);
	if(mask_byte >= 0 && (size_t) mask_byte < content.size())
		content[mask_byte] &= ~mask;
	uint64_t entity_key = Hash64(check_id, key, content.data(), content.size());
	Occurrence(check_id, entity_key, name);
	checks[check_id].entities[entity_key].db_key = key;
}

// FIG 0/0 with change flags: the next configuration applies from "the earliest CIF of which the lower
// part CIF count equals to the value signalled as occurrence change" (EN 300 401 clause 6.5) - 1 to
// 250 CIFs ahead (an equal lower part is taken as the one 250 CIFs ahead, i.e. 6 s: the current CIF is
// already under way). Change flags "01" and "10" (legacy) are recognized, but "Transmission systems
// shall only indicate either Change flags = 0 0 or 1 1" (clause 6.4.1): noted, judged in Reconfigure.
void FIGAnalyzer::ReconfigurationAnnounced(int flags, int occurrence, int cif_low) {
	if(occurrence >= 250 || cif_low >= 250)
		return;
	if(!reconf.announced || reconf.occurrence != occurrence) {
		int64_t ahead = (occurrence - cif_low + 250) % 250;
		if(ahead == 0)
			ahead = 250;
		if(reconf.announced) {
			reconf.note += std::string(reconf.note.empty() ? "" : "; ") + "the announced CIF changed (from lower part " +
					std::to_string(reconf.occurrence) + " to " + std::to_string(occurrence) + ")";
		} else {
			reconf.announced = true;
			reconf.announce_pos = frame_pos;
		}
		reconf.occurrence = occurrence;
		reconf.switch_pos = frame_pos + ahead;
	}
	if(flags != 3)
		reconf.legacy_flags |= 1 << flags;
}

// the finding for change flags "01" / "10" seen during an announcement (empty if none)
std::string FIGAnalyzer::LegacyFlagsNote(int legacy_flags) {
	if(!legacy_flags)
		return "";
	std::string flags;
	if(legacy_flags & 2)
		flags = "01 (next sub-channel organization only)";
	if(legacy_flags & 4)
		flags += std::string(flags.empty() ? "" : " and ") + "10 (next service organization only)";
	return "change flags " + flags + ", legacy - transmission systems shall only indicate 00 or 11 (EN 300 401 clause 6.4.1)";
}

// FIG 0/0 without change flags while a reconfiguration was announced (before its CIF): withdrawn
void FIGAnalyzer::ReconfigurationWithdrawn() {
	SuspendNextConfiguration();
	Event& event = OpenEvent("reconf", "Ensemble", "Reconfiguration announced, then withdrawn", 0, 0, false);
	event.fixed = true;
	event.complete = true;
	event.note = "announced for the CIF with lower count part " + std::to_string(reconf.occurrence) + ", withdrawn " +
			FormatInterval((reconf.switch_pos - frame_pos) * FRAME_MS) + " before it" + (reconf.note.empty() ? "" : "; " + reconf.note);
	// not judged - unless announced with change flags no longer allowed
	std::string legacy = LegacyFlagsNote(reconf.legacy_flags);
	event.judged = !legacy.empty();
	if(!legacy.empty()) {
		event.fixed_verdict = FIGVerdict::FAIL;
		event.note += "; " + legacy;
	}
	reconf = Reconfiguration();
}

// The first CIF of the announced next configuration. The MCI entities of the current configuration
// missing from the next one (seen with C/N = 1 during the announcement - for the FIGs, and their P/D
// variants, it was seen with at all) are removed by it - as are the
// SI and labels of the services, sub-channels and components removed: left out of the verdicts right
// away, without being overdue first. Only if the next configuration was seen long enough to be
// complete (2 s - its MCI is sent at least every 192 ms, FIG 0/8 and 0/13 every second), with no
// missing data; else the usual rule applies (no longer signalled, 7.3).
void FIGAnalyzer::Reconfigure() {
	SuspendNextConfiguration();
	bool complete = reconf.next_first_ms >= 0 && now_ms - reconf.next_first_ms >= 2000 && !MissingBetween(reconf.next_first_ms, now_ms);
	// FIG 0/8 and 0/13 of the next configuration are signalled once per second - and still within the
	// "one third" minimum every 3 s: complete for them only when seen for longer than that
	bool complete_slow = complete && now_ms - reconf.next_first_ms > DegradedLimit(1000);
	auto slow_check = [](const std::string& id) {return id == "0/8p" || id == "0/8d" || id == "0/13";};

	// per MCI check: entities removed / added
	std::map<std::string, std::pair<std::set<uint64_t>, std::set<uint64_t>>> changes;	// check -> (removed, added)
	for(const char *id : {"0/1", "0/2", "0/3", "0/8p", "0/8d", "0/13", "0/14"}) {
		Check& check = checks[id];
		const std::set<uint64_t>& next = reconf.next_entities[id];
		std::set<uint64_t> current;
		for(const std::pair<const uint64_t, Entity>& kv : check.entities)
			if(kv.second.gaps.count && kv.second.removal == Removal::NONE && now_ms - kv.second.gaps.last_ms <= NoLongerSignalledLimit(check.nominal_ms))
				current.insert(kv.first);
		std::pair<std::set<uint64_t>, std::set<uint64_t>>& change = changes[id];
		// a FIG not sent at all for the next configuration tells nothing about it: no removals - per
		// first key field, the P/D flag for FIG 0/2 and 0/13 (16-bit and 32-bit SIds come in separate FIGs)
		std::set<uint64_t> next_kinds;
		for(uint64_t key : next)
			next_kinds.insert(key >> 48);
		for(uint64_t key : current)
			if(next_kinds.count(key >> 48) && !next.count(key))
				change.first.insert(key);
		for(uint64_t key : next)
			if(!current.count(key))
				change.second.insert(key);
	}

	if(complete) {
		std::set<uint64_t> sids16, sids32, subchids, scids, components;	// removed (components: SId << 16 | SCIdS)
		for(const char *id : {"0/1", "0/2", "0/3", "0/8p", "0/8d", "0/13", "0/14"}) {
			if(slow_check(id) && !complete_slow)
				continue;
			for(uint64_t key : changes[id].first) {
				checks[id].entities[key].removal = Removal::RECONFIGURATION;
				uint64_t a = key >> 48, b = (key >> 16) & 0xFFFFFFFF, c = key & 0xFFFF;
				std::string sid = id;
				if(sid == "0/2")
					(a ? sids32 : sids16).insert(b);
				else if(sid == "0/1")
					subchids.insert(b);
				else if(sid == "0/3")
					scids.insert(b);
				else if(sid == "0/8p" || sid == "0/8d")
					components.insert(b << 16 | c);
			}
		}
		// their SI and labels (keys: see ProcessFIG0, LabelIdentifier)
		auto remove_if = [this](const char *id, std::function<bool(uint64_t a, uint64_t b, uint64_t c)> removed) {
			for(std::pair<const uint64_t, Entity>& kv : checks[id].entities)
				if(removed(kv.first >> 48, (kv.first >> 16) & 0xFFFFFFFF, kv.first & 0xFFFF))
					kv.second.removal = Removal::RECONFIGURATION;
		};
		for(const char *id : {"0/17", "0/18", "0/25"})
			remove_if(id, [&](uint64_t, uint64_t b, uint64_t) {return sids16.count(b) > 0;});
		remove_if("0/5", [&](uint64_t a, uint64_t b, uint64_t) {return (a == 0 && subchids.count(b)) || (a == 2 && scids.count(b));});
		for(const char *id : {"1", "2"}) {
			remove_if(id, [&](uint64_t a, uint64_t b, uint64_t c) {
				bool pd = c & 0x1000;
				switch(a) {
				case 1: return sids16.count(b) > 0;
				case 5: return sids32.count(b) > 0;
				case 4:
				case 6: return (pd ? sids32 : sids16).count(b) > 0 || components.count(b << 16 | ((c >> 8) & 0x0F)) > 0;
				default: return false;
				}
			});
		}
	}

	// the event: what changed, and how the reconfiguration was signalled
	auto count = [&](const std::vector<const char*>& ids, const char *what) {
		size_t added = 0, removed = 0;
		for(const char *id : ids) {
			added += changes[id].second.size();
			removed += changes[id].first.size();
		}
		return std::string(what) + " +" + std::to_string(added) + " -" + std::to_string(removed);
	};
	// the switch CIF itself (the frame processed now may come later, after lost frames)
	std::string cif = frame_index >= 0 && frame_modulus == 5000 ?
			std::to_string(((frame_index - (frame_pos - reconf.switch_pos)) % 5000 + 5000) % 5000) : "lower part " + std::to_string(reconf.occurrence);
	Event& event = OpenEvent("reconf", "Ensemble", "Reconfiguration at CIF count " + cif + ": " + count({"0/2"}, "services") + ", " +
			count({"0/1"}, "sub-channels") + ", " + count({"0/8p", "0/8d"}, "components"), 1000, 0, false);
	event.fixed = true;
	event.fixed_verdict = FIGVerdict::OK;
	std::vector<std::string> notes;
	if(reconf.announce_pos < FRAMES_PER_TF) {
		notes.push_back("already announced when the observation started");
	} else {
		double lead_ms = (reconf.switch_pos - reconf.announce_pos) * FRAME_MS;
		notes.push_back("announced " + FormatInterval(lead_ms) + " in advance" +
				(lead_ms < 5000 ? " - less than the recommended 6 s (EN 300 401 clause 6.5)" : ""));
	}
	if(last_switch_pos >= 0 && reconf.switch_pos - last_switch_pos < 250) {
		event.fixed_verdict = FIGVerdict::FAIL;
		notes.push_back("only " + FormatInterval((reconf.switch_pos - last_switch_pos) * FRAME_MS) +
				" after the previous one - a configuration shall remain stable for at least 6 s (EN 300 401 clause 6.5)");
	}
	std::string legacy = LegacyFlagsNote(reconf.legacy_flags);
	if(!legacy.empty()) {
		event.fixed_verdict = FIGVerdict::FAIL;
		notes.push_back(legacy);
	}
	// FIG 0/7 of the next configuration, in an ensemble signalling FIG 0/7: it "alternately signals the
	// Current and Next configurations in each transmission frame" during the reconfiguration (TS 101
	// 756 annex D.2.1) - its Count one more than the current one (EN 300 401 clause 6.4.2), its Services
	// the services of the next configuration
	if(fig07_count >= 0) {
		if(reconf.next07_count < 0) {
			if(complete) {
				event.fixed_verdict = FIGVerdict::FAIL;
				notes.push_back("no FIG 0/7 of the next configuration - it alternates with the current one in each transmission frame (TS 101 756 annex D.2.1)");
			}
		} else {
			int expected = (fig07_count + 1) % 1024;
			if(reconf.next07_count != expected) {
				event.fixed_verdict = FIGVerdict::FAIL;
				notes.push_back("next configuration's FIG 0/7 Count " + std::to_string(reconf.next07_count) + ", expected " + std::to_string(expected) +
						" (one more than the current " + std::to_string(fig07_count) + ", EN 300 401 clause 6.4.2)");
			}
			std::map<std::string, std::set<uint64_t>>::const_iterator next02 = reconf.next_entities.find("0/2");
			if(complete && next02 != reconf.next_entities.end() && (int) next02->second.size() != reconf.next07_services) {
				event.fixed_verdict = FIGVerdict::FAIL;
				notes.push_back("next configuration's FIG 0/7 announces " + std::to_string(reconf.next07_services) + " service(s), its FIG 0/2 signals " +
						std::to_string(next02->second.size()));
			}
		}
	}
	if(!complete)
		notes.push_back("next configuration not seen long enough (or with data missing) to tell what it removes: left to the usual rule");
	else if(!complete_slow)
		notes.push_back("next configuration's FIG 0/8 and 0/13 not seen long enough (3 s) to tell what they remove: left to the usual rule");
	if(!reconf.note.empty())
		notes.push_back(reconf.note);
	for(const std::string& note : notes)
		event.note += (event.note.empty() ? "" : "; ") + note;
	reconf_event = &event;

	switches++;
	last_switch_pos = reconf.switch_pos;
	if(first_switch_ms < 0)
		first_switch_ms = now_ms;
	last_switch_ms = now_ms;
	reconf = Reconfiguration();
}

FIGAnalyzer::Event& FIGAnalyzer::OpenEvent(const std::string& check_id, const std::string& entity, const std::string& event, double window_ms, double nominal_ms, bool already_running) {
	Check& check = checks[check_id];
	check.events++;

	Event e;
	e.time = time(nullptr);
	e.t0_ms = now_ms;
	e.check_id = check_id;
	e.fig = check.fig;
	e.entity = entity;
	e.event = event;
	e.requirement = check.requirement;
	e.nominal_ms = nominal_ms;
	e.window_ms = window_ms;
	e.complete = false;
	// signalling already in progress when the observation started can't be judged as a burst
	e.judged = !already_running;
	if(already_running)
		e.note = "already in progress when the observation started";
	events.push_back(e);
	Event& added = events.back();
	TrimEvents(check_id);
	return added;
}

// the last MAX_EVENTS_PER_CHECK events of each check are kept, so that a flood on one check
// doesn't evict the others'
void FIGAnalyzer::TrimEvents(const std::string& check_id) {
	size_t count = 0;
	for(const Event& event : events)
		if(event.check_id == check_id)
			count++;
	for(std::list<Event>::iterator it = events.begin(); count > MAX_EVENTS_PER_CHECK && it != events.end();) {
		if(it->check_id == check_id && it->complete) {
			ForgetEvent(&*it);
			it = events.erase(it);
			count--;
		} else {
			++it;
		}
	}
}

// no longer points to an event about to be removed
void FIGAnalyzer::ForgetEvent(const Event *event) {
	if(reconf_event == event)
		reconf_event = nullptr;
	for(std::map<std::string, Event*>::iterator it = open_findings.begin(); it != open_findings.end();) {
		if(it->second == event)
			it = open_findings.erase(it);
		else
			++it;
	}
	for(std::map<std::pair<std::string, uint64_t>, Event*>::iterator it = open_cei.begin(); it != open_cei.end();) {
		if(it->second == event)
			it = open_cei.erase(it);
		else
			++it;
	}
	for(std::pair<const std::pair<std::string, uint64_t>, Cluster>& kv : clusters) {
		if(kv.second.start_event == event)
			kv.second.start_event = nullptr;
		if(kv.second.end_event == event)
			kv.second.end_event = nullptr;
	}
}

void FIGAnalyzer::CEI(const std::string& check_id, uint64_t key, const std::string& name) {
	const Check& check = checks[check_id];
	std::pair<std::string, uint64_t> event_key(check_id, key);

	// "The database entry corresponding to the database key is deleted" (TS 103 176 clauses 5.2.5.1,
	// 5.3.5.1, 5.4.5.1): no longer expected, until it is defined again (FIG 0/6: its activation
	// state too) - a key only seen in continuations so far is awaited from now on
	std::vector<std::string> db_checks;
	if(check_id == "0/6cei")
		db_checks = {"0/6db", "0/6act"};
	else if(check_id == "0/21cei")
		db_checks = {"0/21db"};
	else if(check_id == "0/24cei")
		db_checks = {"0/24db"};
	// its continuations too (an entity per content, see DatabaseContinuation)
	std::string dbc_check = check_id == "0/6cei" ? "0/6dbc" : check_id == "0/21cei" ? "0/21dbc" : "0/24dbc";
	for(std::pair<const uint64_t, Entity>& kv : checks[dbc_check].entities)
		if(kv.second.db_key == key && kv.second.gaps.count)
			kv.second.removal = Removal::CEI;
	for(const std::string& db_check : db_checks) {
		std::map<uint64_t, Entity>& entities = checks[db_check].entities;
		std::map<uint64_t, Entity>::iterator eit = entities.find(key);
		if(eit == entities.end())
			continue;
		if(eit->second.gaps.count)
			eit->second.removal = Removal::CEI;
		else
			eit->second.wait_from_ms = now_ms;
	}

	std::map<std::pair<std::string, uint64_t>, Event*>::iterator it = open_cei.find(event_key);
	Event *event = it != open_cei.end() ? it->second : nullptr;

	// a CEI lasting longer than required: repetitions after the window belong to the same event as
	// long as they follow each other within 3 nominal intervals - not judged, sending more than
	// required isn't penalised
	if(event && event->complete) {
		double last_ms = event->after_window ? event->after_window_last_ms : event->gaps.last_ms;
		if(now_ms - last_ms <= DegradedLimit(check.nominal_ms)) {
			if(now_ms != last_ms) {
				event->after_window++;
				event->after_window_last_ms = now_ms;
			}
			return;
		}
		open_cei.erase(it);
		event = nullptr;
	}

	if(!event) {
		// already in progress: its first repetition within the first nominal interval of the analysis
		event = &OpenEvent(check_id, name, "CEI (change event indication)", check.burst_window_ms, check.nominal_ms, now_ms <= OKLimit(check.nominal_ms));
		open_cei[event_key] = event;
	}
	AddToEvent(*event);
}

// A non-compliance found (doc/fig-analysis.md section 5.5): an event, Not compliant. The same finding
// (check, entity, what) within 10 s of the previous one continues its series: one more occurrence (a
// lasting one: one more transmission frame, its detail updated).
FIGAnalyzer::Event& FIGAnalyzer::Finding(const std::string& check_id, const std::string& entity, const std::string& what, const std::string& detail, bool lasting, FIGVerdict verdict) {
	checks[check_id].evaluated = true;
	std::string key = check_id + "|" + entity + "|" + what;
	std::map<std::string, Event*>::iterator it = open_findings.find(key);
	if(it != open_findings.end() && now_ms - it->second->gaps.last_ms <= ANOMALY_SERIES_MS) {
		AddToEvent(*it->second);
		if(lasting)
			it->second->note = detail;
		return *it->second;
	}
	Event& event = OpenEvent(check_id, entity, what, 0, 0, false);
	event.fixed = true;
	event.fixed_verdict = verdict;
	event.finding = true;
	event.lasting = lasting;
	event.note = detail;
	AddToEvent(event);
	open_findings[key] = &event;
	return event;
}

// a lasting finding (MCI completeness): only once its condition has held for 1056 ms in a row - the
// time for the MCI to come round even at a third of its rate, and more (doc section 5.5)
void FIGAnalyzer::PendingFinding(const std::string& check_id, const std::string& entity, const std::string& what, const std::string& detail, std::set<std::string>& holding, double hold_ms) {
	std::string key = check_id + "|" + entity + "|" + what;
	holding.insert(key);
	std::map<std::string, double>::iterator it = pending_since.find(key);
	if(it == pending_since.end())
		it = pending_since.emplace(key, now_ms).first;
	if(now_ms - it->second >= (hold_ms > 0 ? hold_ms : OKLimit(1000)))
		Finding(check_id, entity, what, detail, true);
}

// an entity of the current configuration still signalled: seen, not removed or deleted, not "no longer
// signalled"
bool FIGAnalyzer::Alive(const std::string& check_id, uint64_t key) const {
	std::map<std::string, Check>::const_iterator it = checks.find(check_id);
	if(it == checks.end())
		return false;
	std::map<uint64_t, Entity>::const_iterator eit = it->second.entities.find(key);
	if(eit == it->second.entities.end())
		return false;
	const Entity& entity = eit->second;
	return entity.gaps.count && entity.removal == Removal::NONE && now_ms - entity.gaps.last_ms <= NoLongerSignalledLimit(it->second.nominal_ms);
}

// "The FIG 0/0 shall be the first FIG in the FIB", "the first FIB (of the three) associated with the
// first CIF (of the four) in the transmission frame" (EN 300 401 clause 6.4.1) - the CIF count being the
// FIG 0/0's own; "The FIG 0/7 shall be transmitted in the same FIB as the FIG 0/0 and shall be the
// second FIG in the FIB" (clause 6.4.2) - whatever their C/N flag
void FIGAnalyzer::CheckPositions(const uint8_t *data, size_t len) {
	int ext = data[0] & 0x1F;
	std::string where = "FIG " + std::to_string(fig_in_fib + 1) + " of FIB " + std::to_string(fib_in_frame) + " of " + IndexText(frame_index, frame_modulus, frame_pos);
	if(ext == 0 && len >= 5) {
		int cif_high = data[3] & 0x1F;
		int cif_low = data[4];
		if(cif_high >= 20 || cif_low >= 250)
			return;
		int cif = cif_high * 250 + cif_low;
		checks["0/0pos"].evaluated = true;
		if(fib_in_frame != 0 || fig_in_fib != 0 || cif % FRAMES_PER_TF != 0)
			Finding("0/0pos", "Ensemble", "FIG 0/0 out of its position", where + ", CIF count " + std::to_string(cif) +
					" (modulo 4: " + std::to_string(cif % FRAMES_PER_TF) + ") - expected: the first FIG of FIB 0, CIF count modulo 4 = 0", false);
	} else if(ext == 7) {
		checks["0/7pos"].evaluated = true;
		if(fib_in_frame != 0 || fig_in_fib != 1 || !fib_starts_with_00)
			Finding("0/7pos", "Ensemble", "FIG 0/7 out of its position", where + (fib_starts_with_00 ? "" : ", in a FIB not starting with FIG 0/0") +
					" - expected: the second FIG, right after FIG 0/0", false);
	}
}

// The completeness of the MCI of the current configuration (doc section 5.5): the number of services
// of FIG 0/7 against the services of FIG 0/2 ("A receiver can use the Services field to determine if
// the complete MCI has been received", EN 300 401 clause 6.4.2), the sub-channels (FIG 0/1) and packet
// mode components (FIG 0/3) FIG 0/2 refers to, and FIG 0/14 for the packet mode sub-channels. Not
// judged in the first 1056 ms of the analysis or after a reconfiguration, nor with missing data within
// that time; each finding only once its condition has held for 1056 ms (PendingFinding).
void FIGAnalyzer::CheckCompleteness() {
	const double grace_ms = OKLimit(1000);
	std::set<std::string> holding;
	bool judge = now_ms >= grace_ms && (last_switch_ms < 0 || now_ms - last_switch_ms >= grace_ms) &&
			!MissingBetween(std::max(0.0, now_ms - grace_ms), now_ms);
	if(judge) {
		// the services
		if(fig07_services >= 0 && now_ms - fig07_ms <= grace_ms) {
			int services = 0;
			for(const std::pair<const uint64_t, Entity>& kv : checks["0/2"].entities)
				if(Alive("0/2", kv.first))
					services++;
			checks["mcisvc"].evaluated = true;
			if(services != fig07_services)
				PendingFinding("mcisvc", "Ensemble", "MCI incomplete: services", "FIG 0/7 announces " + std::to_string(fig07_services) +
						" service(s), FIG 0/2 signals " + std::to_string(services), holding);
		}

		// the components of each service still signalled
		for(const std::pair<const uint64_t, std::vector<ComponentRef>>& kv : service_refs) {
			if(!Alive("0/2", kv.first))
				continue;
			const std::string& service = checks["0/2"].entities[kv.first].name;
			bool pd = kv.first >> 48;
			uint32_t sid = (kv.first >> 16) & 0xFFFFFFFF;
			for(const ComponentRef& ref : kv.second) {
				bool packet = ref.tmid == 3;
				std::string component = (packet ? "SCId " : "SubChId ") + std::to_string(ref.id);

				// FIG 0/8 "shall be signalled for all secondary service components" (EN 300 401 clause 6.3.5)
				if(!ref.primary) {
					checks["mci08"].evaluated = true;
					bool defined = false;
					for(const std::pair<const uint64_t, std::pair<bool, int>>& f8 : fig08_targets)
						if((f8.first >> 48) == (uint64_t) pd && ((f8.first >> 16) & 0xFFFFFFFF) == sid && f8.second == std::make_pair(packet, ref.id) &&
								Alive(pd ? "0/8d" : "0/8p", Key(0, sid, f8.first & 0xFFFF)))
							defined = true;
					if(!defined)
						PendingFinding("mci08", service + ", " + component, "Secondary component without FIG 0/8", "a secondary component of FIG 0/2 (" +
								component + ") without a FIG 0/8 defining it", holding);
				}

				checks["mciref"].evaluated = true;
				if(!packet) {
					if(!Alive("0/1", Key(0, ref.id)))
						PendingFinding("mciref", "SubChId " + std::to_string(ref.id), "Sub-channel not signalled (FIG 0/1)",
								"referred to by FIG 0/2 of " + service + " (stream mode component)", holding);
					continue;
				}
				if(!Alive("0/3", Key(0, ref.id))) {
					PendingFinding("mciref", "SCId " + std::to_string(ref.id), "Packet mode component not signalled (FIG 0/3)",
							"referred to by FIG 0/2 of " + service, holding);
					continue;
				}
				std::map<int, int>::const_iterator subch = packet_subchannels.find(ref.id);
				if(subch == packet_subchannels.end())
					continue;
				if(!Alive("0/1", Key(0, subch->second)))
					PendingFinding("mciref", "SubChId " + std::to_string(subch->second), "Sub-channel not signalled (FIG 0/1)",
							"carrying SCId " + std::to_string(ref.id) + " (FIG 0/3) of " + service, holding);
				checks["mcifec"].evaluated = true;
				if(!Alive("0/14", Key(0, subch->second)))
					PendingFinding("mcifec", "SubChId " + std::to_string(subch->second), "FEC scheme not signalled (FIG 0/14)",
							"packet mode sub-channel, carrying SCId " + std::to_string(ref.id) + " of " + service, holding);
			}
		}

		// "The long form of date and time shall be used when FIG 0/10 is signalled" (TS 101 756 annex D.3.1.4)
		if(Alive("0/10", 0)) {
			checks["c0/10"].evaluated = true;
			if(fig10_long_ms < 0 || now_ms - fig10_long_ms > DegradedLimit(1000))
				PendingFinding("c0/10", "Date and time", "Short form only", "no FIG 0/10 in the long form (UTC flag set: with seconds and milliseconds) for more than 3 s", holding);
		}

		// "Service labels shall be signalled for all services and service component labels shall be signalled
		// for all audio secondary service components" (TS 101 756 annex D.2.2) - FIG 1 or FIG 2; the
		// component found through its FIG 0/8 (SubChId -> SCIdS); held 3072 ms (labels: once per second,
		// one third of it at least)
		auto label_alive = [this](uint64_t key) {return Alive("1", key) || Alive("2", key);};
		for(const std::pair<const uint64_t, std::vector<ComponentRef>>& kv : service_refs) {
			if(!Alive("0/2", kv.first))
				continue;
			const std::string& service = checks["0/2"].entities[kv.first].name;
			bool pd = kv.first >> 48;
			uint32_t sid = (kv.first >> 16) & 0xFFFFFFFF;
			checks["labels"].evaluated = true;
			if(!label_alive(pd ? Key(5, sid) : Key(1, sid)))
				PendingFinding("labels", service, "Service without a label", std::string("no ") + (pd ? "data service label (FIG 1/5, FIG 2/5)" : "programme service label (FIG 1/1, FIG 2/1)"),
						holding, DegradedLimit(1000));
			for(const ComponentRef& ref : kv.second) {
				if(ref.tmid != 0 || ref.primary)
					continue;
				for(const std::pair<const uint64_t, std::pair<bool, int>>& f8 : fig08_targets) {
					if((f8.first >> 48) != (uint64_t) pd || ((f8.first >> 16) & 0xFFFFFFFF) != sid || f8.second != std::make_pair(false, ref.id) ||
							!Alive(pd ? "0/8d" : "0/8p", Key(0, sid, f8.first & 0xFFFF)))
						continue;
					int scids = f8.first & 0x0F;
					if(!label_alive(Key(4, sid, (pd ? 0x1000 : 0) | scids << 8)))
						PendingFinding("labels", service + ", SCIdS " + std::to_string(scids), "Audio secondary component without a label",
								"no service component label (FIG 1/4, FIG 2/4) for the audio secondary component in SubChId " + std::to_string(ref.id), holding, DegradedLimit(1000));
				}
			}
		}

		// FIG 0/8 "for all primary service components which carry data applications signalled with FIG
		// 0/13 (including PAD)" - FIG 0/8 being what links an SCIdS to its component: for every FIG 0/13
		for(const std::pair<const uint64_t, Entity>& kv : checks["0/13"].entities) {
			if(!Alive("0/13", kv.first))
				continue;
			bool pd = kv.first >> 48;
			uint64_t key08 = Key(0, (kv.first >> 16) & 0xFFFFFFFF, kv.first & 0xFFFF);
			checks["mci08"].evaluated = true;
			if(!Alive(pd ? "0/8d" : "0/8p", key08))
				PendingFinding("mci08", kv.second.name, "FIG 0/13 without FIG 0/8", "user application information (FIG 0/13) for a component without a FIG 0/8", holding);
		}
	}
	for(std::map<std::string, double>::iterator it = pending_since.begin(); it != pending_since.end();) {
		if(holding.count(it->first))
			++it;
		else
			it = pending_since.erase(it);
	}
}

void FIGAnalyzer::Announcement(const std::string& fig, uint64_t key, const std::string& name, uint16_t asw, bool new_flag) {
	Cluster& cluster = clusters[std::make_pair(fig, key)];
	cluster.name = name;

	if(asw) {
		// start of an announcement: the ASw flags become non-zero, or the New flag is set again (a
		// new announcement of the same type(s) right after the previous one); the ASw flags shall not
		// change during an announcement (TS 103 176 clause 7.2.5) - if they do, it is judged as a new start
		bool changed = cluster.active && cluster.asw != asw;
		bool renewed = cluster.active && !changed && new_flag && !cluster.new_flag;
		if(!cluster.active || changed || renewed) {
			// the bursts of the previous announcement end here: judged on what they lasted
			if(cluster.start_event && !cluster.start_event->complete)
				ShortenWindow(*cluster.start_event, "next announcement after ");
			if(cluster.end_event && !cluster.end_event->complete)
				ShortenWindow(*cluster.end_event, "next announcement after ");

			// already in progress when the analysis started: first seen within the first interval of its
			// continuation (once per second, up to 3 s) - an ongoing announcement would be seen by then.
			// The New flag can't tell: some multiplexers keep it set for the whole announcement
			bool already_running = !cluster.seen && now_ms <= DegradedLimit(1000);

			cluster.active = true;
			cluster.asw = asw;
			cluster.start_ms = now_ms;
			cluster.start_event = &OpenEvent(fig + "s", name, "Announcement start (" + AnnouncementTypeName(asw) + ")", 5000, 100, already_running);
			if(changed)
				cluster.start_event->note = "ASw flags changed during the announcement (not allowed, TS 103 176 clause 7.2.5)";
			cluster.end_event = nullptr;
			// the continuation isn't expected during the start burst; a new announcement right after
			// the previous one (New flag, ASw flags changed) ends the latter's continuation interval
			SuspendContinuation(fig + "c", key, changed || renewed);
		}
		cluster.new_flag = new_flag;

		if(cluster.start_event && !cluster.start_event->complete) {
			AddToEvent(*cluster.start_event);
		} else {
			cluster.start_event = nullptr;
			Occurrence(fig + "c", key, name + " (" + AnnouncementTypeName(asw) + ")");
		}
	} else {
		if(cluster.active) {
			// end of the announcement - a start burst still open ends here (e.g. a 1 s announcement)
			cluster.active = false;
			if(cluster.start_event && !cluster.start_event->complete)
				ShortenWindow(*cluster.start_event, "announcement ended after ");
			cluster.start_event = nullptr;
			cluster.end_event = &OpenEvent(fig + "e", name, "Announcement end (" + AnnouncementTypeName(cluster.asw) + ")", 2000, 100, false);
			// the continuation interval ends with the end of the announcement
			SuspendContinuation(fig + "c", key, true);
		}
		if(cluster.end_event && !cluster.end_event->complete)
			AddToEvent(*cluster.end_event);
		cluster.new_flag = false;
	}
	cluster.seen = true;
}

void FIGAnalyzer::AddToEvent(Event& event) {
	// one repetition per transmission frame
	if(event.gaps.count && now_ms == event.gaps.last_ms)
		return;
	// a burst with missing data in its window isn't judged at all (see AddMissing)
	if(event.gaps.count) {
		double gap = now_ms - event.gaps.last_ms;
		event.histogram.Add(gap, event.nominal_ms);
		event.gaps.AddGap(gap);
	}
	event.gaps.Occurred(now_ms);
}

// the burst legitimately ends now (e.g. the announcement ended): judged on the window it had, the
// expected repetitions scaled accordingly
void FIGAnalyzer::ShortenWindow(Event& event, const std::string& reason) {
	event.window_ms = std::max(TF_MS, now_ms - event.t0_ms);
	event.complete = true;
	std::string note = reason + FormatInterval(event.window_ms) + (event.judged ? ": judged on that window" : "");
	event.note = event.note.empty() ? note : event.note + "; " + note;
}

// the end of an event's window: its last transmission frame (e.g. 52 transmission frames, 4992 ms,
// after the first repetition for 5 s)
double FIGAnalyzer::WindowEnd(const Event& event) {
	return event.t0_ms + std::floor(event.window_ms / TF_MS + 1e-9) * TF_MS;
}

void FIGAnalyzer::CloseExpiredEvents() {
	// a burst is judged once its window is over: a repetition after its last transmission frame
	// doesn't count in it (a CEI: counted as after the window, see CEI; an announcement start: as
	// its continuation)
	for(Event& event : events) {
		if(event.complete || now_ms <= WindowEnd(event))
			continue;
		event.complete = true;
	}
	// a CEI stays open to repetitions after its window while they follow each other (see CEI)
	for(std::map<std::pair<std::string, uint64_t>, Event*>::iterator it = open_cei.begin(); it != open_cei.end();) {
		const Event *event = it->second;
		double last_ms = event->after_window ? event->after_window_last_ms : event->gaps.last_ms;
		if(event->complete && now_ms - last_ms > DegradedLimit(event->nominal_ms))
			it = open_cei.erase(it);
		else
			++it;
	}
	for(std::pair<const std::pair<std::string, uint64_t>, Cluster>& kv : clusters) {
		Cluster& cluster = kv.second;
		if(cluster.start_event && cluster.start_event->complete) {
			// the start burst of an announcement still in progress is over: its continuation is
			// expected from the burst's last repetition on
			if(cluster.active && cluster.start_event->gaps.count)
				ResumeContinuation(kv.first.first + "c", kv.first.second, cluster.name + " (" + AnnouncementTypeName(cluster.asw) + ")",
						cluster.start_event->gaps.last_ms);
			cluster.start_event = nullptr;
		}
		if(cluster.end_event && cluster.end_event->complete)
			cluster.end_event = nullptr;
	}
}


// --- verdicts and snapshot -----------------------------------------------------------------
double FIGAnalyzer::OKLimit(double nominal_ms) {
	return RoundUpToTF(nominal_ms);
}

// "shall not fall below one third of the nominal rates"
double FIGAnalyzer::DegradedLimit(double nominal_ms) {
	return RoundUpToTF(3 * nominal_ms);
}

// not seen for that long: no longer signalled (e.g. removed by a reconfiguration) - 10 nominal
// intervals, but at least 10 s: an MCI FIG sent every second instead of every 96 ms is far too
// slow, not gone, and has to be judged as such
double FIGAnalyzer::NoLongerSignalledLimit(double nominal_ms) {
	return RoundUpToTF(std::max(10 * nominal_ms, NO_LONGER_SIGNALLED_MIN_MS));
}

// An interval as it counts for the verdict: while a reconfiguration is being prepared, EN 300 401
// clause 6.1 lets the current configuration be signalled only once over two 96 ms periods (the
// other one carrying the next configuration) - an MCI interval of 2 transmission frames is then OK.
// Not for FIG 0/0: its position is maintained during a reconfiguration (TS 101 756 annex D.2.1), it has
// no next configuration to alternate with.
double FIGAnalyzer::VerdictGap(double gap_ms, double from_ms, const Check& check) const {
	if(!check.no_allowance && check.nominal_ms == TF_MS && gap_ms <= 2 * TF_MS && next_config_tf >= 0 && next_config_tf * TF_MS >= from_ms)
		return std::min(gap_ms, TF_MS);
	return gap_ms;
}

// a strict check has no "one third" tolerance: beyond the nominal interval, Not compliant
FIGVerdict FIGAnalyzer::PeriodicVerdict(double max_gap_ms, bool has_closed_gap, const Check& check) {
	// nothing to judge yet: only one occurrence so far, and not overdue
	if(!has_closed_gap && max_gap_ms <= OKLimit(check.nominal_ms))
		return FIGVerdict::OBSERVING;
	if(max_gap_ms <= OKLimit(check.nominal_ms))
		return FIGVerdict::OK;
	if(!check.strict && max_gap_ms <= DegradedLimit(check.nominal_ms))
		return FIGVerdict::DEGRADED;
	return FIGVerdict::FAIL;
}

// the longest interval of a burst, including the silence from the last repetition to the end of the
// window (or to now, while it is open) - a burst that stops early doesn't score better than one
// that slows down
double FIGAnalyzer::EventMaxGap(const Event& event) const {
	if(event.fixed)
		return 0;
	double window_end_ms = WindowEnd(event);
	double silence_ms = std::max(0.0, (event.complete ? window_end_ms : std::min(now_ms, window_end_ms)) - event.gaps.last_ms);
	return std::max(event.gaps.max_gap_ms, silence_ms);
}

FIGVerdict FIGAnalyzer::EventVerdict(const Event& event) const {
	if(!event.judged)
		return FIGVerdict::NONE;
	if(event.fixed)
		return event.complete || event.fixed_verdict == FIGVerdict::FAIL ? event.fixed_verdict : FIGVerdict::OBSERVING;

	double max_gap = EventMaxGap(event);
	FIGVerdict gap_verdict;
	if(max_gap <= OKLimit(event.nominal_ms))
		gap_verdict = FIGVerdict::OK;
	else if(max_gap <= DegradedLimit(event.nominal_ms))
		gap_verdict = FIGVerdict::DEGRADED;
	else
		gap_verdict = FIGVerdict::FAIL;

	if(!event.complete)
		return gap_verdict == FIGVerdict::FAIL ? FIGVerdict::FAIL : FIGVerdict::OBSERVING;

	// the nominal number of repetitions over the window, e.g. 5 for "once per second for 5 seconds"
	double expected = event.window_ms / event.nominal_ms;
	int repetitions = (int) event.gaps.count;
	FIGVerdict count_verdict;
	if(repetitions + 0.5 >= expected)
		count_verdict = FIGVerdict::OK;
	else if(repetitions + 0.5 >= expected / 3)
		count_verdict = FIGVerdict::DEGRADED;
	else
		count_verdict = FIGVerdict::FAIL;

	return std::max(gap_verdict, count_verdict);
}

// the worse of two verdicts, NONE (nothing to judge) not counting
static void Worst(FIGVerdict& verdict, FIGVerdict other) {
	if(other != FIGVerdict::NONE)
		verdict = verdict == FIGVerdict::NONE ? other : std::max(verdict, other);
}

FIG_ANALYSIS_SNAPSHOT FIGAnalyzer::Snapshot() {
	std::lock_guard<std::mutex> lock(mutex);

	FIG_ANALYSIS_SNAPSHOT snapshot;
	snapshot.observed_ms = frames ? observed_ms : 0;
	snapshot.frames = frames;
	snapshot.frames_lost = frames_lost;
	snapshot.duplicates = duplicates;
	snapshot.out_of_order = out_of_order;
	snapshot.discontinuities = discontinuities;
	snapshot.index_mismatches = index_mismatches;
	snapshot.malformed_fields = malformed_fields;
	for(std::list<Anomaly>::const_reverse_iterator it = anomalies.rbegin(); it != anomalies.rend(); ++it) {
		FIG_ANALYSIS_ANOMALY a;
		a.id = it->id;
		a.time = it->time;
		a.last_time = it->last_time;
		a.t_ms = it->t_ms;
		a.last_ms = it->last_ms;
		a.kind = AnomalyName(it->kind);
		a.count = it->count;
		a.detail = AnomalyDetail(*it);
		snapshot.anomalies.push_back(a);
	}
	snapshot.fibs = fibs;
	snapshot.fib_crc_errors = fib_crc_errors;
	uint64_t good_fibs = fibs - fib_crc_errors;
	snapshot.fic_load = good_fibs ? (double) fig_bytes / (good_fibs * 30) : 0;

	// verdicts of each FIG (since start, last 60 s) - FIG 1/n and 2/n from their own entities
	std::map<std::string, std::pair<FIGVerdict, FIGVerdict>> fig_verdicts;
	std::set<uint64_t> services_gone;	// FIG 0/2 entities no longer signalled

	// in definition order (FIG 0/0, 0/1, ... - not alphabetical)
	std::vector<const std::pair<const std::string, Check>*> ordered;
	for(const std::pair<const std::string, Check>& kv : checks)
		ordered.push_back(&kv);
	std::sort(ordered.begin(), ordered.end(), [](const std::pair<const std::string, Check> *a, const std::pair<const std::string, Check> *b) {
		return a->second.order < b->second.order;
	});

	for(const std::pair<const std::string, Check> *kv_ptr : ordered) {
		const std::pair<const std::string, Check>& kv = *kv_ptr;
		const Check& check = kv.second;

		FIG_ANALYSIS_CHECK c;
		c.fig = check.fig;
		c.usage = check.usage;
		c.requirement = check.requirement;
		c.nominal_ms = check.nominal_ms;
		c.worst_gap_ms = 0;
		c.burst = check.kind == CheckKind::BURST;
		c.conformity = check.conformity;
		c.events = check.events;
		c.verdict = FIGVerdict::NONE;
		c.verdict_60s = FIGVerdict::NONE;
		c.no_longer_signalled = 0;

		if(check.kind == CheckKind::PERIODIC) {
			double limit_ms = OKLimit(check.nominal_ms);
			bool slow = check.nominal_ms >= 10000;
			// FIG 0/20 is temporary signalling (TS 103 176 annex C): judged while signalled, its stop isn't a fault
			bool temporary = kv.first == "0/20";

			for(const std::pair<const uint64_t, Entity>& ekv : check.entities) {
				const Entity& entity = ekv.second;
				FIG_ANALYSIS_ENTITY e;
				e.name = entity.name;
				e.count = entity.gaps.count;
				e.since_last_ms = now_ms - entity.gaps.last_ms;
				e.intervals = entity.gaps.gaps;
				e.min_gap_ms = entity.gaps.min_gap_ms;
				e.avg_gap_ms = entity.gaps.AvgGap();
				e.max_gap_ms = entity.gaps.max_gap_ms;
				e.unmeasurable = entity.gaps.unmeasurable;
				e.no_longer_signalled = false;
				e.last_seen = entity.last_seen;
				e.histogram = entity.histogram;
				bool measurable;

				if(entity.gaps.count == 0 && entity.continuation) {
					// a database key seen only in continuations: no start of database since the start of
					// the observation (or the reconfiguration before it was first seen) - judged as the wait
					// for a first occurrence
					e.since_last_ms = 0;
					e.state = "no start of database";
					double wait_ms = MeasureGap(entity.wait_from_ms, now_ms, limit_ms, measurable);
					e.max_gap_ms = measurable ? wait_ms : 0;
					if(!measurable)
						e.unmeasurable++;
					e.verdict = PeriodicVerdict(e.max_gap_ms, false, check);
					e.verdict_60s = e.verdict;
				} else {
					// the current interval: beyond NoLongerSignalledLimit() the entity is no longer signalled -
					// out of the verdicts, its pending interval discarded. An announcement continuation
					// right after its start burst: from the burst's last repetition; between
					// announcements: none
					bool anchored = entity.anchor_ms >= 0;
					double last_ms = anchored ? entity.anchor_ms : entity.gaps.last_ms;
					e.since_last_ms = entity.gaps.count || anchored ? now_ms - last_ms : 0;
					double current_ms = MeasureGap(last_ms, now_ms, limit_ms, measurable);
					bool current_counts = measurable && !temporary && (entity.gaps.count || anchored);
					if(entity.removal != Removal::NONE) {
						// removed by a reconfiguration, deleted by a CEI: as no longer signalled, right away
						e.no_longer_signalled = true;
						e.state = entity.removal == Removal::RECONFIGURATION ? "removed by the reconfiguration" : "deleted by a CEI";
						current_counts = false;
					} else if(entity.suspended) {
						e.state = kv.first == "nmci" || kv.first == "nmci1s" ? "no reconfiguration announced" : "no announcement in progress";
						current_counts = false;
					} else if(!measurable) {
						e.unmeasurable++;
					} else if(current_ms > NoLongerSignalledLimit(check.nominal_ms) && !check.announcement) {
						e.no_longer_signalled = true;
						e.state = "no longer signalled";
						current_counts = false;
					}
					double current_verdict_ms = current_counts ? VerdictGap(current_ms, last_ms, check) : 0;
					if(current_counts)
						e.max_gap_ms = std::max(e.max_gap_ms, current_ms);

					// since start: every interval ended, the current one, and for the slowly repeated
					// databases (10 s, 2 min) the wait from the start of the observation until the first
					// occurrence - at least that long - if within the degraded limit (an entity first seen
					// later is taken as new, e.g. added by a reconfiguration), and if no reconfiguration came
					// first (it may have added it)
					double verdict_gap_ms = std::max(entity.verdict_gap_ms, current_verdict_ms);
					if(slow && !check.no_first_wait && (first_switch_ms < 0 || entity.gaps.first_ms <= first_switch_ms)) {
						double first_ms = MeasureGap(0, entity.gaps.first_ms, limit_ms, measurable);
						if(!measurable) {
							e.unmeasurable++;
						} else if(first_ms <= DegradedLimit(check.nominal_ms)) {
							e.max_gap_ms = std::max(e.max_gap_ms, first_ms);
							verdict_gap_ms = std::max(verdict_gap_ms, first_ms);
						}
					}
					e.verdict = PeriodicVerdict(verdict_gap_ms, entity.gaps.count > 1 || entity.gaps.gaps > 0, check);

					// last 60 s: the intervals ended in the last 60 s (for the databases: the last one
					// ended) and the current one
					if(e.no_longer_signalled) {
						e.verdict_60s = FIGVerdict::NONE;
					} else {
						double recent_ms = -1;
						if(slow) {
							recent_ms = entity.last_closed_ms;
						} else {
							for(const std::pair<double, double>& interval : entity.recent)
								if(interval.first >= now_ms - LAST_MS)
									recent_ms = std::max(recent_ms, interval.second);
						}
						e.verdict_60s = PeriodicVerdict(std::max({recent_ms, current_verdict_ms, 0.0}), recent_ms >= 0, check);
					}
				}

				if(e.no_longer_signalled) {
					c.no_longer_signalled++;
					if(kv.first == "0/2")
						services_gone.insert(ekv.first);
				} else {
					c.histogram.Merge(entity.histogram);
					c.worst_gap_ms = std::max(c.worst_gap_ms, e.max_gap_ms);
					Worst(c.verdict, e.verdict);
					Worst(c.verdict_60s, e.verdict_60s);
					// FIG 1/n, 2/n: the extension is the first field of the key
					if(kv.first == "1" || kv.first == "2") {
						std::pair<FIGVerdict, FIGVerdict>& fv = fig_verdicts["FIG " + kv.first + "/" + std::to_string(ekv.first >> 48)];
						Worst(fv.first, e.verdict);
						Worst(fv.second, e.verdict_60s);
					}
				}
				c.entities.push_back(e);
			}
		} else {
			for(const Event& event : events) {
				if(event.check_id != kv.first)
					continue;
				FIGVerdict v = EventVerdict(event);
				c.histogram.Merge(event.histogram);
				Worst(c.verdict, v);
				// last 60 s: the events open or whose window ended in the last 60 s (a finding: its last
				// occurrence in the last 60 s)
				if(!event.complete || event.t0_ms + event.window_ms >= now_ms - LAST_MS || (event.finding && event.gaps.last_ms >= now_ms - LAST_MS))
					Worst(c.verdict_60s, v);
				c.worst_gap_ms = std::max(c.worst_gap_ms, EventMaxGap(event));
			}
		}

		// a findings check evaluated without any finding (in the last 60 s): OK
		if(check.evaluated) {
			if(c.verdict == FIGVerdict::NONE)
				c.verdict = FIGVerdict::OK;
			if(c.verdict_60s == FIGVerdict::NONE)
				c.verdict_60s = FIGVerdict::OK;
		}

		// only checks that have seen something are of interest
		if(c.entities.empty() && c.events == 0 && !check.evaluated)
			continue;

		if(kv.first != "1" && kv.first != "2") {
			std::pair<FIGVerdict, FIGVerdict>& fv = fig_verdicts[c.fig];
			Worst(fv.first, c.verdict);
			Worst(fv.second, c.verdict_60s);
		}
		snapshot.checks.push_back(c);
	}

	// services (and their components) still signalled
	for(const std::pair<const uint64_t, int>& kv : service_components) {
		if(services_gone.count(kv.first))
			continue;
		snapshot.services++;
		snapshot.components += kv.second;
	}

	for(const std::pair<const std::string, Fig>& kv : figs) {
		FIG_ANALYSIS_FIG f;
		f.fig = kv.first;
		f.description = kv.second.description;
		f.count = kv.second.gaps.count;
		f.bytes = kv.second.bytes;
		f.rate_per_s = observed_ms > 0 ? f.count * 1000.0 / observed_ms : 0;
		// including the current interval and the wait for its very first occurrence
		bool measurable;
		double current_ms = MeasureGap(kv.second.gaps.last_ms, now_ms, 0, measurable);
		double first_ms = MeasureGap(0, kv.second.gaps.first_ms, 0, measurable);
		f.max_gap_ms = std::max({kv.second.gaps.max_gap_ms, current_ms, first_ms});

		std::map<std::string, std::pair<FIGVerdict, FIGVerdict>>::const_iterator vit = fig_verdicts.find(f.fig);
		f.verdict = vit != fig_verdicts.end() ? vit->second.first : FIGVerdict::NONE;
		f.verdict_60s = vit != fig_verdicts.end() ? vit->second.second : FIGVerdict::NONE;
		snapshot.figs.push_back(f);
	}
	// FIG 0/x in numerical order, then FIG 1/x, ...
	std::sort(snapshot.figs.begin(), snapshot.figs.end(), [](const FIG_ANALYSIS_FIG& a, const FIG_ANALYSIS_FIG& b) {
		int ta, ea = -1, tb, eb = -1;
		sscanf(a.fig.c_str(), "FIG %d/%d", &ta, &ea);
		sscanf(b.fig.c_str(), "FIG %d/%d", &tb, &eb);
		return ta != tb ? ta < tb : ea < eb;
	});

	for(std::list<Event>::const_reverse_iterator it = events.rbegin(); it != events.rend(); ++it) {
		FIG_ANALYSIS_EVENT e;
		e.time = it->time;
		e.t_ms = it->t0_ms;
		e.fig = it->fig;
		e.entity = it->entity;
		e.event = it->event;
		e.requirement = it->requirement;
		e.repetitions = (int) it->gaps.count;
		e.span_ms = it->gaps.count ? it->gaps.last_ms - it->gaps.first_ms : 0;
		e.max_gap_ms = it->judged ? EventMaxGap(*it) : it->gaps.max_gap_ms;
		e.complete = it->complete;
		e.fixed = it->fixed;
		e.finding = it->finding;
		e.lasting = it->lasting;
		e.verdict = EventVerdict(*it);
		e.note = it->note;
		if(it->after_window)
			e.note += std::string(e.note.empty() ? "" : "; ") + "+" + std::to_string(it->after_window) + " repetition(s) after the window, not judged";
		e.nominal_ms = it->nominal_ms;
		e.histogram = it->histogram;
		snapshot.events.push_back(e);
	}

	return snapshot;
}
