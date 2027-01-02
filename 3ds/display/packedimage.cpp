// SPDX-License-Identifier: GPL-2.0-or-later
// packedimage.cpp: see packedimage.h.
#include "packedimage.h"

#include "gl3ds.h"
#include "pngreader.h"

#include <3ds.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>

namespace {
size_t readFile(void *ops, void *data, size_t size) {
	const uint64_t t = svcGetSystemTick();
	const size_t got = SDL_RWread(static_cast<SDL_RWops *>(ops), data, 1, size);
	PackedImage::times.read += svcGetSystemTick() - t;
	return got;
}

void readPng(png_structp png, png_bytep data, png_size_t size) {
	if (readFile(png_get_io_ptr(png), data, size) != size) png_error(png, "file ends too early");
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

bool PackedImage::allowGaps = false;
thread_local PackedImage::Times PackedImage::times;

PackedImage::Timer::Timer(uint64_t &sum) : sum(sum), start(svcGetSystemTick()) {}
PackedImage::Timer::~Timer() { sum += svcGetSystemTick() - start; }

uint32_t *PackedImage::rowBuffer() {
	static uint32_t buffer[1024 * STRIP];
	return buffer;
}

PackedImage::Block &PackedImage::Block::operator=(Block &&o) noexcept {
	std::swap(data, o.data);
	std::swap(size, o.size);
	std::swap(linear, o.linear);
	std::swap(part, o.part);
	return *this;
}

void PackedImage::Block::reset() {
	if (part) part = false;
	else if (linear) linearFree(data);
	else free(data);
	data = nullptr;
	size = 0;
}

void PackedImage::Block::allocate(size_t bytes, bool preferLinear, bool heapOnly) {
	reset();
	// what textures should still find free
	const size_t LINEAR_RESERVE = 10u << 20;
	linear = preferLinear && !heapOnly && linearSpaceFree() >= LINEAR_RESERVE + bytes;
	data = static_cast<uint8_t *>(linear ? linearAlloc(bytes) : malloc(bytes));
	for (int tries = 0; !data && !heapOnly && tries < 3; tries++) {
		if (tries == 1 && !gl3dsFreeUnused()) break;
		linear = !linear;
		data = static_cast<uint8_t *>(linear ? linearAlloc(bytes) : malloc(bytes));
	}
	if (!data) {
		linear = false;
		throw std::bad_alloc();
	}
	size = bytes;
}

PackedImage::Strip PackedImage::pack(const uint32_t *pixels, size_t count, bool heapOnly) {
	Strip s;
	size_t same = 1;
	while (same < count && pixels[same] == pixels[0]) same++;
	if (same == count) {
		s.color = pixels[0];
		return s;
	}
	const size_t PALETTE_BYTES = 256 * 4;
	s.block.allocate(PALETTE_BYTES + count, false, heapOnly);
	uint32_t *colors = (uint32_t *)s.block.data;
	uint8_t *index = s.block.data + PALETTE_BYTES;
	memset(colors, 0, PALETTE_BYTES);
	int used = 0;
	int16_t table[1024]; // color -> palette entry, open addressing
	memset(table, -1, sizeof table);
	uint32_t last = ~pixels[0];
	uint8_t lastIndex = 0;
	for (size_t i = 0; i < count; i++) {
		const uint32_t color = pixels[i];
		if (color != last) {
			uint32_t slot = (color * 2654435761u) >> 22;
			while (table[slot] >= 0 && colors[table[slot]] != color) slot = (slot + 1) & 1023;
			if (table[slot] < 0) {
				if (used == 256) {
					s.block.allocate(count * 4, true, heapOnly);
					memcpy(s.block.data, pixels, count * 4);
					s.kind = Strip::PIXELS;
					return s;
				}
				table[slot] = (int16_t)used;
				colors[used++] = color;
			}
			last = color;
			lastIndex = (uint8_t)table[slot];
		}
		index[i] = lastIndex;
	}
	s.kind = Strip::PALETTE;
	return s;
}

bool PackedImage::moveToLinear(size_t reserve) {
	if (whole.data) return true;
	size_t total = 0;
	for (const Strip &s : strips) total += (s.block.size + 15) & ~(size_t)15;
	if (!total || linearSpaceFree() < total + reserve) return false;
	whole.data = static_cast<uint8_t *>(linearAlloc(total));
	if (!whole.data) return false;
	whole.linear = true;
	whole.size = total;
	size_t at = 0;
	for (Strip &s : strips) {
		const size_t size = s.block.size;
		if (!size) continue;
		memcpy(whole.data + at, s.block.data, size);
		s.block.reset();
		s.block.data = whole.data + at;
		s.block.size = size;
		s.block.part = true;
		at += (size + 15) & ~(size_t)15;
	}
	return true;
}

std::shared_ptr<PackedImage> PackedImage::load(SDL_RWops &ops, std::string &error, Sink *sink) {
	return load(ops, error, sink, nullptr, 0);
}

std::shared_ptr<PackedImage> PackedImage::loadApart(SDL_RWops &ops, size_t maxBytes) {
	std::vector<uint32_t> rows(1024 * STRIP);
	std::string error;
	auto image = load(ops, error, nullptr, rows.data(), maxBytes);
	return error.empty() ? image : nullptr;
}

// ownRows: on another thread, see loadApart
std::shared_ptr<PackedImage> PackedImage::load(SDL_RWops &ops, std::string &error, Sink *sink, uint32_t *ownRows, size_t maxBytes) {
	// signature, IHDR length and type, width, height, depth, color type, compression, filter, interlace
	uint8_t head[29];
	const bool whole = SDL_RWread(&ops, head, 1, sizeof head) == sizeof head;
	SDL_RWseek(&ops, 0, RW_SEEK_SET);
	if (!whole || png_sig_cmp(head, 0, 8) || memcmp(head + 12, "IHDR", 4)) return nullptr;
	const uint32_t width = bigEndian(head + 16), height = bigEndian(head + 20);
	if (head[28] != 0 || !width || !height || width > 32768 || height > 1u << 20) return nullptr;

	if (ownRows && width > 1024) return nullptr;

	// everything with a destructor lives outside the part that libpng can jump out of
	auto image = std::make_shared<PackedImage>();
	image->w = (int)width;
	image->h = (int)height;
	image->strips.reserve((height + STRIP - 1) / STRIP);
	// a texture's width fits in the static buffer: no large block for the images loaded during play
	Block wide;
	if (width > 1024) wide.allocate((size_t)width * STRIP * 4, true, false);
	uint32_t *const rows = wide.data ? (uint32_t *)wide.data : ownRows ? ownRows : rowBuffer();
	// libpng only for the files that the faster reader leaves to it
	PngReader reader(readFile, &ops);
	const uint64_t begin = svcGetSystemTick(), readBefore = times.read;
	const bool fast = reader.open();
	if (!fast) SDL_RWseek(&ops, 0, RW_SEEK_SET);
	png_structp png = fast ? nullptr : png_create_read_struct(PNG_LIBPNG_VER_STRING, &error, onError, onWarning);
	png_infop info = png ? png_create_info_struct(png) : nullptr;
	if (!fast && !info) {
		png_destroy_read_struct(&png, nullptr, nullptr);
		error = "Out of memory";
		return nullptr;
	}
	if (!fast) {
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
	}
	times.begin += svcGetSystemTick() - begin - (times.read - readBefore);
	bool direct = false;
	if (sink) {
		Timer timer(times.texture);
		direct = sink->begin((int)width, (int)height);
	}
	bool full = false, packing = true;
	int gaps = 0;
	size_t bytes = 0;
	for (uint32_t y = 0; y < height && !full; y += STRIP) {
		const uint32_t n = std::min<uint32_t>(STRIP, height - y);
		const uint64_t t0 = svcGetSystemTick(), read = times.read;
		if (fast) {
			if (!reader.rows((int)n, rows)) {
				error = "damaged PNG file";
				return nullptr;
			}
		} else {
			for (uint32_t i = 0; i < n; i++) png_read_row(png, (png_bytep)&rows[(size_t)i * width], nullptr);
		}
		const uint64_t t1 = svcGetSystemTick();
		times.decode += t1 - t0 - (times.read - read);
		if (direct) sink->rows((int)y, (int)n, rows);
		const uint64_t t2 = svcGetSystemTick();
		times.upload += t2 - t1;
		if (!packing) continue;
		try {
			image->strips.push_back(pack(rows, (size_t)n * width, ownRows != nullptr));
			bytes += image->strips.back().block.size;
			if (ownRows && bytes > maxBytes) throw std::bad_alloc();
			times.pack += svcGetSystemTick() - t2;
			packing = !direct || sink->keep(bytes);
		} catch (const std::bad_alloc &) {
			if (!direct && !ownRows && allowGaps) {
				image->strips.push_back(Strip());
				gaps++;
				continue;
			}
			packing = false;
			full = !direct;
		}
		if (!packing) std::vector<Strip>().swap(image->strips);
	}
	if (!fast) png_destroy_read_struct(&png, &info, nullptr);
	times.images++;
	image->gaps = gaps;
	if (gaps) fprintf(stderr, "out of memory: %d of %d strips of an image left out\n", gaps, (int)image->strips.size());
	if (full) {
		error = "Out of memory";
		return nullptr;
	}
	return image;
}

std::shared_ptr<PackedImage> PackedImage::fromPixels(const uint32_t *pixels, int width, int height, bool heapOnly) {
	auto image = std::make_shared<PackedImage>();
	image->w = width;
	image->h = height;
	image->strips.reserve((height + STRIP - 1) / STRIP);
	for (int y = 0; y < height; y += STRIP)
		image->strips.push_back(pack(pixels + (size_t)y * width, (size_t)std::min(STRIP, height - y) * width, heapOnly));
	return image;
}

std::shared_ptr<PackedImage> PackedImage::mapped(uint32_t (*change)(uint32_t, float), float by) const {
	auto image = std::make_shared<PackedImage>();
	image->w = w;
	image->h = h;
	image->strips.resize(strips.size());
	// the last colors changed: an image repeats its own
	struct Changed {
		uint32_t from, to;
	};
	std::vector<Changed> known(1024, Changed{0, change(0, by)});
	for (size_t i = 0; i < strips.size(); i++) {
		const Strip &from = strips[i];
		Strip &to = image->strips[i];
		to.kind = from.kind;
		to.color = change(from.color, by);
		if (from.kind == Strip::ONE_COLOR) continue;
		to.block.allocate(from.block.size, from.kind == Strip::PIXELS, false);
		memcpy(to.block.data, from.block.data, from.block.size);
		uint32_t *colors = (uint32_t *)to.block.data;
		const size_t count = from.kind == Strip::PALETTE ? 256 : from.block.size / 4;
		for (size_t k = 0; k < count; k++) {
			const uint32_t color = colors[k];
			Changed &c = known[(color * 2654435761u) >> 22];
			if (c.from != color) c = {color, change(color, by)};
			colors[k] = c.to;
		}
	}
	return image;
}

size_t PackedImage::bytes() const {
	size_t sum = 0;
	for (const Strip &s : strips) sum += s.block.size;
	return sum;
}

bool PackedImage::mayHide(int y) const {
	const Strip &s = strips[y / STRIP];
	if (s.kind == Strip::ONE_COLOR) return !(s.color >> 24);
	if (s.kind == Strip::PIXELS) return true;
	// colors that the strip does not use are 0 and come last: one of them is not a hidden pixel
	const uint32_t *colors = (const uint32_t *)s.block.data;
	int used = 256;
	while (used > 0 && !colors[used - 1]) used--;
	for (int i = 0; i < used; i++)
		if (!(colors[i] >> 24)) return true;
	if (used == 256) return false;
	const uint8_t *index = s.block.data + 256 * 4; // 0 may also be a color of the image, the last one
	return memchr(index, used, s.block.size - 256 * 4) != nullptr;
}

void PackedImage::copyRow(int x, int y, int count, uint32_t *out) const {
	const Strip &s = strips[y / STRIP];
	const size_t at = (size_t)(y % STRIP) * w + x;
	const uint32_t *colors = (const uint32_t *)s.block.data;
	if (s.kind == Strip::ONE_COLOR) {
		std::fill(out, out + count, s.color);
	} else if (s.kind == Strip::PIXELS) {
		memcpy(out, colors + at, (size_t)count * 4);
	} else {
		const uint8_t *index = s.block.data + 256 * 4 + at;
		// four pixels at a time: in most images they often are the same as the four before
		uint32_t last = 0, a = colors[0], b = a, c = a, d = a;
		int i = 0;
		for (; i + 4 <= count; i += 4) {
			uint32_t four;
			memcpy(&four, index + i, 4);
			if (four != last) {
				last = four;
				a = colors[four & 255], b = colors[four >> 8 & 255], c = colors[four >> 16 & 255], d = colors[four >> 24];
			}
			out[i] = a, out[i + 1] = b, out[i + 2] = c, out[i + 3] = d;
		}
		for (; i < count; i++) out[i] = colors[index[i]];
	}
}
