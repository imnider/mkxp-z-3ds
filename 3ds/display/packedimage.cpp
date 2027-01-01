// SPDX-License-Identifier: GPL-2.0-or-later
// packedimage.cpp: see packedimage.h.
#include "packedimage.h"

#include <png.h>
#include <string.h>

#include <algorithm>

namespace {
void readPng(png_structp png, png_bytep data, png_size_t size) {
	SDL_RWops *ops = static_cast<SDL_RWops *>(png_get_io_ptr(png));
	if (SDL_RWread(ops, data, 1, size) != size) png_error(png, "file ends too early");
}

void onError(png_structp png, png_const_charp message) {
	*static_cast<std::string *>(png_get_error_ptr(png)) = message;
	png_longjmp(png, 1);
}

void onWarning(png_structp, png_const_charp) {}

uint32_t bigEndian(const uint8_t *b) {
	return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
}
} // namespace

const int PackedImage::STRIP;

PackedImage::Strip PackedImage::pack(const uint32_t *pixels, size_t count) {
	Strip s;
	s.index.resize(count);
	int16_t table[1024]; // color -> palette entry, open addressing
	memset(table, -1, sizeof table);
	uint32_t last = ~pixels[0];
	uint8_t lastIndex = 0;
	for (size_t i = 0; i < count; i++) {
		const uint32_t color = pixels[i];
		if (color != last) {
			uint32_t slot = (color * 2654435761u) >> 22;
			while (table[slot] >= 0 && s.colors[table[slot]] != color) slot = (slot + 1) & 1023;
			if (table[slot] < 0) {
				if (s.colors.size() == 256) {
					s.colors.assign(pixels, pixels + count);
					std::vector<uint8_t>().swap(s.index);
					return s;
				}
				table[slot] = (int16_t)s.colors.size();
				s.colors.push_back(color);
			}
			last = color;
			lastIndex = (uint8_t)table[slot];
		}
		s.index[i] = lastIndex;
	}
	s.colors.shrink_to_fit();
	return s;
}

std::shared_ptr<PackedImage> PackedImage::load(SDL_RWops &ops, int maxSize, std::string &error) {
	// signature, IHDR length and type, width, height, depth, color type, compression, filter, interlace
	uint8_t head[29];
	const bool whole = SDL_RWread(&ops, head, 1, sizeof head) == sizeof head;
	SDL_RWseek(&ops, 0, RW_SEEK_SET);
	if (!whole || png_sig_cmp(head, 0, 8) || memcmp(head + 12, "IHDR", 4)) return nullptr;
	const uint32_t width = bigEndian(head + 16), height = bigEndian(head + 20);
	if ((width <= (uint32_t)maxSize && height <= (uint32_t)maxSize) || head[28] != 0) return nullptr;
	if (!width || !height || width > 32768 || height > 1u << 20) return nullptr;

	// everything with a destructor lives outside the part that libpng can jump out of
	auto image = std::make_shared<PackedImage>();
	image->w = (int)width;
	image->h = (int)height;
	image->strips.reserve((height + STRIP - 1) / STRIP);
	std::vector<uint32_t> rows((size_t)width * STRIP);
	png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, &error, onError, onWarning);
	png_infop info = png ? png_create_info_struct(png) : nullptr;
	if (!info) {
		png_destroy_read_struct(&png, nullptr, nullptr);
		error = "Out of memory";
		return nullptr;
	}
	if (setjmp(png_jmpbuf(png))) {
		png_destroy_read_struct(&png, &info, nullptr);
		return nullptr;
	}
	png_set_read_fn(png, &ops, readPng);
	png_read_info(png, info);
	png_set_expand(png);
	png_set_strip_16(png);
	png_set_gray_to_rgb(png);
	png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
	png_read_update_info(png, info);
	if (png_get_rowbytes(png, info) != (size_t)width * 4) png_error(png, "unexpected pixel format");
	bool full = false;
	for (uint32_t y = 0; y < height && !full; y += STRIP) {
		const uint32_t n = std::min<uint32_t>(STRIP, height - y);
		for (uint32_t i = 0; i < n; i++) png_read_row(png, (png_bytep)&rows[(size_t)i * width], nullptr);
		try {
			image->strips.push_back(pack(rows.data(), (size_t)n * width));
		} catch (const std::bad_alloc &) {
			full = true;
		}
	}
	png_destroy_read_struct(&png, &info, nullptr);
	if (full) {
		error = "Out of memory";
		return nullptr;
	}
	return image;
}

std::shared_ptr<PackedImage> PackedImage::fromPixels(const uint32_t *pixels, int width, int height) {
	auto image = std::make_shared<PackedImage>();
	image->w = width;
	image->h = height;
	image->strips.reserve((height + STRIP - 1) / STRIP);
	for (int y = 0; y < height; y += STRIP)
		image->strips.push_back(pack(pixels + (size_t)y * width, (size_t)std::min(STRIP, height - y) * width));
	return image;
}

size_t PackedImage::bytes() const {
	size_t sum = 0;
	for (const Strip &s : strips) sum += s.index.size() + s.colors.size() * 4;
	return sum;
}

void PackedImage::copyRow(int x, int y, int count, uint32_t *out) const {
	const Strip &s = strips[y / STRIP];
	const size_t at = (size_t)(y % STRIP) * w + x;
	if (s.index.empty()) {
		memcpy(out, &s.colors[at], (size_t)count * 4);
		return;
	}
	const uint8_t *index = &s.index[at];
	for (int i = 0; i < count; i++) out[i] = s.colors[index[i]];
}
