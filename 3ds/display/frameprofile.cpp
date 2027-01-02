// SPDX-License-Identifier: GPL-2.0-or-later
// frameprofile.cpp: see frameprofile.h. Ruby module PortalXPProfile (read).
#include "frameprofile.h"
#include "remote3ds.h"

#include <map>
#include <set>
#include <ruby/debug.h>
#include <utility>
#include <vector>

#include "binding-util.h"
#include "gl3ds.h"
#include "packedimage.h"
#include "audiotimes.h"
#include "memory3ds.h"
#include "midi/midisynth.h"
#include <memory>

#include <3ds.h>
#include <malloc.h>

static uint64_t ticks[RP_COUNT];
static uint64_t frames;

uint64_t portalxpProfileTicks() { return svcGetSystemTick(); }
void portalxpProfileAdd(PortalXPProfileSlot slot, uint64_t t) { ticks[slot] += t; }
static void (*frameHook)() = nullptr; /* the sampling profiler, below */
void portalxpProfileFrame() {
	++frames;
	if (frameHook) frameHook();
}

RB_METHOD(portalxpProfileRead) {
	RB_UNUSED_PARAM;
	static const char *const names[RP_COUNT] = {"composite", "limiter", "blit", "present", "gl_draw", "gl_upload", "gl_xform", "draws"};
	VALUE h = rb_hash_new();
	rb_hash_aset(h, rb_str_new_cstr("frames"), ULL2NUM(frames));
	for (int i = 0; i < RP_COUNT; ++i) {
		double ms = frames ? (double)ticks[i] / frames / (SYSCLOCK_ARM11 / 1000.0) : 0.0;
		if (i == RP_GLDRAWS) ms = frames ? (double)ticks[i] / frames : 0.0; /* a count per frame */
		rb_hash_aset(h, rb_str_new_cstr(names[i]), rb_float_new(ms));
		ticks[i] = 0;
	}
	frames = 0;
	/* memory now, in KiB: linear (textures, command buffers), VRAM, heap (malloc) */
	const int counted = (int)heapFreeBytes();
	struct mallinfo mi = mallinfo();
	rb_hash_aset(h, rb_str_new_cstr("linear_free_kb"), UINT2NUM(linearSpaceFree() / 1024));
	rb_hash_aset(h, rb_str_new_cstr("vram_free_kb"), UINT2NUM(vramSpaceFree() / 1024));
	rb_hash_aset(h, rb_str_new_cstr("heap_used_kb"), UINT2NUM((unsigned)mi.uordblks / 1024));
	rb_hash_aset(h, rb_str_new_cstr("heap_count_error_kb"), INT2NUM(((int)(envGetHeapSize() - mi.uordblks) - counted) / 1024));
	rb_hash_aset(h, rb_str_new_cstr("heap_total_kb"), UINT2NUM((unsigned)envGetHeapSize() / 1024));
	rb_hash_aset(h, rb_str_new_cstr("heap_free_kb"), UINT2NUM((unsigned)mi.fordblks / 1024));
	/* loading PNG files since the program started, in ms */
	const PackedImage::Times &it = PackedImage::times;
	const double perMs = SYSCLOCK_ARM11 / 1000.0;
	rb_hash_aset(h, rb_str_new_cstr("png_images"), UINT2NUM(it.images));
	rb_hash_aset(h, rb_str_new_cstr("files_cached"), UINT2NUM(it.cached));
	rb_hash_aset(h, rb_str_new_cstr("png_read_ms"), rb_float_new(it.read / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_decode_ms"), rb_float_new(it.decode / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_open_ms"), rb_float_new(it.open / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_close_ms"), rb_float_new(it.close / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_begin_ms"), rb_float_new(it.begin / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_texture_ms"), rb_float_new(it.texture / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_keep_ms"), rb_float_new(it.keep / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_upload_ms"), rb_float_new(it.upload / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_pack_ms"), rb_float_new(it.pack / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_memory_ms"), rb_float_new(it.memory / perMs));
	/* MIDI music: milliseconds of the audio thread's core per second of music */
	const AudioTimes &a = audioTimes;
	rb_hash_aset(h, rb_str_new_cstr("midi_songs"), UINT2NUM(a.midiSongs));
	rb_hash_aset(h, rb_str_new_cstr("midi_open_ms"), rb_float_new(a.midiOpen / perMs));
	rb_hash_aset(h, rb_str_new_cstr("midi_kb"), UINT2NUM((unsigned)(a.midiBytes / 1024)));
	rb_hash_aset(h, rb_str_new_cstr("midi_ms_per_s"),
	             rb_float_new(a.midiFrames ? a.midiPlay / perMs / (a.midiFrames / 32728.0) : 0));
	unsigned lin, vram, count, dead;
	gl3dsTextureStats(&lin, &vram, &count, &dead);
	rb_hash_aset(h, rb_str_new_cstr("tex_linear_kb"), UINT2NUM(lin));
	rb_hash_aset(h, rb_str_new_cstr("tex_vram_kb"), UINT2NUM(vram));
	rb_hash_aset(h, rb_str_new_cstr("tex_count"), UINT2NUM(count));
	rb_hash_aset(h, rb_str_new_cstr("tex_dead_kb"), UINT2NUM(dead));
	return h;
}

static VALUE textureSizes(VALUE)
{
	return rb_str_new_cstr(gl3dsTextureSizes().c_str());
}

/* PortalXPProfile.play_midi(song, bank, seconds): makes the sound of a song on this thread and
 * throws it away. Returns [ms to open, ms to play, KiB of samples, loudest value], or an error. */
VALUE playMidi(VALUE, VALUE song, VALUE bank, VALUE seconds)
{
	std::vector<char> data;
	if (FILE *f = fopen(StringValueCStr(song), "rb")) {
		char buf[1024];
		for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) data.insert(data.end(), buf, buf + n);
		fclose(f);
	}
	const long frames = NUM2LONG(seconds) * 32728;
	const double perMs = SYSCLOCK_ARM11 / 1000.0;
	std::string error;
	u64 t = svcGetSystemTick();
	std::unique_ptr<MidiSong> s(MidiSong::open(data.data(), data.size(), {StringValueCStr(bank)}, 32728, error));
	if (!s) return rb_str_new_cstr(error.c_str());
	const double open = (svcGetSystemTick() - t) / perMs;
	int16_t out[512 * 2];
	int peak = 0;
	t = svcGetSystemTick();
	for (long done = 0, n; done < frames && (n = s->read(out, 512)) > 0; done += n)
		for (long i = 0; i < n * 2; ++i) peak = std::max(peak, std::abs((int)out[i]));
	const double play = (svcGetSystemTick() - t) / perMs;
	return rb_ary_new_from_args(4, rb_float_new(open), rb_float_new(play), UINT2NUM((unsigned)(s->sampleBytes / 1024)), INT2NUM(peak));
}

#ifdef PORTALXP_REMOTE
/* PortalXPRemote: lines from the PC (remote3ds.h) for a script of the game, and its answers */
static VALUE remoteMessage(VALUE)
{
	std::string text;
	return portalxpRemoteMessage(text) ? rb_utf8_str_new(text.data(), text.size()) : Qnil;
}

/* Ruby's internal objects (T_IMEMO) by kind and, where they have one, method: { "callcache update" => 12 }.
 * Reads the layouts of Ruby 3.1 (internal/imemo.h, vm_callinfo.h, method.h) as words. To find leaks. */
extern "C" void rb_objspace_each_objects(int (*)(void *, void *, size_t, void *), void *);

static int countInternals(void *start, void *end, size_t stride, void *data)
{
	std::map<std::pair<int, VALUE>, int> &counts = *static_cast<std::map<std::pair<int, VALUE>, int> *>(data);
	for (char *at = (char *)start; at < (char *)end; at += stride) {
		const VALUE *o = (const VALUE *)at;
		if ((o[0] & RUBY_T_MASK) != RUBY_T_IMEMO) continue;
		const int kind = (o[0] >> FL_USHIFT) & 15;
		VALUE id = 0;
		if (kind == 6) id = o[3];
		else if (kind == 11) id = o[2];
		else if (kind == 12 && o[2]) id = ((const VALUE *)o[2])[3];
		counts[std::make_pair(kind, id)]++;
	}
	return 0;
}

static VALUE remoteInternals(VALUE)
{
	static const char *const kinds[] = {"env", "cref", "svar", "throw", "ifunc", "memo", "ment", "iseq", "tmpbuf",
	                                    "ast", "strterm", "callinfo", "callcache", "constcache", "?", "?"};
	rb_gc();
	std::map<std::pair<int, VALUE>, int> counts;
	rb_objspace_each_objects(countInternals, &counts);
	VALUE out = rb_hash_new();
	for (const auto &c : counts) {
		const char *name = c.first.second ? rb_id2name((ID)c.first.second) : nullptr;
		rb_hash_aset(out, rb_sprintf("%s %s", kinds[c.first.first], name ? name : "-"), INT2NUM(c.second));
	}
	return out;
}

/* Sampling profiler: a thread on another core asks, every millisecond, for the running Ruby code to be noted
 * down. Ruby does that at its next safe point, so each sample counts for the time since the last one: what a long
 * C function took goes to the first thing after it, often what it calls itself at its end (Font#initialize after an
 * image is loaded). With `longest`, only the frame that took the longest is kept. */
static struct
{
	Thread thread;
	volatile bool on;
	struct Counts
	{
		unsigned us = 0;
		std::map<std::pair<VALUE, int>, unsigned> lines; /* innermost frame and line, microseconds */
		std::map<VALUE, unsigned> with;                  /* methods with all they call */
	} now, best;
	bool longest;
	uint64_t last;
	std::set<VALUE> known;
	VALUE keep; /* the frames above, so that they are not collected */
} sampler;

static void takeSample(void *)
{
	if (!sampler.on) return;
	VALUE frames[64];
	int lines[64];
	const int n = rb_profile_frames(0, 64, frames, lines);
	if (n < 1) return;
	const uint64_t t = svcGetSystemTick();
	const unsigned us = (unsigned)((t - sampler.last) * 1000000 / SYSCLOCK_ARM11);
	sampler.last = t;
	sampler.now.us += us;
	sampler.now.lines[std::make_pair(frames[0], lines[0])] += us;
	for (int i = 0; i < n; i++) {
		bool seen = false;
		for (int k = 0; k < i && !seen; k++) seen = frames[k] == frames[i];
		if (seen) continue;
		sampler.now.with[frames[i]] += us;
		if (sampler.known.insert(frames[i]).second) rb_ary_push(sampler.keep, frames[i]);
	}
}

static void sampledFrame()
{
	if (!sampler.on || !sampler.longest) return;
	if (sampler.now.us > sampler.best.us) std::swap(sampler.now, sampler.best);
	sampler.now = decltype(sampler.now)();
}

static void sampleLoop(void *)
{
	while (sampler.on) {
		svcSleepThread(1000 * 1000);
		rb_postponed_job_register_one(0, takeSample, nullptr);
	}
}

static VALUE remoteProfileStart(VALUE, VALUE longest)
{
	if (sampler.on) return Qfalse;
	sampler.now = sampler.best = decltype(sampler.now)();
	sampler.known.clear();
	sampler.longest = RTEST(longest);
	sampler.last = svcGetSystemTick();
	if (!sampler.keep) rb_gc_register_address(&sampler.keep);
	sampler.keep = rb_ary_new();
	frameHook = sampledFrame;
	sampler.on = true;
	sampler.thread = threadCreate(sampleLoop, nullptr, 16 * 1024, 0x20, 2, false);
	if (!sampler.thread) sampler.on = false;
	return sampler.on ? Qtrue : Qfalse;
}

/* [microseconds, { "method (file:line)" => microseconds }, { "method" => microseconds }] */
static VALUE remoteProfileStop(VALUE)
{
	if (!sampler.on) return Qnil;
	sampler.on = false;
	threadJoin(sampler.thread, U64_MAX);
	threadFree(sampler.thread);
	const auto &kept = sampler.longest ? sampler.best : sampler.now;
	VALUE lines = rb_hash_new(), with = rb_hash_new();
	for (const auto &l : kept.lines)
		rb_hash_aset(lines, rb_sprintf("%" PRIsVALUE " (%" PRIsVALUE ":%d)", rb_profile_frame_full_label(l.first.first),
		                               rb_profile_frame_path(l.first.first), l.first.second), UINT2NUM(l.second));
	for (const auto &w : kept.with) {
		VALUE name = rb_sprintf("%" PRIsVALUE, rb_profile_frame_full_label(w.first));
		rb_hash_aset(with, name, UINT2NUM(w.second + NUM2UINT(rb_hash_lookup2(with, name, INT2FIX(0)))));
	}
	VALUE total = UINT2NUM(kept.us);
	sampler.now = sampler.best = decltype(sampler.now)();
	sampler.keep = rb_ary_new();
	return rb_ary_new_from_args(3, total, lines, with);
}

/* Each time the garbage collector runs: how long, and what it finished. From remoteGcLog(true) on. */
struct GcRun
{
	uint64_t start;
	unsigned us;
	bool begins, marked, swept;
};
static std::vector<GcRun> gcRuns;
static GcRun gcNow;
static uint64_t gcSince;
static VALUE gcTrace;

static void onGc(VALUE trace, void *)
{
	switch (rb_tracearg_event_flag(rb_tracearg_from_tracepoint(trace))) {
	case RUBY_INTERNAL_EVENT_GC_ENTER:
		gcNow = GcRun();
		gcNow.start = svcGetSystemTick();
		break;
	case RUBY_INTERNAL_EVENT_GC_START: gcNow.begins = true; break;
	case RUBY_INTERNAL_EVENT_GC_END_MARK: gcNow.marked = true; break;
	case RUBY_INTERNAL_EVENT_GC_END_SWEEP: gcNow.swept = true; break;
	case RUBY_INTERNAL_EVENT_GC_EXIT:
		gcNow.us = (unsigned)((svcGetSystemTick() - gcNow.start) * 1000000 / SYSCLOCK_ARM11);
		if (gcNow.start && gcRuns.size() < gcRuns.capacity()) gcRuns.push_back(gcNow);
		break;
	}
}

/* true: starts. false: [[seconds since then, microseconds, what happened], ...] */
static VALUE remoteGcLog(VALUE, VALUE start)
{
	if (RTEST(start)) {
		gcRuns.reserve(4000);
		gcRuns.clear();
		gcNow = GcRun();
		gcSince = svcGetSystemTick();
		if (!gcTrace) {
			rb_gc_register_address(&gcTrace);
			gcTrace = rb_tracepoint_new(0, RUBY_INTERNAL_EVENT_GC_ENTER | RUBY_INTERNAL_EVENT_GC_EXIT | RUBY_INTERNAL_EVENT_GC_START |
			                               RUBY_INTERNAL_EVENT_GC_END_MARK | RUBY_INTERNAL_EVENT_GC_END_SWEEP, onGc, nullptr);
		}
		rb_tracepoint_enable(gcTrace);
		return Qtrue;
	}
	if (!gcTrace) return Qnil;
	rb_tracepoint_disable(gcTrace);
	VALUE out = rb_ary_new();
	for (const GcRun &g : gcRuns)
		rb_ary_push(out, rb_ary_new_from_args(3, rb_float_new((double)(g.start - gcSince) / SYSCLOCK_ARM11), UINT2NUM(g.us),
		                                      rb_sprintf("%s%s%s", g.begins ? "start " : "", g.marked ? "marked " : "", g.swept ? "swept" : "")));
	return out;
}

static VALUE remoteReply(VALUE, VALUE text)
{
	StringValue(text);
	portalxpRemoteReply(std::string(RSTRING_PTR(text), RSTRING_LEN(text)));
	return Qnil;
}
#endif

void portalxpProfileBindingInit()
{
#ifdef PORTALXP_REMOTE
	VALUE remote = rb_define_module("PortalXPRemote");
	rb_define_module_function(remote, "message", RUBY_METHOD_FUNC(remoteMessage), 0);
	rb_define_module_function(remote, "profile_start", RUBY_METHOD_FUNC(remoteProfileStart), 1);
	rb_define_module_function(remote, "profile_stop", RUBY_METHOD_FUNC(remoteProfileStop), 0);
	rb_define_module_function(remote, "gc_log", RUBY_METHOD_FUNC(remoteGcLog), 1);
	rb_define_module_function(remote, "internals", RUBY_METHOD_FUNC(remoteInternals), 0);
	rb_define_module_function(remote, "reply", RUBY_METHOD_FUNC(remoteReply), 1);
#endif
	VALUE mod = rb_define_module("PortalXPProfile");
	rb_define_module_function(mod, "texture_sizes", RUBY_METHOD_FUNC(textureSizes), 0);
	rb_define_module_function(mod, "play_midi", RUBY_METHOD_FUNC(playMidi), 3);
	_rb_define_module_function(mod, "read", portalxpProfileRead);
}
