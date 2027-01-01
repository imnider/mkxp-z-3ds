// SPDX-License-Identifier: GPL-2.0-or-later
// frameprofile.cpp: see frameprofile.h. Ruby module PortalXPProfile (read).
#include "frameprofile.h"

#include "binding-util.h"
#include "gl3ds.h"
#include "packedimage.h"

#include <3ds.h>
#include <malloc.h>

static uint64_t ticks[RP_COUNT];
static uint64_t frames;

uint64_t portalxpProfileTicks() { return svcGetSystemTick(); }
void portalxpProfileAdd(PortalXPProfileSlot slot, uint64_t t) { ticks[slot] += t; }
void portalxpProfileFrame() { ++frames; }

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
	struct mallinfo mi = mallinfo();
	rb_hash_aset(h, rb_str_new_cstr("linear_free_kb"), UINT2NUM(linearSpaceFree() / 1024));
	rb_hash_aset(h, rb_str_new_cstr("vram_free_kb"), UINT2NUM(vramSpaceFree() / 1024));
	rb_hash_aset(h, rb_str_new_cstr("heap_used_kb"), UINT2NUM((unsigned)mi.uordblks / 1024));
	rb_hash_aset(h, rb_str_new_cstr("heap_total_kb"), UINT2NUM((unsigned)envGetHeapSize() / 1024));
	rb_hash_aset(h, rb_str_new_cstr("heap_free_kb"), UINT2NUM((unsigned)mi.fordblks / 1024));
	/* loading PNG files since the program started, in ms */
	const PackedImage::Times &it = PackedImage::times;
	const double perMs = SYSCLOCK_ARM11 / 1000.0;
	rb_hash_aset(h, rb_str_new_cstr("png_images"), UINT2NUM(it.images));
	rb_hash_aset(h, rb_str_new_cstr("png_read_ms"), rb_float_new(it.read / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_decode_ms"), rb_float_new(it.decode / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_upload_ms"), rb_float_new(it.upload / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_pack_ms"), rb_float_new(it.pack / perMs));
	rb_hash_aset(h, rb_str_new_cstr("png_memory_ms"), rb_float_new(it.memory / perMs));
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

void portalxpProfileBindingInit()
{
	VALUE mod = rb_define_module("PortalXPProfile");
	rb_define_module_function(mod, "texture_sizes", RUBY_METHOD_FUNC(textureSizes), 0);
	_rb_define_module_function(mod, "read", portalxpProfileRead);
}
