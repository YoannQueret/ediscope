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

#ifndef FIG_ANALYZER_H_
#define FIG_ANALYZER_H_

#include <cstdint>
#include <ctime>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <chrono>
#include <string>
#include <vector>


// --- FIG analysis -----------------------------------------------------------------
// Measures how often every FIG is repeated in the FIC, and checks it against the repetition rates
// of ETSI TS 103 176 V2.6.1 clause 4 and table 1 (which builds on ETSI EN 300 401 V2.2.1 clause 6.1):
//
// - MCI (FIG 0/0, 0/1, 0/2, 0/3, 0/7, 0/14): all of it every 96 ms - FIG 0/0 and 0/7 strictly, in
//   every 96 ms period (EN 300 401 clauses 6.4.1, 6.4.2, TS 101 756 annex D.2.1, no "one third"
//   tolerance), their positions and the completeness of the MCI checked too; FIG 0/8 and FIG 0/13: at
//   least every 1 s (clause 4 only exempts FIG 0/8 for data components, but annex F's compliant
//   example signals FIG 0/8 for every component at 1 s - followed here)
// - SI (FIG 0/5, 0/9, 0/10, 0/17, 0/18, 0/20, 0/25, 1/x, 2/x): once per second
// - FIG 0/6, 0/21, 0/24 long form (database definition): all information at least every 2 minutes
// - FIG 0/6 activation state: at least every 10 seconds
// - FIG 0/6, 0/21, 0/24 short form CEI (change event indication): once per second for 5 seconds
// - FIG 0/19, 0/26 announcement switching: start 10 times per second for 5 seconds, continuation
//   once per second, end (ASw flags = 0) 10 times per second for 2 seconds
//
// "The actual repetition rates (...) shall not fall below one third of the nominal rates", hence
// three verdicts: OK (at the nominal rate), DEGRADED (slower, but not below one third of it) and FAIL.
//
// Repetition is measured per entity - each sub-channel for FIG 0/1, each service for FIG 0/2 or
// FIG 1/1, each database key for FIG 0/6/0/21/0/24, ... - since that is how the requirements are
// phrased. Time is counted in frames (24 ms each), from the frame index carried with each FIC
// (EDI DLFC, ETI FCT and FP): network jitter doesn't affect the figures, and lost, duplicated or
// reordered frames are told apart. An occurrence is dated by its 96 ms transmission frame (the 12
// FIBs of transmission mode I are all sent at its start), so intervals are whole transmission
// frames and the limits are rounded up to whole transmission frames. Missing data (lost frames,
// FIBs with a CRC error) can only hide occurrences, so an interval spanning it is judged on its
// parts certainly free of it. See doc/fig-analysis.md.
// Fed with the raw FIC of every frame, independently of (and next to) FICDecoder.

enum class FIGVerdict {NONE, OBSERVING, OK, DEGRADED, FAIL};

// a series of occurrences and the intervals measured between them
struct FIGGapStats {
	uint64_t count = 0;			// occurrences
	double first_ms = 0;
	double last_ms = 0;
	uint64_t gaps = 0;			// intervals measured
	double min_gap_ms = 0;
	double max_gap_ms = 0;
	double sum_gap_ms = 0;
	uint64_t unmeasurable = 0;	// intervals not measurable (spanning missing data)

	void Occurred(double t_ms);
	void AddGap(double gap_ms);
	double AvgGap() const {return gaps ? sum_gap_ms / gaps : 0;}
};

// distribution of the intervals between repetitions, in classes relative to the nominal interval:
// <= 1x (nominal), <= 1.5x, <= 2x, <= 3x (the minimum rate allowed), <= 5x, <= 10x, > 10x - each
// limit rounded up to whole transmission frames, as for the verdicts
struct FIGHistogram {
	static const int classes = 7;
	static const double limits[classes - 1];	// upper limit of each class, in multiples of the nominal interval
	static double Limit(int c, double nominal_ms);	// upper limit of class c (< classes - 1), in ms
	uint64_t counts[classes] = {};

	void Add(double gap_ms, double nominal_ms);
	void Merge(const FIGHistogram& other);
	uint64_t Total() const;
};

// --- snapshot, as shown by the UI -----------------------------------------------------------------
struct FIG_ANALYSIS_ENTITY {
	std::string name;
	uint64_t count;
	double since_last_ms;	// time since its last occurrence
	uint64_t intervals;		// intervals measured (min/avg only meaningful if any)
	double min_gap_ms;
	double avg_gap_ms;
	double max_gap_ms;		// largest interval measured, including the current one (since_last_ms)
	uint64_t unmeasurable;	// intervals not measurable (spanning missing data), including the current one
	FIGVerdict verdict;		// since the start of the analysis
	FIGVerdict verdict_60s;	// over the last 60 s
	bool no_longer_signalled;	// not seen for 10 nominal intervals (at least 10 s): out of its check's verdict
	time_t last_seen;		// wall clock, when last seen
	std::string state;		// e.g. "no start of database", "no longer signalled"
	FIGHistogram histogram;	// of the completed intervals (not the current one)
};

struct FIG_ANALYSIS_CHECK {
	std::string fig;			// e.g. "FIG 0/6"
	std::string usage;			// e.g. "Long form, database definition"
	std::string requirement;	// e.g. "all information at least every 2 minutes"
	double nominal_ms;
	std::vector<FIG_ANALYSIS_ENTITY> entities;
	double worst_gap_ms;		// over all entities still signalled
	FIGVerdict verdict;			// worst over all entities still signalled (or events), since the start
	FIGVerdict verdict_60s;		// the same over the last 60 s
	int no_longer_signalled;	// entities no longer signalled
	bool burst;					// verdicts come from the events (CEI, announcements) instead of entities
	bool conformity;			// a conformity check (findings, reconfiguration: doc sections 5.4 to 5.6), not a repetition one
	int events;					// number of events, for a burst check
	FIGHistogram histogram;		// all entities (or events) together
};

struct FIG_ANALYSIS_FIG {
	std::string fig;			// e.g. "FIG 0/1"
	std::string description;	// e.g. "Basic sub-channel organization"
	uint64_t count;
	uint64_t bytes;
	double rate_per_s;
	double max_gap_ms;			// between two occurrences of this FIG, whatever their content
	FIGVerdict verdict;			// worst of its checks (FIG 1/n, 2/n: of its own entities), NONE if no requirement applies
	FIGVerdict verdict_60s;		// the same over the last 60 s
};

struct FIG_ANALYSIS_EVENT {
	time_t time;				// wall clock, when it started
	double t_ms;				// observation time, when it started
	std::string fig;
	std::string entity;
	std::string event;			// e.g. "CEI", "Announcement start (Traffic flash)"
	std::string requirement;
	int repetitions;
	double span_ms;				// first to last repetition
	double max_gap_ms;			// longest interval, the silence up to the end of the window included
	bool complete;				// its window is over (else still collecting)
	bool fixed;					// not a burst (e.g. a reconfiguration): no repetitions nor intervals
	bool finding;				// a finding (FIG 0/0 position, MCI completeness, ...): repetitions = occurrences
	bool lasting;				// a finding that is a state (e.g. MCI incomplete): shown as its duration (span_ms)
	FIGVerdict verdict;
	std::string note;
	double nominal_ms;			// nominal interval during the burst
	FIGHistogram histogram;
};

// a series of anomalies of the input (time base, FIB CRC errors, malformed fields) - see
// doc/fig-analysis.md section 4
struct FIG_ANALYSIS_ANOMALY {
	uint64_t id;				// unique, never reused (even after a reset)
	time_t time;				// wall clock, the first one of the series
	time_t last_time;			// wall clock, the last one
	double t_ms;				// observation time, the first one and the last one
	double last_ms;
	std::string kind;			// e.g. "Frames lost", "FIB CRC errors"
	uint64_t count;				// frames lost or dropped, FIBs, fields, FIG 0/0, reconnections, jumps
	std::string detail;
};

struct FIG_ANALYSIS_SNAPSHOT {
	double observed_ms = 0;		// from the frame index, lost frames included
	uint64_t frames = 0;		// analysed
	uint64_t frames_lost = 0;
	uint64_t duplicates = 0;	// dropped
	uint64_t out_of_order = 0;	// dropped
	uint64_t discontinuities = 0;	// lost frames, reconnections, jumps of the frame index
	uint64_t index_mismatches = 0;	// FIG 0/0 CIF count not matching the frame index
	uint64_t malformed_fields = 0;	// fields cut short by the end of their FIG (not counted), FIGs running past their FIB
	uint64_t fibs = 0;
	uint64_t fib_crc_errors = 0;
	double fic_load = 0;		// share of the FIB bytes carrying FIGs (vs. padding)
	int services = 0;			// from FIG 0/2
	int components = 0;
	std::vector<FIG_ANALYSIS_FIG> figs;
	std::vector<FIG_ANALYSIS_CHECK> checks;
	std::vector<FIG_ANALYSIS_EVENT> events;	// most recent first
	std::vector<FIG_ANALYSIS_ANOMALY> anomalies;	// most recent first
};


// --- FIGAnalyzer -----------------------------------------------------------------
class FIGAnalyzer {
private:
	enum class CheckKind {PERIODIC, BURST};
	// why an entity is out of the verdicts before its time: removed by a multiplex reconfiguration,
	// or its database entry deleted by a CEI (TS 103 176 clause 5.2.5.1, 5.3.5.1, 5.4.5.1)
	enum class Removal {NONE, RECONFIGURATION, CEI};

	struct Entity {
		std::string name;
		FIGGapStats gaps;
		double verdict_gap_ms = 0;	// largest interval for the verdict (reconfiguration allowance applied)
		FIGHistogram histogram;
		bool continuation = false;	// database key seen in a continuation (C/N = 1)
		double wait_from_ms = 0;	// its start of database awaited from then (the last reconfiguration before it, or the start)
		time_t last_seen = 0;		// wall clock
		std::deque<std::pair<double, double>> recent;	// (end, interval for the verdict) of the intervals ended in the last 60 s
		double last_closed_ms = -1;	// interval for the verdict of the last ended interval
		Removal removal = Removal::NONE;	// out of the verdicts until signalled again (see Reconfigure, CEI)
		// announcement continuation (see Announcement): not expected between announcements, nor
		// during the start burst - and once the start burst is over, expected from its last
		// repetition (anchor_ms) rather than from the last occurrence
		bool suspended = false;
		double anchor_ms = -1;
		uint64_t db_key = 0;		// database continuation: the key it belongs to (see DatabaseContinuation)
	};

	struct Check {
		std::string fig;
		std::string usage;
		std::string requirement;
		CheckKind kind;
		double nominal_ms;			// periodic: nominal interval; burst: nominal interval during the burst
		double burst_window_ms;		// burst: how long the burst shall last
		bool strict;				// periodic: no "one third" tolerance (beyond the nominal: FAIL)
		bool no_allowance = false;	// periodic: no reconfiguration allowance (FIG 0/0)
		bool evaluated = false;		// findings check: evaluated at least once (OK while no finding)
		bool no_first_wait = false;	// slow check whose entities may legitimately appear at any time (database continuations: a new content)
		bool conformity = false;	// a conformity check, not a repetition one (shown in its own tab)
		bool announcement = false;	// announcement continuation: expected for the whole announcement, never "no longer signalled"
		std::map<uint64_t, Entity> entities;
		int events;
		int order;			// definition order, for display
	};

	struct Fig {
		std::string description;
		FIGGapStats gaps;
		uint64_t bytes = 0;
		std::vector<std::string> check_ids;	// the checks this FIG feeds
	};

	struct Event {
		time_t time;
		double t0_ms;
		std::string check_id;
		std::string fig;
		std::string entity;
		std::string event;
		std::string requirement;
		double nominal_ms;
		double window_ms;
		FIGGapStats gaps;
		FIGHistogram histogram;
		bool complete;
		bool judged;		// false: can't be judged (see note)
		std::string note;
		int after_window = 0;		// CEI: repetitions after the window (not judged)
		double after_window_last_ms = 0;
		bool fixed = false;			// not a burst: its verdict is fixed_verdict (e.g. a reconfiguration)
		FIGVerdict fixed_verdict = FIGVerdict::NONE;
		bool finding = false;		// see FIG_ANALYSIS_EVENT
		bool lasting = false;
	};

	// a multiplex reconfiguration being announced (FIG 0/0 change flags, EN 300 401 clause 6.5)
	struct Reconfiguration {
		bool announced = false;
		int occurrence = -1;		// lower part of the CIF count of the first CIF of the next configuration
		int64_t announce_pos = -1;	// frame position where the announcement was first seen
		int64_t switch_pos = -1;	// frame position of that first CIF
		double next_first_ms = -1;	// when MCI of the next configuration was first seen
		std::map<std::string, std::set<uint64_t>> next_entities;	// check -> entities of the next configuration (MCI with C/N = 1)
		int legacy_flags = 0;		// change flags "01" (bit 1) and "10" (bit 2) seen: no longer allowed in transmission
		int next07_services = -1;	// FIG 0/7 of the next configuration (C/N = 1): Services and Count (-1: not seen)
		int next07_count = -1;
		std::string note;			// findings while announced
	};

	// announcement switching state of one cluster (FIG 0/19) or OE cluster (FIG 0/26)
	struct Cluster {
		std::string name;		// e.g. "Cluster 01"
		bool active = false;
		uint16_t asw = 0;
		bool new_flag = false;	// of the last occurrence
		bool seen = false;		// at all since the start of the analysis
		double start_ms = 0;	// of the current announcement
		Event *start_event = nullptr;	// while its burst window is open
		Event *end_event = nullptr;
	};

	// a series of anomalies of the input: of the same kind (and key) as long as they come within 10 s
	// of each other - CIF count mismatches: as long as the FIG 0/0 that follow mismatch by the same
	// offset (doc/fig-analysis.md section 4)
	enum class AnomalyKind {CIF_COUNT, FRAMES_LOST, DUPLICATES, OUT_OF_ORDER, RECONNECTION, INDEX_JUMP, FIB_CRC, MALFORMED};
	struct Anomaly {
		uint64_t id;
		AnomalyKind kind;
		std::string key;		// the series within its kind: the offset (CIF count), the FIG (malformed field)
		time_t time;			// wall clock, the first one and the last one
		time_t last_time;
		double t_ms;			// observation time, the first one and the last one
		double last_ms;
		uint64_t count = 0;		// frames lost or dropped, FIBs, fields, FIG 0/0, reconnections, jumps
		uint64_t groups = 0;	// frames lost: gaps; FIB CRC errors: frames
		uint64_t largest = 0;	// frames lost: the longest gap
		int64_t last_pos = -1;	// FIB CRC errors: frame position of the last one
		std::string first;		// the first one (frame, FIB, values)
		std::string last;		// the last one
		std::string what;		// malformed field: what is wrong...
		std::string bytes;		// ...and the FIG's bytes, from its header
	};

	std::mutex mutex;

	// missing data (lost frames, FIBs with a CRC error): the transmission frames concerned, from the
	// first to the last (as times, multiples of 96 ms), oldest first, merged
	struct MissingRange {
		double start_ms;
		double end_ms;
	};

	double now_ms;			// time of the current transmission frame (when its FIBs were sent)
	double observed_ms;		// observation time, up to the end of the current frame

	// time base: the frame index carried with each FIC (doc/fig-analysis.md section 3.1)
	int64_t frame_pos;		// position of the current frame, in frames since the first one
	int frame_index;		// frame index of the current frame (-1: none), modulo frame_modulus
	int frame_modulus;
	int tf_offset;			// (CIF count - frame_pos) mod 4: CIF count mod 4 = 0 starts a transmission frame
	int64_t tf;				// transmission frame of the current frame, since the first one
	int64_t next_config_tf;	// last transmission frame with MCI of the next configuration (C/N = 1)
	std::chrono::steady_clock::time_point frame_clock;	// when the current frame was received
	int prev_fct;			// FCT and FP of the current frame (-1: none)
	int prev_fp;
	bool fp_valid;			// FP follows the CIF count (else FCT is used alone)
	bool discontinuity_pending;	// signalled by the source (e.g. a reconnection)
	int rejected_in_row;	// frames dropped in a row (duplicates, out of order)

	uint64_t frames;
	uint64_t frames_lost;
	uint64_t duplicates;
	uint64_t out_of_order;
	uint64_t discontinuities;
	uint64_t index_mismatches;
	uint64_t malformed_fields;
	std::list<Anomaly> anomalies;	// oldest first
	uint64_t anomaly_ids = 0;		// the last id given (not reset)
	bool mismatch_open;				// the last FIG 0/0 mismatched the frame index...
	std::string mismatch_offset;	// ...by that offset
	size_t fib_in_frame;			// the FIB being analysed: its number in its frame (from 0)
	const uint8_t *fig_raw;			// the FIG being analysed, from its header, and its name
	size_t fig_raw_len;
	std::string fig_name;
	std::deque<MissingRange> missing;
	double missing_pruned_until_ms;	// missing data before this time is no longer known
	uint64_t fibs;
	uint64_t fib_crc_errors;
	uint64_t fig_bytes;
	std::map<std::string, Fig> figs;		// "FIG 0/1" -> stats
	std::map<std::string, Check> checks;	// check id -> check
	std::list<Event> events;				// oldest first (a list: open events are pointed to)
	std::map<std::pair<std::string, uint64_t>, Event*> open_cei;	// (check, key) -> its open CEI event
	std::map<std::pair<std::string, uint64_t>, Cluster> clusters;	// (FIG, entity) -> state
	std::map<uint64_t, int> service_components;	// (P/D, SId) -> number of components (FIG 0/2)
	Reconfiguration reconf;
	int switches;				// reconfigurations so far
	// MCI completeness and FIG 0/7 (doc/fig-analysis.md section 5.5)
	struct ComponentRef {
		int tmid;		// 0, 1: stream mode (id: SubChId), 3: packet mode (id: SCId)
		int id;
		bool primary;	// P/S
	};
	std::map<uint64_t, std::vector<ComponentRef>> service_refs;	// FIG 0/2 (P/D, SId) -> its components
	std::map<uint64_t, std::pair<bool, int>> fig08_targets;	// FIG 0/8 Key(P/D, SId, SCIdS) -> (long form: SCId, else SubChId; the id)
	std::map<int, int> packet_subchannels;	// FIG 0/3 SCId -> SubChId
	int fig07_services;			// of the last FIG 0/7 of the current configuration (-1: none)
	double fig07_ms;			// when
	int fig07_count;			// its Count (-1: none)...
	int fig07_switches;			// ...and the reconfigurations seen up to then
	int64_t completeness_tf;	// transmission frame of the last completeness check
	std::map<std::string, double> pending_since;	// finding key -> since when its condition holds
	std::map<std::string, Event*> open_findings;	// finding key -> its event, while a series
	// coding (TS 101 756 annex D, doc section 5.6)
	std::vector<uint8_t> fig09_last, fig09_prev;	// the last two different FIG 0/9 contents...
	double fig09_change_ms;		// ...and when the last one replaced the previous one
	double fig10_long_ms;		// last FIG 0/10 in the long form (-1: none)
	std::map<uint32_t, std::pair<int, double>> pty_sd;	// FIG 0/17 SId -> (last S/D flag, when it last changed)
	std::set<uint64_t> fig08_in_frame;	// FIG 0/8 / FIG 0/13 of the current configuration in the current frame: Key(P/D, SId, SCIdS)
	std::set<uint64_t> fig13_in_frame;
	size_t fig_in_fib;			// the FIG being analysed: its number in its FIB (from 0)
	bool fib_starts_with_00;	// the FIB being analysed starts with FIG 0/0
	int64_t last_switch_pos;	// frame position of the last reconfiguration (-1: none)
	double first_switch_ms;		// time of the first reconfiguration (-1: none)
	double last_switch_ms;		// time of the last reconfiguration (-1: none)
	Event *reconf_event;		// the last reconfiguration's event, while its window is open

	void InitChecks();
	void AddCheck(const std::string& id, const std::string& fig, const std::string& usage, const std::string& requirement, CheckKind kind, double nominal_ms, double burst_window_ms = 0, bool strict = false);
	void Occurrence(const std::string& check_id, uint64_t key, const std::string& name);
	void Interval(const std::string& check_id, const Check& check, Entity& entity, double from_ms);
	void SuspendContinuation(const std::string& check_id, uint64_t key, bool close);
	void ResumeContinuation(const std::string& check_id, uint64_t key, const std::string& name, double from_ms);
	void Continuation(const std::string& check_id, uint64_t key, const std::string& name);
	void DatabaseContinuation(const std::string& check_id, uint64_t key, const std::string& name, const uint8_t *field, size_t field_len, int mask_byte, uint8_t mask);
	void SuspendNextConfiguration();
	void MCI(bool cn, const std::string& check_id, uint64_t key, const std::string& name);
	void ReconfigurationAnnounced(int flags, int occurrence, int cif_low);
	static std::string LegacyFlagsNote(int legacy_flags);
	void ReconfigurationWithdrawn();
	void Reconfigure();
	void CEI(const std::string& check_id, uint64_t key, const std::string& name);
	Event& Finding(const std::string& check_id, const std::string& entity, const std::string& what, const std::string& detail, bool lasting, FIGVerdict verdict = FIGVerdict::FAIL);
	void CheckSameCIF();
	void PendingFinding(const std::string& check_id, const std::string& entity, const std::string& what, const std::string& detail, std::set<std::string>& holding, double hold_ms = 0);
	bool Alive(const std::string& check_id, uint64_t key) const;
	void CheckPositions(const uint8_t *data, size_t len);
	void CheckCompleteness();
	void Announcement(const std::string& fig, uint64_t key, const std::string& name, uint16_t asw, bool new_flag);
	Event& OpenEvent(const std::string& check_id, const std::string& entity, const std::string& event, double window_ms, double nominal_ms, bool already_running);
	void AddToEvent(Event& event);
	void ShortenWindow(Event& event, const std::string& reason);
	void TrimEvents(const std::string& check_id);
	void ForgetEvent(const Event *event);
	void CloseExpiredEvents();
	static double WindowEnd(const Event& event);

	Anomaly* LastAnomaly(AnomalyKind kind, const std::string& key);
	Anomaly& NewAnomaly(AnomalyKind kind, const std::string& key);
	Anomaly& AnomalySeries(AnomalyKind kind, const std::string& key);
	void ExtendAnomaly(Anomaly& anomaly);
	std::string FIBText() const;
	void Malformed(const std::string& what);
	static std::string IndexText(int index, int modulus, int64_t pos);
	static std::string AnomalyName(AnomalyKind kind);
	static std::string AnomalyDetail(const Anomaly& anomaly);

	int FrameIndex(int dlfc, int fct, int fp, int& modulus);
	void AddMissing(int64_t first_tf, int64_t last_tf);
	double VerdictGap(double gap_ms, double from_ms, const Check& check) const;
	bool MissingBetween(double a_ms, double b_ms) const;
	double MeasureGap(double a_ms, double b_ms, double limit_ms, bool& measurable) const;

	void ProcessFIB(const uint8_t *fib);
	void ProcessFIG(int type, const uint8_t *data, size_t len);
	void ProcessFIG0(const uint8_t *data, size_t len);
	void ProcessFIG1(const uint8_t *data, size_t len);
	void ProcessFIG2(const uint8_t *data, size_t len);

	static double OKLimit(double nominal_ms);
	static double DegradedLimit(double nominal_ms);
	static double NoLongerSignalledLimit(double nominal_ms);
	static FIGVerdict PeriodicVerdict(double max_gap_ms, bool has_closed_gap, const Check& check);
	double EventMaxGap(const Event& event) const;
	FIGVerdict EventVerdict(const Event& event) const;
public:
	FIGAnalyzer();

	// one frame's FIC (3 FIBs in transmission mode I/II/IV, 4 in mode III) - 24 ms of observation -
	// with the frame counters carried with it (-1: not available): EDI DLFC, ETI/EDI FCT and FP
	void ProcessFIC(const uint8_t *data, size_t len, int dlfc = -1, int fct = -1, int fp = -1);
	// the input was interrupted (e.g. the source reconnects): the next frame follows a discontinuity
	void Discontinuity();
	void Reset();

	FIG_ANALYSIS_SNAPSHOT Snapshot();

	static std::string FIGDescription(int type, int ext);
	static std::string FormatInterval(double ms);
	static std::string AnnouncementTypeName(uint16_t asw);
};

#endif /* FIG_ANALYZER_H_ */
