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

#ifndef ODR_DABMUX_DETECTOR_H_
#define ODR_DABMUX_DETECTOR_H_

#include <stddef.h>
#include <set>
#include <string>
#include <utility>
#include <vector>


// --- ODRDabMuxDetector -----------------------------------------------------------------
// whether the multiplexer is ODR-DabMux, and its name, version and build date
class ODRDabMuxDetector {
private:
	std::vector<std::pair<int, size_t>> cycle;
	std::set<int> cycle_subchids;
	size_t cycle_size;

	std::vector<bool> bits;
	std::string text;

	void CloseCycle();
	void Decode();
public:
	ODRDabMuxDetector() {Reset();}

	// a new source
	void Reset();
	// the sub-channels of one FIG 0/1 (SubChId, start address) - true if the text was found or
	// changed (see GetText)
	bool ProcessFIG0_1(const std::vector<std::pair<int, size_t>>& subchannels);
	// a FIB lost (CRC error)
	void FIBLost();

	// empty if none found (yet)
	const std::string& GetText() const {return text;}
};

#endif /* ODR_DABMUX_DETECTOR_H_ */
