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

#include "odr_dabmux_detector.h"


static const size_t BITS_KEPT = 4096;
static const size_t SYNC_DATA_BITS = 8;


// --- ODRDabMuxDetector -----------------------------------------------------------------
void ODRDabMuxDetector::Reset() {
	cycle.clear();
	cycle_subchids.clear();
	cycle_size = 0;
	bits.clear();
	text.clear();
}

void ODRDabMuxDetector::FIBLost() {
	cycle.clear();
	cycle_subchids.clear();
	bits.clear();
}

bool ODRDabMuxDetector::ProcessFIG0_1(const std::vector<std::pair<int, size_t>>& subchannels) {
	if(subchannels.empty())
		return false;
	const std::string text_before = text;

	if(!cycle.empty() && cycle_subchids.count(subchannels.front().first))
		CloseCycle();

	for(const std::pair<int, size_t>& subchannel : subchannels) {
		if(!cycle_subchids.insert(subchannel.first).second) {
			cycle.clear();
			cycle_subchids.clear();
			bits.clear();
			break;
		}
		cycle.push_back(subchannel);
	}
	return text != text_before;
}

void ODRDabMuxDetector::CloseCycle() {
	const size_t n = cycle.size();
	std::vector<std::pair<int, size_t>> closed;
	closed.swap(cycle);
	cycle_subchids.clear();

	if(n > cycle_size) {
		cycle_size = n;
		bits.clear();
	}
	if(n < cycle_size || n < 2) {
		bits.clear();
		return;
	}

	bool ascending = true, descending = true;
	for(size_t i = 1; i < n; i++) {
		if(closed[i].second <= closed[i - 1].second)
			ascending = false;
		if(closed[i].second >= closed[i - 1].second)
			descending = false;
	}
	if(!ascending && !descending) {
		bits.clear();
		return;
	}

	bits.push_back(ascending);
	if(bits.size() > BITS_KEPT)
		bits.erase(bits.begin(), bits.begin() + (bits.size() - BITS_KEPT));
	Decode();
}

void ODRDabMuxDetector::Decode() {
	int phase = -1;
	for(int p = 0; p < 2; p++) {
		bool ones = true;
		for(size_t i = p + 1; i < bits.size() && ones; i += 2)
			ones = bits[i];
		if(ones) {
			if(phase != -1)
				return;
			phase = p;
		}
	}
	if(phase == -1)
		return;

	std::vector<bool> data;
	for(size_t i = phase; i + 1 < bits.size(); i += 2)
		data.push_back(bits[i]);

	struct RUN {
		size_t start;
		size_t len;
	};
	std::vector<RUN> runs;
	for(size_t i = 0; i < data.size();) {
		if(data[i]) {
			i++;
			continue;
		}
		size_t start = i;
		while(i < data.size() && !data[i])
			i++;
		if(start > 0 && i < data.size() && i - start >= SYNC_DATA_BITS)
			runs.push_back({start, i - start});
	}

	for(size_t r = runs.size(); r >= 2; r--) {
		const RUN& first = runs[r - 2];
		const RUN& next = runs[r - 1];
		size_t period = next.start - first.start;
		if(first.len != next.len || period % 8 || period / 8 < 2)
			continue;

		std::string found;
		int candidates = 0;
		for(size_t zero_byte = first.start; zero_byte + SYNC_DATA_BITS <= first.start + first.len; zero_byte++) {
			std::string candidate;
			bool printable = true;
			for(size_t c = 0; c < period / 8 - 1 && printable; c++) {
				int value = 0;
				for(size_t b = 0; b < 8; b++)
					value = value << 1 | (data[zero_byte + SYNC_DATA_BITS + c * 8 + b] ? 1 : 0);
				printable = value >= 0x20 && value <= 0x7E;
				candidate += (char) value;
			}
			if(printable) {
				found = candidate;
				candidates++;
			}
		}
		if(candidates == 1)
			text = found;
		return;
	}
}
