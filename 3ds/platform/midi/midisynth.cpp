// SPDX-License-Identifier: GPL-2.0-or-later
// mkxp-z-3ds: see midisynth.h. The synthesizer is TinySoundFont (MIT), changed: see tsf.h. The
// reader of MIDI files is TinyMidiLoader (zlib), unchanged.
#include "midisynth.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <memory>

#ifdef __3DS__
#include <3ds.h>
#else
#include <mutex>
#endif

#define TSF_NO_STDIO
#define TSF_STATIC
#define TSF_IMPLEMENTATION
#define TML_NO_STDIO
#define TML_STATIC
#define TML_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "tsf.h"
#include "tml.h"
#pragma GCC diagnostic pop

namespace
{

const int CHANNELS = 16, DRUMS = 9;
const int MAX_VOICES = 40;  // a note can need two; the limit keeps the cost of dense songs bounded
const int MIX_FRAMES = 256;
const int TAIL_SECONDS = 4;
const float GAIN_DB = -7.0f; // the loudest songs of Essentials just reach full scale
const int LOOP_CONTROLLER = 111;

// A song is opened by the game's thread and can be closed by the audio thread.
#ifdef __3DS__
struct Mutex
{
	LightLock l;
	Mutex() { LightLock_Init(&l); }
	void lock() { LightLock_Lock(&l); }
	void unlock() { LightLock_Unlock(&l); }
};
#else
typedef std::mutex Mutex;
#endif
struct Guard
{
	Mutex &m;
	Guard(Mutex &m) : m(m) { m.lock(); }
	~Guard() { m.unlock(); }
};

typedef std::unique_ptr<FILE, int (*)(FILE *)> File;

int fileRead(void *f, void *ptr, unsigned int size) { return (int)fread(ptr, 1, size, (FILE *)f); }
int fileSkip(void *f, unsigned int count) { return !fseek((FILE *)f, count, SEEK_CUR); }
unsigned int fileTell(void *f) { return (unsigned int)ftell((FILE *)f); }

struct Bank
{
	Mutex mutex; // blocks: their data and references
	std::string path;
	tsf *font = nullptr;
	std::vector<std::unique_ptr<tsf_block>> blocks;

	// The bank is never closed: a game has one.
	bool load(const std::vector<std::string> &paths)
	{
		if (font) return true;
		for (const std::string &p : paths)
		{
			File f(fopen(p.c_str(), "rb"), fclose);
			if (!f) continue;
			setvbuf(f.get(), nullptr, _IOFBF, 16 * 1024);
			tsf_stream stream = {f.get(), fileRead, fileSkip, fileTell};
			if (!(font = tsf_load(&stream))) continue;
			path = p;
			makeBlocks();
			return true;
		}
		return false;
	}

	// Regions that use the same samples share a block. Broken positions leave a region silent.
	void makeBlocks()
	{
		std::map<std::pair<unsigned, unsigned>, tsf_block *> known;
		for (int i = 0; i < font->presetNum; ++i)
			for (int j = 0; j < font->presets[i].regionNum; ++j)
			{
				tsf_region &r = font->presets[i].regions[j];
				const bool loops = r.loop_mode != TSF_LOOPMODE_NONE && r.loop_start < r.loop_end;
				const unsigned first = loops ? std::min(r.offset, r.loop_start) : r.offset;
				const unsigned last = std::min(r.end, font->samplesCount); // one past the end
				if (first >= last || r.offset >= last || (loops && r.loop_start >= last)) continue;
				tsf_block *&b = known[std::make_pair(first, last)];
				if (!b)
				{
					blocks.emplace_back(new tsf_block());
					b = blocks.back().get();
					b->first = first;
					b->count = last - first;
				}
				r.block = b;
			}
	}
};

Bank &bank()
{
	static Bank b;
	return b;
}

} // namespace

MidiSong *MidiSong::open(const void *data, size_t size, const std::vector<std::string> &banks, int rate,
                         std::string &error)
{
	std::unique_ptr<MidiSong> s(new MidiSong);
	s->messages = tml_load_memory(data, (int)size);
	if (!s->messages)
	{
		error = "not a MIDI file, or an empty one";
		return nullptr;
	}
	if (!bank().load(banks))
	{
		error = "no sound bank (SoundFont 2)";
		return nullptr;
	}
	s->rate = rate;
	{
		Guard g(bank().mutex); // the count of copies
		s->synth = tsf_copy(bank().font);
	}
	if (!s->synth || !tsf_set_max_voices(s->synth, MAX_VOICES))
	{
		error = "out of memory";
		return nullptr;
	}
	tsf_set_output(s->synth, TSF_STEREO_INTERLEAVED, rate, GAIN_DB);
	for (const tml_message *m = s->messages; m; m = m->next)
	{
		s->length = s->frameOf(m);
		if (m->type == TML_CONTROL_CHANGE && m->control == LOOP_CONTROLLER) s->loopStart = s->length;
	}
	// Some files have the mark at the very end (as upstream).
	if (s->loopStart >= s->length) s->loopStart = 0;
	if (!s->loadSamples())
	{
		error = "cannot read the samples of " + bank().path;
		return nullptr;
	}
	s->seek(0);
	return s.release();
}

MidiSong::~MidiSong()
{
	{
		Guard g(bank().mutex);
		for (tsf_block *b : blocks)
			if (--b->refs == 0)
			{
				free(b->data);
				b->data = nullptr;
			}
		tsf_close(synth);
	}
	free(messages);
}

int64_t MidiSong::frameOf(const tml_message *m) const { return (int64_t)m->time * rate / 1000; }

int MidiSong::voices() const { return tsf_active_voice_count(synth); }

// Runs through the song without sound, to know which samples its notes use. A block that does not
// fit in memory leaves its notes silent.
bool MidiSong::loadSamples()
{
	resetChannels();
	std::vector<tsf_block *> used;
	for (const tml_message *m = messages; m; m = m->next)
	{
		if (m->type != TML_NOTE_ON || !m->velocity)
		{
			apply(m, false);
			continue;
		}
		const tsf_preset &p = synth->presets[synth->channels->channels[m->channel].presetIndex];
		for (int i = 0; i < p.regionNum; ++i)
		{
			const tsf_region &r = p.regions[i];
			if (r.block && m->key >= r.lokey && m->key <= r.hikey && m->velocity >= r.lovel && m->velocity <= r.hivel)
				used.push_back(r.block);
		}
		if (used.size() > 4096) // dense songs: keep the list short
		{
			std::sort(used.begin(), used.end());
			used.erase(std::unique(used.begin(), used.end()), used.end());
		}
	}
	std::sort(used.begin(), used.end());
	used.erase(std::unique(used.begin(), used.end()), used.end());
	std::sort(used.begin(), used.end(), [](tsf_block *a, tsf_block *b) { return a->first < b->first; });

	Guard g(bank().mutex);
	File f(nullptr, fclose);
	for (tsf_block *b : used)
	{
		if (!b->data)
		{
			if (!f)
			{
				f.reset(fopen(bank().path.c_str(), "rb"));
				if (!f) return false;
				setvbuf(f.get(), nullptr, _IONBF, 0);
			}
			// One more sample: the last one is mixed with the next.
			short *data = (short *)malloc((b->count + 1) * sizeof(short));
			if (!data) continue;
			if (fseek(f.get(), bank().font->samplesPos + b->first * 2, SEEK_SET) ||
			    fread(data, 2, b->count, f.get()) != b->count)
			{
				free(data);
				return false;
			}
			data[b->count] = 0;
			b->data = data;
		}
		++b->refs;
		blocks.push_back(b);
		sampleBytes += (b->count + 1) * sizeof(short);
	}
	return true;
}

// Channels as at the start of a song. Notes that sound are let go, and keep their volume.
void MidiSong::resetChannels()
{
	for (int c = 0; c < CHANNELS; ++c)
	{
		if (synth->channels) tsf_channel_note_off_all(synth, c);
	}
	for (int i = 0; i < synth->voiceNum; ++i) synth->voices[i].playingChannel = -1;
	free(synth->channels);
	synth->channels = nullptr;
	for (int c = 0; c < CHANNELS; ++c) tsf_channel_set_presetnumber(synth, c, 0, c == DRUMS);
}

void MidiSong::apply(const tml_message *m, bool notes)
{
	switch (m->type)
	{
	case TML_NOTE_ON:
		if (notes) tsf_channel_note_on(synth, m->channel, m->key, m->velocity / 127.0f);
		break;
	case TML_NOTE_OFF:
		if (notes) tsf_channel_note_off(synth, m->channel, m->key);
		break;
	case TML_PROGRAM_CHANGE:
		tsf_channel_set_presetnumber(synth, m->channel, m->program, m->channel == DRUMS);
		break;
	case TML_CONTROL_CHANGE:
		tsf_channel_midi_control(synth, m->channel, m->control, m->control_value);
		break;
	case TML_PITCH_BEND:
		tsf_channel_set_pitchwheel(synth, m->channel, m->pitch_bend);
		break;
	}
}

void MidiSong::seek(int64_t frame)
{
	resetChannels();
	pos = std::max<int64_t>(0, frame);
	for (next = messages; next && frameOf(next) < pos; next = next->next) apply(next, false);
}

long MidiSong::read(int16_t *out, long frames)
{
	int mix[MIX_FRAMES * 2];
	long done = 0;
	while (done < frames)
	{
		while (next && frameOf(next) <= pos)
		{
			apply(next, true);
			next = next->next;
		}
		if (!next && pos >= length && (!voices() || pos >= length + (int64_t)TAIL_SECONDS * rate)) break;
		int64_t n = std::min<int64_t>(frames - done, MIX_FRAMES);
		if (next) n = std::min(n, frameOf(next) - pos);
		memset(mix, 0, n * 2 * sizeof(int));
		tsf_render_mix(synth, mix, (int)n);
		for (int64_t i = 0; i < n * 2; ++i) *out++ = (int16_t)std::max(-32768, std::min(32767, mix[i] >> 4));
		done += n;
		pos += n;
	}
	return done;
}
