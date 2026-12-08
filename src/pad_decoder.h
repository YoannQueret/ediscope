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

#ifndef PAD_DECODER_H_
#define PAD_DECODER_H_

#include <stdint.h>
#include <string.h>
#include <atomic>
#include <list>
#include <map>
#include <string>
#include <vector>

#include "mot_manager.h"
#include "tools.h"



// --- DL_SEG -----------------------------------------------------------------
struct DL_SEG {
	uint8_t prefix[2];
	std::vector<uint8_t> chars;

	bool Toggle() const {return prefix[0] & 0x80;}
	bool First() const {return prefix[0] & 0x40;}
	bool Last() const {return prefix[0] & 0x20;}

	bool DLPlusLink() const {return prefix[1] & 0x80;}

	int SegNum() const {return First() ? 0 : ((prefix[1] & 0x70) >> 4);}
};


// --- DataGroup -----------------------------------------------------------------
class DataGroup {
protected:
	std::vector<uint8_t> dg_raw;
	size_t dg_size;
	size_t dg_size_needed;

	virtual size_t GetInitialNeededSize() {return 0;}
	virtual bool DecodeDataGroup() = 0;
	bool EnsureDataGroupSize(size_t desired_dg_size);
	bool CheckCRC(size_t len);
	void Reset();
public:
	DataGroup(size_t dg_size_max);
	virtual ~DataGroup() {}

	bool ProcessDataSubfield(bool start, const uint8_t *data, size_t len);
};


// --- DGLIDecoder -----------------------------------------------------------------
class DGLIDecoder : public DataGroup {
private:
	size_t dgli_len;

	size_t GetInitialNeededSize() {return 2 + CalcCRC::CRCLen;}	// DG len + CRC
	bool DecodeDataGroup();
public:
	DGLIDecoder() : DataGroup(2 + CalcCRC::CRCLen) {Reset();}

	void Reset();

	size_t GetDGLILen();
};


typedef std::map<int,DL_SEG> dl_segs_t;

// --- DL_SEG_REASSEMBLER -----------------------------------------------------------------
struct DL_SEG_REASSEMBLER {
	dl_segs_t dl_segs;
	std::vector<uint8_t> label_raw;

	bool AddSegment(DL_SEG &dl_seg);
	bool CheckForCompleteLabel();
	void Reset();

	bool GetToggle(bool& result);
	bool GetDLPlusLink(bool& result);
};


// --- DL_PLUS_OBJECT -----------------------------------------------------------------
struct DL_PLUS_OBJECT {
	int content_type;
	std::string text;

	DL_PLUS_OBJECT() : content_type(0) {}    // = DUMMY
	DL_PLUS_OBJECT(int content_type, std::string text) :
        content_type(content_type),
        text(text)
    {}
};

typedef std::vector<DL_PLUS_OBJECT> dl_plus_objects_t;

// --- DL_STATE -----------------------------------------------------------------
struct DL_STATE {
	std::vector<uint8_t> raw;
	int charset;

	bool dl_plus_it;
	bool dl_plus_ir;
	dl_plus_objects_t dl_plus_objects;

	DL_STATE() {Reset();}
	void Reset() {
		raw.clear();
		charset = -1;

		dl_plus_it = false;
		dl_plus_ir = false;
		dl_plus_objects.clear();
	}
};


// --- DynamicLabelDecoder -----------------------------------------------------------------
class DynamicLabelDecoder : public DataGroup {
private:
	DL_SEG_REASSEMBLER dl_sr;
	DL_SEG_REASSEMBLER dl_plus_sr;
	DL_STATE label;

	size_t GetInitialNeededSize() {return 2 + CalcCRC::CRCLen;}	// at least prefix + CRC
	bool DecodeDataGroup();
	void AppendDLPlus();

	static const char* dl_plus_content_types[];
public:
	DynamicLabelDecoder() : DataGroup(2 + 16 + CalcCRC::CRCLen) {Reset();}

	void Reset();

	DL_STATE GetLabel() {return label;}

	static std::string ConvertDLPlusContentTypeToString(const int value);
};


// --- MOTDecoder -----------------------------------------------------------------
class MOTDecoder : public DataGroup {
private:
	size_t mot_len;

	size_t GetInitialNeededSize() {return mot_len;}	// MOT len + CRC (or zero!)
	bool DecodeDataGroup();
public:
	MOTDecoder() : DataGroup(16384) {Reset();}	// = 2^14

	void Reset();

	void SetLen(size_t mot_len) {this->mot_len = mot_len;}

	std::vector<uint8_t> GetMOTDataGroup();
};


// --- XPAD_CI -----------------------------------------------------------------
struct XPAD_CI {
	size_t len;
	int type;

	static const size_t lens[];

	XPAD_CI() {Reset();}
	XPAD_CI(uint8_t ci_raw) {
		len = lens[ci_raw >> 5];
		type = ci_raw & 0x1F;
	}
	XPAD_CI(size_t len, int type) : len(len), type(type) {}

	void Reset() {
		len = 0;
		type = -1;
	}
};

typedef std::list<XPAD_CI> xpad_cis_t;


// --- PAD_ISSUES -----------------------------------------------------------------
// the conformance faults of PAD fields: counted per field - summed, the details are the latest's
struct PAD_ISSUES {
	// X-PAD without contents indicator list, though not as long as the previous field's X-PAD
	// (ETSI EN 300 401, clause 7.4.2.1) - e.g. continuing a data group after an AU without PAD
	size_t ci_omitted = 0;
	int ci_omitted_len = -1;		// the X-PAD length, -1: unknown (MP2)
	int ci_omitted_prev_len = -1;	// the previous field's

	// DAB+: X-PAD length from the contents indicators other than the data stream element's (ETSI
	// TS 102 563, clause 5.4.3) - the X-PAD is discarded
	size_t length_mismatch = 0;
	size_t announced_len = 0;
	size_t available_len = 0;

	bool Any() const {return ci_omitted || length_mismatch;}
	void Add(const PAD_ISSUES& i) {
		if(i.ci_omitted) {
			ci_omitted += i.ci_omitted;
			ci_omitted_len = i.ci_omitted_len;
			ci_omitted_prev_len = i.ci_omitted_prev_len;
		}
		if(i.length_mismatch) {
			length_mismatch += i.length_mismatch;
			announced_len = i.announced_len;
			available_len = i.available_len;
		}
	}
};


// --- PAD_USAGE -----------------------------------------------------------------
// the bytes of a PAD field (of one MP2 frame / DAB+ AU), by what they carry
struct PAD_USAGE {
	enum Class {NONE, DLS, MOT, OTHER};

	// the whole PAD field, F-PAD included: taken from the audio. DAB+: as long as the AU has it;
	// MP2: as long as announced (the capacity an encoder reserves can't be told apart from audio)
	size_t total = 0;
	size_t dls = 0;		// Dynamic Label (DL Plus included) data subfields
	size_t mot = 0;		// MOT (slideshow) data subfields, data group length indicators included
	size_t other = 0;	// F-PAD, contents indicators, other applications' data subfields
	// what remains up to total is padding

	PAD_ISSUES issues;

	void Add(Class c, size_t len) {
		switch(c) {
		case DLS:	dls += len;		break;
		case MOT:	mot += len;		break;
		case OTHER:	other += len;	break;
		case NONE:					break;
		}
	}
	void Add(const PAD_USAGE& u) {
		total += u.total;
		dls += u.dls;
		mot += u.mot;
		other += u.other;
		issues.Add(u.issues);
	}
};


// --- PADDecoderObserver -----------------------------------------------------------------
class PADDecoderObserver {
public:
	virtual ~PADDecoderObserver() {}

	virtual void PADChangeDynamicLabel(const DL_STATE& /*dl*/) {}
	virtual void PADChangeSlide(const MOT_FILE& /*slide*/) {}
	virtual void PADFileProgress(const double /*fraction*/) {}

	virtual void PADLengthError(size_t /*announced_xpad_len*/, size_t /*xpad_len*/) {}
};


// --- PADDecoder -----------------------------------------------------------------
class PADDecoder : public MOTManagerObserver {
private:
	PADDecoderObserver *observer;
	bool loose;
	std::atomic<int> mot_app_type;

	uint8_t xpad[196];	// longest possible X-PAD
	XPAD_CI last_xpad_ci;

	// the usage of the last PAD field processed - and what the last data subfield carries, as a
	// subfield continued in the next field (without contents indicator) is counted as the same
	PAD_USAGE usage;
	PAD_USAGE::Class usage_last_class;
	size_t usage_last_len;
	PAD_USAGE::Class UsageClass(int xpad_app_type) const;
	void CountUsage(const uint8_t *xpad_data, size_t xpad_len, bool exact_xpad_len, bool xpad_present, bool ci_flag,
			const xpad_cis_t& xpad_cis, size_t xpad_cis_len);

	// the X-PAD length of the previous field: XPAD_LEN_UNKNOWN (none yet, or fields lost since),
	// XPAD_LEN_PRESENT (MP2: an X-PAD, its length not announced)
	static const int XPAD_LEN_UNKNOWN = -1;
	static const int XPAD_LEN_PRESENT = -2;
	int prev_xpad_len;
	void CheckConformance(int prev_len, size_t xpad_len, bool exact_xpad_len, int xpad_ind, bool ci_flag,
			const xpad_cis_t& xpad_cis, size_t xpad_cis_len);

	DynamicLabelDecoder dl_decoder;
	DGLIDecoder dgli_decoder;
	MOTDecoder mot_decoder;
	MOTManager *mot_manager;

	void MOTFileCompleted(const MOT_FILE& file);
	void MOTFileProgress(const double fraction) {observer->PADFileProgress(fraction);}
public:
	PADDecoder(PADDecoderObserver *observer, bool loose);
	~PADDecoder();

	void SetMOTAppType(int mot_app_type) {this-> mot_app_type = mot_app_type;}
	void Process(const uint8_t *xpad_data, size_t xpad_len, bool exact_xpad_len, const uint8_t* fpad_data);
	void Reset();
	// fields lost (e.g. an AU with a CRC error): the next X-PAD can't be checked against the one before
	void ForgetPrevious() {prev_xpad_len = XPAD_LEN_UNKNOWN;}
	// the usage of the PAD field last processed (counted whether or not its content is decoded), and
	// its conformance faults - whether or not the decoding is loose
	const PAD_USAGE& LastUsage() const {return usage;}
};

#endif /* PAD_DECODER_H_ */
