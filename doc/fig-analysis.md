# FIG analysis

How EDIScope's FIG analysis (`Tools > FIG Analysis`) measures the repetition of every FIG in the
FIC and judges it against the repetition rates of the standards.

The code is in `src/fig_analyzer.cpp` / `.h` (the analysis) and `src/ediscope_qt_fig.cpp` / `.h`
(the window).


## 1. Standards

| Document | Used for |
|---|---|
| ETSI TS 103 176 V2.6.1 (2026-07), clause 4 and table 1 | Nominal repetition rates, the "one third" minimum rate, bursts (CEI, announcements) |
| ETSI TS 103 176 V2.6.1, clauses 5 and 7 | Databases and CEI (the entry is deleted), announcements |
| ETSI EN 300 401 V2.2.1 (2026-06), clauses 5.1, 5.2 | FIB structure, mapping of FIBs to CIFs and transmission frames |
| ETSI EN 300 401 V2.2.1, clauses 6.1, 6.4.1, 6.5 | MCI signalled in every 96 ms period, FIG 0/0 (fixed position, change flags), multiplex reconfiguration |
| ETSI EN 300 401 V2.2.1, clauses 6.x and 8.1.x | Syntax of each FIG, database keys (SIV, CEI), announcement continuation |
| ETSI TS 101 756 V2.5.1 (2025-06), annex D | FIC coding rules (FIG 0/0 and 0/7 positions maintained during a reconfiguration, FIG 0/14 for all packet mode sub-channels, labels, coding of FIG 0/6, 0/9, 0/10, 0/17, 0/18, 0/19, 0/21, deprecated FIGs, 5.6) |
| ETSI TS 104 089 V1.1.1 (2024-09), clause 6.6 | FIG 0/15 (emergency warning system): all information once per second |
| ETSI TS 102 693 V1.1.2 (2009-11), ETS 300 799 (1997-09) | EDI (`deti` TAG item) and ETI headers: frame counters, frame phase |

The window lists them with their versions (ⓘ button, section 8).

TS 103 176 clause 4 states the rule behind all verdicts: the nominal rates should be met, and
"the actual repetition rates (...) shall not fall below one third of the nominal rates". FIG 0/0
and FIG 0/7 are the exception: they are required in every 96 ms period, whatever the load of the
FIC (EN 300 401 clause 6.4.1, TS 101 756 annex D.2.1; section 9.5).


## 2. What is analysed

- Every FIB of the FIC of every frame, as received: from the EDI `deti` TAG item, or from the
  ETI(NI) frame. The analysis works on the FIC alone, next to (and independently of) the FIC
  decoder used for the display.
- Each FIB is checked with its CRC. A FIB with a wrong CRC is not analysed and is counted as a FIB
  CRC error.
- Each FIG of a valid FIB is counted:
  - at FIG level (FIG type/extension, whatever its content): count, rate, bytes, longest
    interval;
  - per **entity** for the FIGs covered by a requirement: each sub-channel for FIG 0/1, each
    service for FIG 0/2, each database key for FIG 0/6, ... (section 5). The requirements are
    phrased per entity, so they are judged per entity.
- The analysis starts when the FIG Analysis window is opened (or right away when a source starts
  while the window is open). It then runs until the source changes, whether the window stays open
  or not. `Reset` starts it again from scratch.

The analysis is fed on **reception** of each frame, before EDI frames are scheduled for playback.
A frame received too late to be played (its timestamp already past) is still analysed: the
analysis covers what is on the wire, independently of the player. The same goes for an ETI frame
whose ERR field or main stream CRC makes the player discard it: its FIBs are analysed, each FIB
having its own CRC.

So that every frame received reaches the analysis:

- PFT (EDI over UDP): the fragments left over once a packet has been rebuilt with FEC are ignored,
  and only the packets well behind the newest one are discarded, so packets still being assembled
  are kept when the multiplexer interleaves fragments. A packet already rebuilt (the last 64) is
  not rebuilt a second time when its fragments arrive again, e.g. over a second network path.
- TCP and stdin (Linux): a live input is read unbuffered, so a frame is handed on as soon as it has
  arrived, not held back in the stdio buffer until the next one.
- ETI: duplicates are told by the frame counter (FCT), so one missing frame costs only that frame.
  A false sync (the FSYNC pattern within other data) is told by the header CRC and skipped, so the
  frame that follows is kept.
- Malformed input is rejected instead of crashing or stalling the reception: an empty or
  truncated PFT packet, an AF packet whose length is absurd or doesn't match its datagram (the
  reception then resyncs on the next packet), TAG items running past their packet, an ETI frame
  length (FL) or sub-channel sizes running past the frame, a truncated FIG 0/18.


## 3. Time base

### 3.1 Frame index

Each FIC is dated by the frame counter carried in the stream with it, not by the order in which it
reaches the analysis:

| Source | Frame index `c` | Modulus `M` | Wraps every |
|---|---|---|---|
| EDI | DLFC = 250 × FCTH + FCT (`deti` header: FCTH = bits b4..b0 of the first byte, FCT = second byte) | 5000 | 120 s |
| ETI | the CIF count modulo 1000, from FCT (CIF count mod 250, FC field) and FP (CIF count mod 8, FC field) | 1000 | 24 s |
| ETI, FP not following the CIF count | FCT alone | 250 | 6 s |

FP is taken as the CIF count modulo 8, as it is on every stream checked. If it turns out not to be
(FCT one frame on but FP not, or FCT and FP of different parity), FCT is used alone from then on,
with a message in the log.

The CIF count carried by FIG 0/0 (EN 300 401 clause 6.4.1, modulus 5000) is the one of the frame
carrying it, and is used as a cross-check: a FIG 0/0 whose CIF count doesn't match the frame index
(modulo `M`) is counted as a mismatch, the sign of a multiplexer or converter bug, and listed with
its offset (section 4.1). The mismatches counted against FCT and FP (and their series) are discarded
if FP then turns out not to follow the CIF count.

From one FIC to the next, with `d = (c − c_previous) mod M`:

| `d` | Meaning | Handling |
|---|---|---|
| 1 | next frame | normal |
| 0 | duplicate (e.g. a redundant UDP path) | dropped, counted |
| 2 to M/2 | `d − 1` frames missing | time advances by `d` frames; the lost frames are counted; a **discontinuity** is recorded |
| above M/2 | late or out-of-order frame | dropped, counted |

A gap longer than one wrap (e.g. a long outage) is sized with the time elapsed on the steady clock
since the previous frame: the advance is the value congruent to `d` modulo `M` that is closest to
that time. While frames come in at their pace (or faster, from a file) this is exactly the table
above; after an outage of `Δt`, `round((Δt − d × 24 ms) / (M × 24 ms))` whole wraps are added.

If 8 frames in a row are dropped as duplicates or out of order, the frame index itself has jumped
(e.g. a file made of several recordings): the analysis resyncs on it, the time elapsed being all
there is to size the gap, and records a discontinuity.

A reconnection of a TCP source is signalled to the analysis: the next frame is recorded as a
discontinuity, even when no frame is missing or no frame index is available. Without any frame
index, each FIC counts as the next frame.

### 3.2 Time of a FIB

EN 300 401 V2.2.1 knows only transmission mode I: a transmission frame lasts 96 ms and carries 4
CIFs and 12 FIBs (FIBs 0-2 for CIF 4r, 3-5 for CIF 4r+1, 6-8 for CIF 4r+2, 9-11 for CIF 4r+3, clause
5.1). All 12 FIBs are transmitted together, in the three FIC symbols at the start of the
transmission frame.

So the time that matters is the **transmission frame**: an occurrence is dated by its transmission
frame `T = ⌊CIF count / 4⌋`, aligned on the CIF count (CIF count mod 4 = 0 starts a transmission
frame). The alignment comes from the frame index (DLFC, or FCT and FP: their moduli are multiples
of 4); with FCT alone (modulus 250, not a multiple of 4), from the CIF count of FIG 0/0. On every
stream checked, FIG 0/0 is in the first FIB of the frame with CIF count mod 4 = 0, i.e. at the
start of the transmission frame, as EN 300 401 clause 6.4.1 requires (checked, 5.5). Intervals are whole numbers of
transmission frames, i.e. multiples of 96 ms. The position of a FIG among the 12 FIBs of its
transmission frame is not taken into account (nor shown): a FIG sent in every transmission frame is
never judged late, whatever its position within it.

Missing data (3.3) is also counted per transmission frame: an entity seen in a transmission frame
is seen there, whatever else is missing in it; an interval spans missing data if a transmission
frame strictly between its two occurrences has some.

### 3.3 Missing data

With a correct time base, missing data (lost frames, FIBs with a wrong CRC, discontinuities) can
only **lengthen** a measured interval, never shorten it: it can cause a false DEGRADED or FAIL, but
no false OK. Therefore:

- an interval within its limit (the OK limit) stays OK, even across missing data;
- an interval beyond its limit that spans missing data is judged on its **parts certainly free of
  missing data**: from the occurrence to the first missing data, and from the last missing data to
  the next occurrence (or to now, for the current interval). The longer of the two is a guaranteed
  minimum of the real interval: if it exceeds the limit, the interval is judged with that value;
- otherwise the interval is **not measurable (data missing)**: it is counted as such, with no
  effect on the verdict, the statistics or the histogram;
- a burst (section 6) whose window contains missing data is "not judged (data missing)".

So an entity that stops being sent right after a CRC error is still caught, from the end of the
missing data on. Missing data is remembered for 30 minutes; an interval reaching further back is
taken as possibly spanning some.


## 4. Counters

The window's summary shows, since the start of the analysis (the counts of problems in bold and in
the warning colour when not zero):

- observation time (real time, from the frame index: lost frames included);
- frames analysed, frames lost, duplicates dropped, out-of-order frames dropped, discontinuities
  (lost frames, reconnections, jumps of the frame index);
- FIG 0/0 CIF count mismatches (3.1), only when there are any;
- malformed fields (5.1), only when there are any;
- FIBs, FIB CRC errors;
- FIC load: the share of the FIB data field carrying FIGs (vs. end marker and padding);
- services and service components (FIG 0/2), with what the FIC capacity allows according to TS 103
  176 clause 4 (up to 20 components: nominal rates achievable; around 40: about half; around 60:
  about a third, the minimum allowed).

Services that are no longer signalled (section 7.3) or removed by a reconfiguration (5.4) are not
counted.

### 4.1 Anomalies

What these counters count is also listed, in **series**, in the Anomalies tab: the anomalies of the
same kind (and of the same FIG, for malformed fields) less than 10 s apart (observation time) form
one series; FIG 0/0 CIF count mismatches form one series as long as the FIG 0/0 that follow mismatch
by the same offset (a correct FIG 0/0, or another offset, starts a new one). Each series is shown
with the time of its first anomaly (local time and observation time), the time of its last one,
its count and its detail. The last 100 series of each kind are kept (the counters keep counting).

Frames are named by their frame index (3.1): `DLFC n` (EDI), `index n (FCT f, FP p)` (ETI, the CIF
count modulo 1000), `FCT n` (ETI, FCT alone), or `frame #n (no frame index)` (frames since the
start). FIBs are numbered from 0 in their frame.

| Kind | Count | Detail |
|---|---|---|
| FIG 0/0 CIF count mismatches | FIG 0/0 | the CIF count against the frame index, and the offset (CIF count − frame index, from −`M`/2 + 1 to `M`/2); for a series, the first and last |
| Frames lost | frames | the frame index before and after the gap (and the wraps added from the time elapsed, 3.1); for several gaps, their number, the longest, the first and last |
| Duplicates dropped | frames | the frame dropped; for a series, the first and last |
| Out of order frames dropped | frames | the frame dropped, after the last frame analysed; for a series, the first and last |
| Reconnections | reconnections | signalled by the source: the frame that follows |
| Frame index jumps | jumps | the frame index before and after, and the frames lost according to the time elapsed (counted in the frames lost and discontinuities, not in a Frames lost series) |
| FIB CRC errors | FIBs | the FIB; for a series, the number of frames, the first and last |
| Malformed fields | fields | the FIG, what is wrong (bytes counted from the FIG header, byte 0), the FIB, and the bytes of the FIG from its header - of the first one of the series |

A reconnection with frames lost shows in both kinds, so does a frame index jump in the duplicates or
out of order frames dropped before it; the discontinuities counter counts each discontinuous frame
once.


## 5. Checks and entities

### 5.1 Periodic checks

| Check | FIG | Entity | Nominal | Requirement (TS 103 176) |
|---|---|---|---|---|
| MCI, ensemble information | 0/0 | the ensemble | 96 ms (per transmission frame), strictly | in every 96 ms period (EN 300 401 clause 6.4.1, see 9.5) |
| MCI, per sub-channel | 0/1 | SubChId | 96 ms (per transmission frame) | every 96 ms |
| MCI, per service | 0/2 | P/D + SId | 96 ms (per transmission frame) | every 96 ms |
| MCI, per packet mode component | 0/3 | SCId | 96 ms (per transmission frame) | every 96 ms |
| MCI, configuration information | 0/7 | the ensemble | 96 ms (per transmission frame), strictly | in every 96 ms period; current and next alternate during a reconfiguration (TS 101 756 annex D.2.1, see 9.5) |
| MCI, FEC per packet mode sub-channel | 0/14 | SubChId | 96 ms (per transmission frame) | every 96 ms |
| MCI, per programme service component | 0/8 (P/D = 0) | SId + SCIdS | 1 s | at least every 1 s (see 9.2) |
| MCI, per data service component | 0/8 (P/D = 1) | SId + SCIdS | 1 s | at least every 1 s |
| MCI, user applications per component | 0/13 | P/D + SId + SCIdS | 1 s | at least every 1 s |
| SI, language per component | 0/5 | SubChId (short form) or SCId (long form) | 1 s | once per second |
| SI, country, LTO and international table | 0/9 | the ensemble | 1 s | once per second |
| SI, date and time | 0/10 | the ensemble | 1 s | once per second |
| SI, programme type per service | 0/17 | SId | 1 s | once per second |
| SI, announcement support per service | 0/18 | SId | 1 s | once per second |
| SI, service component information | 0/20 | P/D + SId + SCIdS | 1 s | once per second, while signalled |
| SI, OE announcement support | 0/25 | SId | 1 s | once per second |
| SI, labels | 1/0, 1/1, 1/4, 1/5, 1/6 | the labelled ensemble, service, component or X-PAD application | 1 s | once per second |
| SI, extended labels | 2/x | as FIG 1, plus the segment | 1 s | once per second |
| Linkage set activation state | 0/6 | P/D + S/H + ILS + LSN | 10 s | at least every 10 seconds |
| Service linking database | 0/6 | P/D + S/H + ILS + LSN | 2 min | all information at least every 2 minutes |
| Frequency information database | 0/21 | OE + Id + R&M | 2 min | all information at least every 2 minutes |
| OE services database | 0/24 | OE + P/D + SId | 2 min | all information at least every 2 minutes |
| Database continuations | 0/6, 0/21, 0/24 | the key + the content of the continuation | 2 min | all information at least every 2 minutes |
| MCI of the next configuration | 0/1, 0/2, 0/3, 0/7, 0/14 (C/N = 1) | as for the current configuration | 192 ms | within two consecutive 96 ms periods, while a reconfiguration is announced (EN 300 401 clause 6.1) |
| FIG 0/8 and 0/13 of the next configuration | 0/8, 0/13 (C/N = 1) | as for the current configuration | 1 s | within the one second repetition period, while a reconfiguration is announced (EN 300 401 clause 6.1) |
| Announcement continuation | 0/19 / 0/26 | the cluster (0/26: OE cluster + target SId) | 1 s | once per second |
| EWS information | 0/15 | the ensemble's EWS signalling (any FIG 0/15) | 1 s | all information once per second (TS 104 089 clause 6.6.1) |

Notes:

- **Current configuration only.** For the MCI FIGs, a FIG with C/N = 1 describes the *next*
  configuration and is not counted (while a reconfiguration is announced, it is collected to tell
  what the reconfiguration removes, 5.4). For the FIG 0 extensions where C/N and OE are reserved (Rfu)
  except FIG 0/19 and 0/26, a FIG with either flag set is not counted either (it would signal an
  unknown feature). FIG 0/6, 0/21 and 0/24 use C/N for the database (5.2); FIG 0/21 and 0/24 use OE
  for other ensembles (for FIG 0/6, OE is reserved in EN 300 401 V2.2.1, and ignored).
- **One occurrence per transmission frame:** an entity appearing several times in the same
  transmission frame counts once, so duplicates neither shorten intervals nor inflate burst
  counts. The FIGs tab counts every FIG sent (count, rate, bytes).
- **Entity keys** keep every identifying field in full (32-bit SIds included), so two entities can
  never be merged. FIG 1/6 and 2/6 are identified by P/D + SId + SCIdS + X-PAD application type,
  FIG 1/4 and 2/4 by P/D + SId (16 or 32 bits) + SCIdS.
- **FIG 0/20 is temporary signalling** (TS 103 176 annex C): it is judged while signalled; when it
  stops, its entities become "no longer signalled" (7.3), not FAIL - the current interval of its
  entities is not judged, only the intervals between their occurrences.
- **Truncated fields:** a field cut short by the end of its FIG is not counted (it cannot be
  decoded reliably), and is counted as a malformed field (section 4); the rest of the FIG is
  skipped. A FIG whose length runs past the end of its FIB data field is a malformed field too;
  the rest of the FIB is skipped. Every field is checked in full, its optional parts included (e.g. FIG 0/13 user
  applications, FIG 0/20 transfer SId/EId, FIG 1 label and character flags).
- **EN 300 401 V1:** a few bits reserved in V2 had a meaning in V1: the 5-bit number of clusters
  of FIG 0/18 (3 bits after 5 Rfa bits in V2), the Region flag of FIG 0/19, the L and CC flags of
  FIG 0/17. They are read as in V1, which is right for both versions since V2 sets them to zero.
  The short form of FIG 0/5 is the exception: its bit b6, the MSC/FIC flag of V1 (a FIDCId), is
  "reserved for future use of the SubChId field" in V2.2.1 - a field with it set is a feature not
  known here, and is not counted.

### 5.2 Databases: FIG 0/6, 0/21, 0/24

These FIGs use the C/N flag for the Service Information Version (SIV) signalling of EN 300 401
clause 5.2.2.1: C/N = 0 marks the **start of database** for a database key, C/N = 1 a
**continuation**. TS 103 176 requires exactly one start of database per key (clauses 5.2.2, 5.3.2,
5.4.2), and receivers wait for it.

- **Cycle of a key:** one occurrence per field carrying the key in a **C/N = 0** FIG (FIG 0/6: long
  form; FIG 0/21: FI list with a frequency list; FIG 0/24: Number of EIds ≠ 0). This measures the
  "all information at least every 2 minutes" cycle. Several FI lists of the same key in the same
  FIG count once.
- **Continuations** (C/N = 1) are not cycle occurrences of the key. A key seen only in continuations, never
  with a start of database, is reported as a finding (state "no start of database"): receivers
  following the standard ignore it. As the analysis may start in the middle of a cycle, it is
  judged like the wait for a first occurrence, from the start of the analysis - or, for a key first
  seen after a reconfiguration (5.4), which may have come with it, from that reconfiguration:
  Observing up to 2 minutes, then Degraded, Not compliant after 6 minutes. Once its start of
  database comes, it is an ordinary key.
- **Activation state** (FIG 0/6): any long form, or a short form with C/N = 1 (control function).
- **CEI** (change event indication): FIG 0/6 short form, FIG 0/21 FI list without frequencies,
  FIG 0/24 with 0 EIds, each **with C/N = 0**. With C/N = 1 it is a control function, not a CEI,
  and is not counted.
- **A CEI deletes the entry:** "The database entry corresponding to the database key is deleted"
  (TS 103 176 clauses 5.2.5.1, 5.3.5.1, 5.4.5.1). From the CEI on, the key (and for FIG 0/6 the
  activation state of its linkage set) is **deleted by a CEI**: left out of the verdicts right
  away, as no longer signalled (7.3), without being overdue first. When it is defined again (its
  next start of database), it is judged again from its next interval. A key only seen in
  continuations so far is awaited from the CEI on.

- **Entry within 10 s:** "The complete database entry for each database key should be transmitted
  within 10 seconds" (TS 103 176 clauses 5.2.4.1, 5.3.4.1, 5.4.4.1; EN 300 401 clause 8.1): a
  period, from the start of database of a key to its last continuation. Each continuation is
  measured from the last start of database of its key: later than 10 s (10.08 s, in whole
  transmission frames), it is a finding (check "Database entry within 10 s", 5.5), Degraded - a
  "should" (9.6).

- **Recurrence of the continuations:** "all information at least every 2 minutes" covers the
  continuations too. Each continuation is an entity of its own (check "Long form, database
  continuations"): its key **and its content** - FIG 0/6: the long form field (its Id list), the LA
  flag left out (the activation state may change); FIG 0/21: the FI list entry (R&M, frequency
  list), the continuity flag left out; FIG 0/24: the field (CAId, EIds). Judged like the start of
  database (2 min nominal, 7.2). A content that changes without a CEI is a new entity - the former
  one, no longer sent, becomes overdue, Not compliant: "When a database entry needs to be changed,
  the CEI is signalled" (TS 103 176 clauses 5.2.4.2, 5.3.4.2, 5.4.4.2). A CEI deletes the
  continuations of its key as well (deleted by a CEI). The wait for a first occurrence (7.2) isn't
  counted for continuations: a content may legitimately appear at any time (after a CEI).

### 5.3 Announcements: FIG 0/19, 0/26

- **Entity:** FIG 0/19: the cluster; FIG 0/26: the OE cluster **and** the target SId (an alarm
  can be signalled for several other ensembles at once, each with its own target). Every field of
  a FIG is decoded.
- **Start:** the ASw flags of an entity become non-zero, or the **New flag** is set again while
  they are (a new announcement of the same type(s) right after the previous one, without an end).
- **End:** the ASw flags become all zero.
- **Change** of the ASw flags during an announcement is forbidden (TS 103 176 clause 7.2.5): it is
  reported as a finding (the note of the event) and judged as a new start.
- **Continuation** ("then at a rate of once per second for the duration of the announcement", EN
  300 401 clause 8.1.6.2): expected once the start burst is over, measured **from the last
  repetition of the start burst** (the interval between the burst and the first continuation is
  judged), up to the first repetition of the end burst (or of the next start), which closes the
  last interval. It isn't expected during the start burst nor between announcements (state "no
  announcement in progress"), and its history is kept from one announcement to the next, so a long
  interval stays in the "since start" verdict. An announcement in progress without its
  continuation is a fault however long it lasts: the continuation is never "no longer signalled"
  (7.3).
- The C/N and OE flags are reserved for these FIGs and not taken into account.

### 5.4 Multiplex reconfiguration

EN 300 401 clause 6.5: a reconfiguration is announced by FIG 0/0 with its change flags set to "11"
and the occurrence change, the lower part of the CIF count of the first CIF of the next
configuration - the earliest CIF ahead with that lower part, so 1 to 250 CIFs ahead (an occurrence
change equal to the lower part of the current CIF count is taken as 250 CIFs ahead, 6 s: the
current CIF is already under way). "01" and "10" (legacy, partial next configuration) are
recognized the same way, as receivers should (NOTE 2 of clause 6.4.1), but they make the
reconfiguration Not compliant: "Transmission systems shall only indicate either Change flags = 0 0
or 1 1". While it is announced, the MCI of the next configuration (FIG 0/1, 0/2, 0/3, 0/8, 0/13,
0/14 with C/N = 1) is collected.

At that first CIF, the entities of the current configuration missing from the next one are
**removed by the reconfiguration**: left out of the verdicts right away (as no longer signalled,
7.3), without being overdue first. With them, the SI and labels of the services, sub-channels and
components removed (FIG 0/5, 0/17, 0/18, 0/25, FIG 1 and FIG 2 labels). Not FIG 0/20, which
signals the removal itself (temporary signalling, 5.1), nor the databases (their changes are
signalled by CEI, 5.2). The removals are only told:

- if the next configuration was seen for at least 2 s (its MCI is sent at least every 192 ms
  during a reconfiguration) with no missing data (3.3) - and for FIG 0/8 and 0/13, sent once per
  second and still within the "one third" minimum every 3 s, for more than 3 s (3072 ms): seen for
  less, the removals they would tell are left to the usual rule, and the note of the event says so;
- for the FIGs, and their P/D variant (16-bit or 32-bit SIds, in separate FIGs), seen at all with
  C/N = 1: a FIG not sent for the next configuration tells nothing about it.

Otherwise the entities that disappear follow the usual rule (7.3). An entity removed and seen
again is judged again from its next interval; for an MCI entity seen again within 1 s of the
switch, the next configuration wasn't applied as announced (see below).

Each reconfiguration is an event (check "Multiplex reconfiguration", FIG 0/0, in the Events tab):
the CIF count of the switch (that of the announced CIF itself, even if the frame where the switch is
processed comes later, after lost frames), the services, sub-channels and components added and
removed (from the MCI of the next configuration), and in its note:

- how long in advance it was announced. It "should be signalled from six seconds in advance,
  although a shorter period is permissible": only less than 5 s is pointed out, as less than the
  recommended 6 s - not a fault;
- "already announced when the observation started" (the lead time then unknown);
- "the announced CIF changed", if the occurrence change did during the announcement;
- whether the next configuration was seen long enough to tell the removals.

Its verdict is OK, or Not compliant if:

- it comes less than 6 s (250 CIFs) after the previous one, from switch CIF to switch CIF: "a
  multiplex configuration shall remain stable for at least six seconds";
- it was announced with change flags "01" or "10" (see above);
- an MCI entity of the old configuration only is still signalled (C/N = 0) within 1 s of the
  switch: the next configuration wasn't applied at the announced CIF.

**Repetition of the next configuration:** "During the six second period of the reconfiguration, the
MCI that describes the next configuration (see clause 6.5) shall be signalled within two
consecutive 96ms periods (...) For the MCI signalled at the slower rate, that is FIG 0/8 and FIG
0/13 for data applications, both the current and the next configuration shall be signalled within
the one second repetition period" (EN 300 401 clause 6.1). While a reconfiguration is announced,
each MCI entity with C/N = 1 (FIG 0/1, 0/2, 0/3, 0/7, 0/14) is judged with a nominal interval of
192 ms, FIG 0/8 and 0/13 with 1 s (FIG 0/8 for all components, as for the current configuration,
9.2) - with the "one third" rule (7.2, 9.7). At the switch, or when the announcement is withdrawn, the
last interval of each ends; between reconfigurations they aren't expected (state "no
reconfiguration announced"), and the next announcement judges them again from their next interval.
The first interval of an announcement (from its start to the first next-configuration MCI) isn't
judged.

In an ensemble signalling FIG 0/7, its FIG 0/7 of the next configuration (C/N = 1), which
"alternately signals the Current and Next configurations in each transmission frame" during the
reconfiguration (TS 101 756 annex D.2.1), is collected while the reconfiguration is announced and
checked at the switch. The reconfiguration is Not compliant too if:

- no FIG 0/7 of the next configuration was seen (only when the next configuration was seen long
  enough, see above);
- its Count isn't one more than the Count of the current configuration (EN 300 401 clause 6.4.2,
  modulo 1024);
- its Services differs from the number of services of the next configuration's FIG 0/2 (when seen
  long enough).

It is judged 1 s after the switch. An announcement withdrawn before its CIF (change flags back to
"00") is an event too, not judged - unless announced with change flags "01" or "10": Not
compliant.


### 5.5 Positions, reconfiguration counter, completeness of the MCI

These requirements aren't repetition rates: each failure is a **finding**, an event Not compliant
- Degraded for a recommendation, 9.6 - (check of its own, Events tab). The same finding (check, entity, what) within 10 s of the previous
one continues its series: the event counts its occurrences ("N time(s) in" its span), or, for a
lasting condition, shows how long it lasted ("during"). Such a check that has been evaluated
without any finding is OK - it is listed as soon as it has something to evaluate.

| Check | FIG | Requirement |
|---|---|---|
| Position in the FIC | 0/0 | "The FIG 0/0 shall be the first FIG in the FIB", "the first FIB (of the three) associated with the first CIF (of the four) in the transmission frame" (EN 300 401 clause 6.4.1) |
| Position in the FIC | 0/7 | "The FIG 0/7 shall be transmitted in the same FIB as the FIG 0/0 and shall be the second FIG in the FIB" (clause 6.4.2) |
| Reconfiguration counter (Count) | 0/7 | "this modulo-1 024 binary counter increments by one for every multiplex reconfiguration" (clause 6.4.2) |
| MCI completeness, services | 0/7 | Services: "the total number of services in the configuration" - "A receiver can use the Services field to determine if the complete MCI has been received" (clause 6.4.2) |
| MCI completeness, components | 0/2 | every sub-channel (FIG 0/1) and packet mode component (FIG 0/3) a FIG 0/2 refers to is signalled (clauses 6.2.1, 6.3.1, 6.3.2) |
| MCI completeness, packet mode sub-channels | 0/14 | "Multiplexes shall signal FIG 0/14 for all sub-channels carrying packet mode service components" (clause 6.2.2); TS 101 756 annex D.2.1 |
| MCI completeness, FIG 0/8 | 0/8 | "FIG 0/8 shall be signalled for all secondary service components, and for all primary service components which carry data applications signalled with FIG 0/13 (including PAD)" (clause 6.3.5) |
| FIG 0/8 and 0/13 in the same CIF | 0/13 | "When the slower rate is used, the FIG 0/8 and FIG 0/13 for the same service component should be signalled in the FIBs corresponding to the same CIF" (clause 6.1) - Degraded (9.6) |
| Database entry within 10 s | 0/6, 0/21, 0/24 | see 5.2 - Degraded (9.6) |

- **Positions:** every FIG 0/0 and FIG 0/7 is checked, whatever its C/N flag (FIG 0/7 alternates
  current and next configuration at its position during a reconfiguration). The transmission frame
  of a FIG 0/0 is told by its own CIF count (modulo 4 = 0: the first CIF of the transmission frame),
  the FIB by its number in its frame, the FIG by its number in its FIB. The detail of the event
  gives where the FIG was found.
- **Count:** compared from one FIG 0/7 of the current configuration to the next: it has to be the
  previous Count plus the number of reconfigurations seen in between (5.4), modulo 1024 - unchanged
  without a reconfiguration, one more at each. After a finding, the new Count is the reference.
- **Completeness** is judged on the current configuration, once per transmission frame, from the
  entities still signalled (seen, not "no longer signalled", not removed by a reconfiguration,
  7.3):
  - the number of services of the last FIG 0/7 (of the last 1056 ms) against the services of FIG
    0/2 (16-bit and 32-bit SIds together);
  - for each service of FIG 0/2, each of its components: the sub-channel of a stream mode
    component (TMId 00, 01) has its FIG 0/1; a packet mode component (TMId 11) has its FIG 0/3, and
    the sub-channel FIG 0/3 gives for it has its FIG 0/1 and its FIG 0/14;
  - each secondary component of FIG 0/2 (P/S = 0) has a FIG 0/8 of the same service (P/D, SId)
    defining it: short form with its SubChId (stream mode), long form with its SCId (packet mode);
  - each FIG 0/13 (P/D, SId, SCIdS) has the FIG 0/8 of its component (same SId and SCIdS) - FIG 0/8
    being what links the SCIdS to the component, this covers the primary components carrying data
    applications, PAD included.

  A condition only becomes a finding once it has held for 1056 ms in a row (the MCI comes round
  within 288 ms even at a third of its rate). Nothing is judged in the first 1056 ms of the
  analysis, in the 1056 ms after a reconfiguration, or with missing data (3.3) in the last 1056 ms.
  An entity merely slow is judged by its own periodic check; completeness finds those never sent,
  or no longer.
- **FIG 0/8 and 0/13 in the same CIF:** at the end of each frame (the three FIBs of one CIF), each
  FIG 0/13 of the current configuration is checked against the FIG 0/8 of its component (same P/D,
  SId, SCIdS) in that frame - if the component has a FIG 0/8 still signalled, at the slower rate:
  its last interval longer than one transmission frame (a FIG 0/8 sent in every transmission frame
  isn't at the slower rate).

### 5.6 Coding: TS 101 756 annex D and EN 300 401 V2

TS 101 756 annex D (normative) lists the requirements an ensemble meets when coded according to EN
300 401 V2 (the one FIG 0/7 confirms, D.1). Those that can be told from the FIC are checked, each
failure a finding (5.5): Not compliant ("shall"), Degraded for the deprecated FIGs ("strongly
recommended NOT", 9.6). They are judged whether FIG 0/7 is signalled or not: the analysis judges
against EN 300 401 V2.2.1.

| Check | FIG | Requirement |
|---|---|---|
| Labels of the services and components | 1/x | "Service labels shall be signalled for all services and service component labels shall be signalled for all audio secondary service components (...) Service component labels shall NOT be signalled for primary service components" (D.2.2) |
| Coding | 1/x | "This field [Charset] shall be set to 0000"; "Not more than 8 of the bi [character flags] may be set to "1"" (EN 300 401 clause 5.2.2.2) |
| Coding | 0/6 | "IdLQ = 10 is not used; no dummy identifiers" (D.3.1.2) |
| Coding | 0/9 | "there shall be a single FIG 0/9 per ensemble" (D.3.1.3) |
| Coding | 0/10 | "The long form of date and time shall be used when FIG 0/10 is signalled" (D.3.1.4) |
| Coding | 0/17 | no language field nor complementary code; "only a single programme type per service, either static or dynamic (but not both)" (D.3.1.5) |
| Coding | 0/18 | at most 7 clusters; "the ASu bit 0 (alarm) shall not be set" (D.3.1.6) |
| Coding | 0/19 | "ClusterID = 0 is no longer permitted" (D.3.1.7); no Region (removed with V2) |
| Coding | 0/21 | "The Region Id and transmission modes II, III and IV have been removed and shall not be signalled. Frequencies for FM without RDS or AM shall not be signalled" (D.3.1.8): only the R&M codes 0000, 0110, 1000, 1110, and for a DAB ensemble the control fields 00000 to 00011 (EN 300 401 clause 8.1.8) |
| Deprecated FIGs | - | FIG 0/11, 0/12, 0/16, 0/22, 0/27, 0/28, 1/3, 2/3, 2/7: "It is strongly recommended NOT to signal these FIGs" (D.3.3) |

- **Labels** are judged with the completeness of the MCI (5.5), once per transmission frame: each
  service of FIG 0/2 still signalled has a label still signalled - FIG 1/1 or FIG 2/1 for a 16-bit
  SId, FIG 1/5 or FIG 2/5 for a 32-bit one; each audio secondary component (TMId 00, P/S = 0) has
  its component label (FIG 1/4 or FIG 2/4), its SCIdS found through the FIG 0/8 defining it (a
  component without FIG 0/8 is already a finding, 5.5). A missing label is a finding once missing
  for 3072 ms in a row (labels: once per second, one third of it at least). A FIG 1/4 or FIG 2/4
  with SCIdS 0 (the primary component) is a finding as soon as it is seen. The labels of data
  secondary components are only required for those "that require human selection", which can't be
  told: not checked.
- **Single FIG 0/9:** two different FIG 0/9 alternating - a content, another one, the first one
  again within 10 s - are more than one; a change of content alone (e.g. a new LTO) isn't.
- **FIG 0/10:** no FIG 0/10 in the long form (UTC flag set) for more than 3072 ms while FIG 0/10 is
  signalled: "Short form only" (held 1056 ms more, 5.5). The short form in addition is allowed.
- **Single PTy:** the S/D flag of a service's FIG 0/17 going back and forth within 10 s is both a
  static and a dynamic PTy; a change from one to the other alone isn't.
- The other ones are checked on each FIG, as it comes.

## 6. Bursts

| Burst | FIG | Nominal | Window |
|---|---|---|---|
| CEI | 0/6, 0/21, 0/24 | once per second | 5 s |
| Start of announcement | 0/19, 0/26 | 10 times per second | 5 s |
| End of announcement | 0/19, 0/26 | 10 times per second | 2 s |

A burst is an **event**, judged when its window is over:

- **Repetitions:** at least the nominal number over the window (e.g. 50 for a start of
  announcement), with the "one third" rule for DEGRADED (half a repetition of rounding). Only the
  repetitions within the window count: the burst is closed as soon as its last transmission frame
  is over, before the next one is analysed. A repetition after it belongs, for a CEI, to the
  repetitions after the window (below), for a start of announcement, to its continuation (5.3).
- **Intervals:** the longest interval between two repetitions, **including the silence from the
  last repetition to the end of the window** (to now while the window is open), so that a burst
  that stops early doesn't score better than one that slows down. The end of the window is its
  last transmission frame (5 s after the first repetition: 52 transmission frames, 4992 ms), so the
  silence is a whole number of transmission frames too. Same thresholds as the periodic checks. The
  longest interval shown for an event includes that silence.
- **Short windows:** the window ends earlier when the burst legitimately ends: a start of
  announcement when the announcement ends (a 1 s announcement is judged on 1 s) or when a new one
  starts on the same entity (New flag, change of the ASw flags), an end of announcement when the
  next announcement starts on the same entity. The expected repetitions scale with the actual
  window, and the note of the event says so.
- **CEI lasting longer than required:** repetitions after the window belong to the same event as
  long as they follow each other within 3 nominal intervals (3072 ms); only a pause longer than
  that starts a new event. They are not judged (sending more than required is not penalised) and
  are mentioned in the note of the event.
- **Already running:** signalling already in progress when the analysis starts cannot be judged
  as a burst ("already in progress when the observation started", verdict —):
  - a CEI first seen within its first nominal interval of the analysis (1056 ms) may have started
    before;
  - an announcement first seen within the first interval of its continuation (once per second, up
    to 3072 ms) may be one already running: an ongoing announcement is seen by then. Seen later,
    it is a new one, and judged. The New flag can't tell: some multiplexers keep it set for the
    whole announcement, its end included, so an announcement already running would look new. The
    price: a new announcement starting in the first 3 seconds of the analysis isn't judged.
- **Missing data** inside the window: "not judged (data missing)" (3.3).

The last 100 events of each check are kept, so that a flood on one check doesn't evict the
others'.


## 7. Verdicts

### 7.1 Levels

Each entity, check, FIG and event gets a verdict, shown with a symbol as well as a colour:

| Verdict | Symbol | Meaning |
|---|---|---|
| OK | ✓ | at the nominal rate |
| Degraded | ~ | slower than nominal, but not below one third of it (the minimum allowed) |
| Not compliant | ✗ | below one third of the nominal rate |
| Observing | … | not enough data yet (one occurrence, not overdue) |
| — | | nothing to judge (no requirement, not measurable, already in progress, not judged because of missing data, no longer signalled for "last 60 s", signalled again) |

A check takes the worst verdict of its entities still signalled (7.3), or of its events; a FIG takes
the worst of its checks - FIG 1/n and 2/n, which share the label checks, that of their own entities.

### 7.2 Periodic thresholds

An entity's interval is the number of transmission frames between two occurrences, times 96 ms
(3.2). With the nominal interval `N`:

| | Limit |
|---|---|
| OK | interval ≤ `N` rounded up to whole transmission frames |
| Degraded | interval ≤ `3 × N` rounded up to whole transmission frames |
| Not compliant | beyond |

FIG 0/0 and FIG 0/7 are judged strictly (9.5): beyond their nominal interval, they are Not
compliant directly.

| Nominal | OK up to | Degraded up to |
|---|---|---|
| 96 ms | 96 ms: present in every transmission frame | 288 ms: at most 2 transmission frames without it (FIG 0/0, FIG 0/7: none) |
| 1 s | 1056 ms (11 transmission frames) | 3072 ms (32 transmission frames) |
| 10 s | 10.08 s (105 transmission frames) | 30.048 s (313 transmission frames) |
| 2 min | 120 s (1250 transmission frames) | 360 s (3750 transmission frames) |

- The **current interval** (since the last occurrence) counts as soon as it exceeds a limit: a FIG
  that stops being sent is caught without waiting for its next occurrence.
- **Wait for the first occurrence** (checks of 10 s and 2 min, except the database continuations,
  5.2): the time from the start of the analysis to an entity's first occurrence counts as an
  interval, since the entity was missing at least that long, **but only if it is within the
  degraded limit** and **no reconfiguration came first** (5.4: it may have added the entity). An entity first seen later is considered new (e.g. a
  linkage set added by a reconfiguration) and judged from its next interval on.
- **Reconfiguration:** EN 300 401 clause 6.1 lets the complete current configuration be
  signalled only once over two 96 ms periods while the next configuration is being signalled. While
  MCI with C/N = 1 is seen (FIG 0/1, 0/2, 0/3, 0/4, 0/7, 0/8, 0/13 or 0/14 with C/N = 1, since the
  previous occurrence of the entity), an MCI interval of 2 transmission frames is OK. The interval
  itself is shown as measured (192 ms); only the verdict takes the allowance into account. It
  applies to FIG 0/7 too, strict as it is: its current and next configuration alternate "in each
  transmission frame" (TS 101 756 annex D.2.1). Not for FIG 0/0: it has no next configuration to
  alternate with, and its position "is maintained" during a reconfiguration.
- The limits of the bursts (6) are rounded the same way: "10 times per second" is OK up to 192 ms
  (2 transmission frames: a FIG sent exactly every 100 ms is now and then 2 transmission frames
  apart), Degraded up to 384 ms; the number of repetitions still has to reach the nominal one (50
  over 5 s).

### 7.3 Entities no longer signalled

An entity not seen for **10 times its nominal interval, and at least 10 seconds**, is marked **no
longer signalled**: 10 s for MCI and SI (10.08 s, in whole transmission frames), 100 s for the
activation state of FIG 0/6, 20 min for the databases. The 10 s minimum is for MCI: with 10 times
96 ms (960 ms) alone, a FIG sent about once per second instead of every 96 ms - far too slow, not
gone - would turn "no longer signalled" between its occurrences, and could even escape the verdict
altogether.

- it is shown as such, with the time it was last seen, and its statistics are kept;
- it no longer counts in its check's verdicts (nor in its worst interval; for FIG 0/2, nor in the
  services counted), and its pending interval is discarded; its own "since start" verdict still
  shows its intervals before it disappeared;
- if it comes back, it is judged again from its next interval (the absence isn't an interval), and
  an event "Signalled again after X" is listed in the Events tab.

Between 3 nominal intervals and that limit it is overdue, hence Not compliant, like any entity - as
long as it is: once no longer signalled, the verdicts no longer take it into account. An entity
removed by an announced reconfiguration (5.4), or a database key deleted by a CEI (5.2), is left
out right away instead. An announcement continuation is never no longer signalled while its
announcement is in progress (5.3). The time since the
last occurrence is measured as in 3.3: an absence that might be due to missing data doesn't make an
entity no longer signalled.

### 7.4 Since start and last 60 s

Every verdict of an entity, a check or a FIG is given twice (an event is judged once, at the end of
its window):

- **Since start:** the worst seen since the start of the analysis. A single long interval keeps
  it Degraded or Not compliant until `Reset`: this is the audit view.
- **Last 60 s:** from the intervals ended in the last 60 seconds and the current one. It shows
  the present state, e.g. once a temporary problem is over.

For the checks of 10 s and 2 min, a 60 s window holds few intervals: the "last 60 s" verdict is
then based on the current interval and the last ended one. For a burst check, "last 60 s" covers
the events still open or whose window ended in the last 60 seconds. An entity no longer signalled
has no "last 60 s" verdict.


## 8. The window

The first time it is opened, the window takes the size of the main window and is centred on it (so
that the tables, the entities with their two verdicts and their state next to the histogram, have
as much room as the main window); afterwards it keeps the size and position it is given.

- **Summary:** observation time and counters (section 4), and underneath the FIC capacity note (what
  TS 103 176 clause 4 expects of the repetition rates for the number of service components). Next
  to `Reset`, the ⓘ button lists the standards followed (section 1) with their versions, the
  reading of the repetition rates (9.4) and the meaning of the verdicts in the Repetition and
  Conformity tabs (7.1, 9.6).
- **FIGs** (the first tab, the overview): every FIG seen, whatever its content: count, rate, bytes,
  longest interval, verdicts of its checks, repetition and conformity alike (since start, last 60
  s); FIG 1/n and 2/n rows show the verdicts of their own entities only (e.g. FIG 1/1 those of the
  service labels). The checks covering several FIGs ("MCI next", "Deprecated FIGs") have no row
  here (9.8).
- **Repetition (ETSI):** the repetition checks - periodic (5.1 to 5.4) and bursts (6) - one row per
  check that has seen something: FIG, usage, requirement, what was measured (with the number of
  entities no longer signalled), worst interval, verdicts since start and over the last 60 s.
  Selecting a check shows:
  - for a periodic check, its entities: repetitions, minimum/average/maximum interval, time since
    the last occurrence, number of intervals not measurable (3.3; the current one included),
    verdicts since start and over the last 60 s, state ("no start of database", "no longer
    signalled, last seen hh:mm:ss", "removed by the reconfiguration, last seen hh:mm:ss", "deleted
    by a CEI, last seen hh:mm:ss", "no announcement in progress");
  - for a burst check, its events (laid out as in the Events tab);
  - the distribution (histogram) of the intervals, for the check or the selected entity/event, in
    classes relative to the nominal interval: ≤ 1×, ≤ 1.5×, ≤ 2×, ≤ 3× (the minimum allowed), ≤ 5×,
    ≤ 10×, beyond, each limit rounded up to whole transmission frames as for the verdicts (so for
    96 ms, the 1.5× and 2× classes share the same limit, 192 ms, and the 2× class stays empty). The
    current interval is not counted.
- **Conformity (ETSI):** the checks of rules that aren't repetition rates - the multiplex
  reconfiguration (5.4), positions, Count and completeness of the MCI (5.5), coding (5.6) - one row
  per check evaluated: FIG, usage, requirement, number of events, verdicts since start and over the
  last 60 s. A check listed without any event is met (OK). Selecting a check shows its events (laid
  out as in the Events tab): each finding, a series of the same one within 10 s with its
  occurrences or how long it lasted, or each reconfiguration.
- **Events:** every burst, most recent first, every entity signalled again (7.3), every
  reconfiguration (5.4) and every finding (5.5: its occurrences, or how long it lasted, in the third
  column). Each event on two lines, in four columns: time and FIG; the event, and its
  entity with the requirement; the repetitions over the span and the longest interval (empty for a
  reconfiguration); the verdict. Its note, if any, on a line of its own underneath, over the whole
  width. One background per event, alternating from one event to the next. A burst requirement's
  own events (Repetition tab) are shown the same way, without the requirement.
- **Anomalies:** the series of anomalies of section 4.1, most recent first, one per row: time,
  observation time, kind, count, time of the last one (when later than the first), detail (in full
  as a tooltip).

The columns widen to fit their content. Intervals are shown in ms up to 10 s (e.g. 1056 ms, a limit
in whole transmission frames, rather than a rounded "1.1 s"), in seconds up to 1 minute, then in
minutes. Times shown are local times when processed (for a file: when replayed, not when recorded).


## 9. Interpretations and choices

### 9.1 One third of the nominal rate

TS 103 176 clause 4 allows the rates to fall to one third of nominal when the FIC is loaded. It is
applied to every requirement, including those EN 300 401 phrases as a floor ("not less frequently
than once per second" for FIG 0/8 of data components and FIG 0/13; "at least every 2 minutes" for
the databases). With a strict reading, anything beyond the nominal interval of those would be Not
compliant instead of Degraded. The lenient reading is kept, and stated in the window (ⓘ button).

### 9.2 FIG 0/8

TS 103 176 clause 4 asks for FIG 0/8 every 96 ms, except for data service components (1 s), but the
compliant example of its annex F signals FIG 0/8 for every component at 1 s. Annex F is followed: 1
s for all components. Programme and data service components are told apart by the P/D flag of the
FIG (16-bit or 32-bit SId), not by the type of the component.

### 9.3 Every 96 ms

EN 300 401 clause 6.1: "The complete MCI for one configuration shall normally be signalled in a 96ms
period". MCI is therefore judged per 96 ms transmission frame (7.2): an MCI entity must be present in
every transmission frame, whatever its position among the 12 FIBs.

### 9.4 Repetition rate, interval and period

The standards define neither "repetition rate", "interval" nor "period", and use two kinds of
requirements:

- **periods**: a whole set within a time window - "the complete MCI for one configuration (...) in a
  96ms period", next and current configuration "within two consecutive 96ms periods", "complete
  database in two minutes", "once per second for a period of five seconds" (CEI);
- **rates**: "once per second", "10 times per second", "once per 10 seconds".

The analysis always measures the **interval** between two occurrences of each entity, and reads a
rate as the longest interval allowed (rounded up to whole transmission frames). For a period, this
is equivalent: every entity of a set within at most k transmission frames of each other is the
whole set in any window of k transmission frames (sliding). Other readings were rejected:

- "at least once in each 1 s period", periods aligned on a fixed time: nothing to align them on is
  defined, and it would allow almost 2 s between two occurrences (almost 6 s at one third);
- an average rate: it bounds no acquisition time.

TR 101 496-2 ("at regular intervals (i.e. at the recommended data repetition rates)") and TS 103 176
("at least every 1 s") support the interval reading. Its limits: a set is only checked through the
entities seen - an entity never sent is invisible (section 10), and the bursts, periods tied to an
event, are judged as events (section 6).

### 9.5 FIG 0/0 and FIG 0/7, strictly

EN 300 401 clause 6.4.1: "In any 96 ms period, the FIG 0/0 shall be transmitted in a fixed time
position" - no "normally", no exception; clause 6.4.2: "The FIG 0/7 shall be transmitted in the
same FIB as the FIG 0/0"; TS 101 756 annex D.2.1: "the FIC is formed with the FIG 0/0 at the
beginning of FIB 0 of the transmission frame (...) The FIG 0/7 shall follow. When there is a
reconfiguration, these positions are maintained, but the FIG 0/7 alternately signals the Current
and Next configurations in each transmission frame. These rules apply even when repetition rates
are lowered due to a larger number of service components". FIG 0/0 and FIG 0/7 are therefore
judged without the "one third" tolerance of TS 103 176 clause 4: a transmission frame without
them is Not compliant - during a reconfiguration, for FIG 0/7, two transmission frames without the
current configuration's (its alternation with the next one, 7.2). Their position is checked too
(5.5).


### 9.6 "Should": Degraded

A finding on a recommendation ("should": the database entry within 10 s, FIG 0/8 and 0/13 in the
same CIF; "strongly recommended NOT": the deprecated FIGs, 5.6) is Degraded, not Not compliant - the requirement isn't met, but it isn't mandatory. The
lead time of a reconfiguration is the exception: "although a shorter period is permissible" makes
a shorter one allowed, only pointed out in the note of the event (5.4).

### 9.7 Next configuration: the "one third" rule kept

EN 300 401 clause 6.1 words the next configuration without "normally": "the MCI that describes the
next configuration (see clause 6.5) shall be signalled within two consecutive 96ms periods"; TS
103 176 clause 4 has "normally signalled in 192 ms", and its "one third" minimum applies to "the
nominal rates defined in ETSI EN 300 401". As for the current configuration (9.1), the lenient
reading is kept: the MCI of the next configuration is OK up to 192 ms, Degraded up to 576 ms, Not
compliant beyond; its FIG 0/8 and 0/13, OK up to 1 s, Degraded up to 3 s (5.4). Only FIG 0/0 and
FIG 0/7 are judged strictly (9.5), their positions being required "even when repetition rates are
lowered".

### 9.8 "MCI next" in the FIG column

The two checks of the next configuration (5.4) each cover several FIGs (FIG 0/1, 0/2, 0/3, 0/7,
0/14; FIG 0/8 and 0/13): their FIG column reads "MCI next", and their entities name their FIG (e.g.
"FIG 0/1 SubChId 3"). Their verdicts aren't carried over to the rows of the FIGs tab, which give
the verdicts of the current configuration's checks.

## 10. Not covered

- **Conditional access, left out on purpose:** FIG 0/4 (MCI) and FIG type 6 are listed in the FIGs
  tab without a requirement; the CA fields of the other FIGs (CA flag, CAId, CAOrg) are skipped, not
  judged. FIG types 3, 4, 5 and 7 (reserved) are listed without a requirement.
- The completeness of a database entry: which continuations a key should have can't be told (TS
  103 176: "The receiver will never know that the database is complete") - each one seen is judged
  on its recurrence (5.2).
- Labels and FIGs of other ensembles (FIG 1 with its bit b3 set, which was the OE flag in EN 300
  401 V1).
- From TS 101 756 annex D, what can't be told from the FIC: the Alarm flag of FIG 0/0 "shall only
  be active if alarm announcement signalling (...) is supported by the multiplexer (...) and alarm
  announcements are operationally supported" (D.2.1); "Ensembles that use reconfiguration shall
  signal FIG 0/20 for all part-time services and service components" (D.2.2, which services are
  part-time); the labels of data secondary components "that require human selection" (D.2.2); the
  dynamic label (D.3.2, carried in the PAD, not in the FIC).
- The completeness of FIG 0/13: "FIG 0/13 (User application information) shall be signalled for all
  user applications with a user application type defined in table 16" (TS 101 756 annex D.2.1),
  but which user applications a component carries (e.g. a slideshow in the PAD) can't be told from
  the FIC - nor, for a data component, whether its application is a registered one.
- FIG 0/15 (emergency warning system, EN 300 401 V2.2.1 clause 8.1.7, TS 104 089): only "all
  information once per second" is checked (5.1), for the EWS signalling as a whole. The rules of
  its phases (Trigger for at least 5 s, End once per transmission frame for 2 s, Pre-trigger once
  per second for 3 s, FIG 0/15 at the minute's edge, alert groups, P/D flag following the seconds)
  are not.
