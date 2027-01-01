// SPDX-License-Identifier: GPL-2.0-or-later
// mkxp-z-3ds: what playing MIDI costs since the program started, for PortalXPProfile. Written by
// one thread at a time and read without a lock: a value can be one buffer old.
#pragma once

#include <3ds.h>
#include <stddef.h>

struct AudioTimes {
	u32 midiSongs = 0;
	u64 midiOpen = 0, midiPlay = 0; // system ticks: opening songs, making their sound
	u64 midiFrames = 0;             // stereo frames made, 32728 per second of music
	size_t midiBytes = 0;           // memory of the samples of the last song
};
extern AudioTimes audioTimes;
