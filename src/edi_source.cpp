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

#include "edi_source.h"

#include <algorithm>


// --- EDISource -----------------------------------------------------------------
bool EDISource::CheckFrameCompleted(const SYNC_MAGIC& matched_sync_magic) {
	if(ensemble_frame.size() == 8) {
		// 1. header only (to retrieve payload len)
		// lengths read as unsigned 32-bit values, and only plausible ones accepted - anything else is
		// a false sync (an int-based read used to sign-extend, asking for a huge buffer)
		if(matched_sync_magic.name == "AF") {
			uint32_t len = AFPacketLen(&ensemble_frame[0]);
			if(len < 8 || len > AF_PACKET_MAX_LEN) {
				frame_invalid = true;
				return false;
			}
			ensemble_frame.resize(10 + (size_t) len + 2);
		} else {
			uint32_t len_bits = (uint32_t) ensemble_frame[4] << 24 | (uint32_t) ensemble_frame[5] << 16 | (uint32_t) ensemble_frame[6] << 8 | ensemble_frame[7];
			if(len_bits % 8 || len_bits / 8 > AF_PACKET_MAX_LEN + 1024) {
				frame_invalid = true;
				return false;
			}
			ensemble_frame.resize(4 + 4 + len_bits / 8);
		}
		return false;
	} else {
		// 2. complete packet
		return true;
	}
}

void EDISource::ProcessCompletedFrame(const SYNC_MAGIC& matched_sync_magic) {
	// show layer
	if(layer != matched_sync_magic.name) {
		layer = matched_sync_magic.name;
		fprintf(stderr, "EDISource: detected %s layer\n", layer.c_str());
	}

	if(matched_sync_magic.name == "AF") {
		// forward to player (complete by construction: read up to its own LEN)
		observer->EnsembleProcessFrame(&ensemble_frame[0]);
	} else {
		// parse TAG packet for TAG items (skipping any TAG packet padding) - each one checked to fit
		// in what is left of the packet
		size_t payload_len = ensemble_frame.size() - 8;
		size_t tag_item_len_bytes;
		for(size_t i = 0; i + 8 <= payload_len; i += tag_item_len_bytes) {
			const uint8_t* tag_item = &ensemble_frame[8 + i];

			std::string tag_name((const char*) tag_item, 4);
			uint32_t tag_len = (uint32_t) tag_item[4] << 24 | (uint32_t) tag_item[5] << 16 | (uint32_t) tag_item[6] << 8 | tag_item[7];
			const uint8_t* tag_value = tag_item + 8;

			tag_item_len_bytes = 4 + 4 + ((size_t) tag_len + 7) / 8;
			if(tag_item_len_bytes > payload_len - i) {
				fprintf(stderr, "EDISource: ignored TAG item '%s' running past its TAG packet\n", tag_name.c_str());
				break;
			}

			// AF Packet/PFT Fragment
			if(tag_name == "afpf") {
				// forward to player - only a complete AF packet (a PFT fragment isn't supported here)
				size_t available = tag_item_len_bytes - 8;
				if(available >= 12 && IsCompleteAFPacket(tag_value, std::min(available, 10 + (size_t) AFPacketLen(tag_value) + 2)))
					observer->EnsembleProcessFrame(tag_value);
				else
					fprintf(stderr, "EDISource: ignored 'afpf' TAG item without a complete AF packet\n");

				continue;
			}

			// Timestamp - ignored
			if(tag_name == "time")
				continue;

			fprintf(stderr, "EDISource: ignored unsupported TAG item '%s' (%u bits)\n", tag_name.c_str(), tag_len);
		}
	}
}
