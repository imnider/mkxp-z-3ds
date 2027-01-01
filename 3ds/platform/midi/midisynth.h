// SPDX-License-Identifier: GPL-2.0-or-later
// mkxp-z-3ds: plays MIDI files with a SoundFont 2 bank. No 3DS code here, so that the host test
// (portal-xp: tests/midi) can build it.
//
// The bank stays open between songs, without its samples. Opening a song reads from the file only
// the samples of the notes it plays: 3 to 680 KiB for the songs of Essentials, out of a 4 MiB bank.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

struct tsf;
struct tsf_block;
struct tml_message;

class MidiSong
{
public:
	// The first of `banks` that can be loaded is used, and kept for later songs. Returns nullptr,
	// and why in `error`, if the file is not MIDI or there is no bank.
	static MidiSong *open(const void *data, size_t size, const std::vector<std::string> &banks, int rate,
	                      std::string &error);
	~MidiSong();

	// Stereo frames. Past the end of the song only what still sounds is given, for 4 s at most.
	long read(int16_t *out, long frames);
	// Notes that sound fade out; instruments and volumes are those of the new position.
	void seek(int64_t frame);
	int64_t tell() const { return pos; }

	int64_t length = 0;    // frames, to the last event
	int64_t loopStart = 0; // controller 111 (RPG Maker), else 0
	size_t sampleBytes = 0; // memory of the samples it uses, shared with other songs or not
	int voices() const;

private:
	MidiSong() {}
	bool loadSamples();
	void resetChannels();
	void apply(const tml_message *m, bool notes);
	int64_t frameOf(const tml_message *m) const;

	tsf *synth = nullptr;
	tml_message *messages = nullptr;
	const tml_message *next = nullptr;
	std::vector<tsf_block *> blocks;
	int rate = 0;
	int64_t pos = 0;
};
