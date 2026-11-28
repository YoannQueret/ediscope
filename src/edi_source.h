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

#ifndef EDI_SOURCE_H_
#define EDI_SOURCE_H_

#include "ensemble_source.h"


// the AF packet's payload length (LEN field), as an unsigned 32-bit value
inline uint32_t AFPacketLen(const uint8_t *af_packet) {
	return (uint32_t) af_packet[2] << 24 | (uint32_t) af_packet[3] << 16 | (uint32_t) af_packet[4] << 8 | af_packet[5];
}

// an AF packet's payload length beyond this is taken for garbage (e.g. a false "AF" sync) - a real
// one (ETI content, TAG items) is a few KiB at most
static const uint32_t AF_PACKET_MAX_LEN = 256 * 1024;

// whether size bytes hold exactly one AF packet: "AF" sync, a plausible LEN, and the header + LEN +
// CRC filling those bytes exactly - every source hands only such packets over, so the player can
// rely on LEN
inline bool IsCompleteAFPacket(const uint8_t *data, size_t size) {
	if(size < 12 || data[0] != 'A' || data[1] != 'F')
		return false;
	uint32_t len = AFPacketLen(data);
	return len >= 8 && len <= AF_PACKET_MAX_LEN && 10 + (size_t) len + 2 == size;
}


// --- EDISource -----------------------------------------------------------------
class EDISource : public EnsembleSource {
private:
	std::string layer;

	bool CheckFrameCompleted(const SYNC_MAGIC& matched_sync_magic);
	void ProcessCompletedFrame(const SYNC_MAGIC& matched_sync_magic);
public:
	EDISource(std::string filename, EnsembleSourceObserver *observer) : EnsembleSource(filename, observer, "EDI", 8) {
		AddSyncMagic(0, {'A', 'F'}, "AF");
		AddSyncMagic(0, {'f', 'i', 'o', '_'}, "File IO");
	}
	~EDISource() {}
};

#endif /* EDI_SOURCE_H_ */
