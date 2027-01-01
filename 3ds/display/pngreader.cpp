// SPDX-License-Identifier: GPL-2.0-or-later
// pngreader.cpp: see pngreader.h.
#include "pngreader.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>

namespace {
const size_t INPUT_BYTES = 16 * 1024;

uint32_t bigEndian(const uint8_t *b) {
	return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
}

// memcpy of four bytes: one instruction, also unaligned
inline uint32_t load(const uint8_t *p) {
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}
inline void store(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

// Four additions of bytes at once
inline uint32_t add(uint32_t a, uint32_t b) {
#if defined(__arm__) && defined(__ARM_FEATURE_SIMD32)
	uint32_t r;
	__asm__("uadd8 %0, %1, %2" : "=r"(r) : "r"(a), "r"(b) : "cc");
	return r;
#else
	return ((a & 0x7f7f7f7fu) + (b & 0x7f7f7f7fu)) ^ ((a ^ b) & 0x80808080u);
#endif
}

// Four averages of bytes at once, rounded down
inline uint32_t average(uint32_t a, uint32_t b) {
	return (a & b) + (((a ^ b) & 0xfefefefeu) >> 1);
}

inline uint8_t paeth(int a, int b, int c) {
	const int p = b - c, q = a - c;
	const int pa = abs(p), pb = abs(q), pc = abs(p + q);
	return (uint8_t)(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}
} // namespace

PngReader::~PngReader() {
	if (zReady) inflateEnd(&z);
}

bool PngReader::skip(size_t size) {
	while (size) {
		const size_t n = std::min(size, input.size());
		if (!take(input.data(), n)) return false;
		size -= n;
	}
	return true;
}

bool PngReader::open() {
	static const uint8_t SIGNATURE[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
	uint8_t head[33]; // signature, IHDR with its length, type and CRC
	if (!take(head, sizeof head) || memcmp(head, SIGNATURE, 8) || memcmp(head + 12, "IHDR", 4) ||
	    bigEndian(head + 8) != 13)
		return false;
	const uint32_t width = bigEndian(head + 16), height = bigEndian(head + 20);
	depth = head[24];
	type = head[25];
	if (!width || !height || width > 32768 || height > 1u << 20 || head[26] || head[27] || head[28]) return false;
	w = (int)width;
	h = (int)height;
	size_t channels;
	switch (type) {
	case 0: channels = 1; break;
	case 2: channels = 3; break;
	case 3: channels = 1; break;
	case 4: channels = 2; break;
	case 6: channels = 4; break;
	default: return false;
	}
	if (depth != 8 && !(type == 3 && (depth == 1 || depth == 2 || depth == 4))) return false;
	rowBytes = ((size_t)w * channels * depth + 7) / 8;
	pixelBytes = channels;
	input.resize(INPUT_BYTES);

	for (int i = 0; i < 256; i++) store((uint8_t *)&palette[i], 0);
	bool colors = false;
	for (;;) {
		uint8_t chunk[8];
		if (!take(chunk, 8)) return false;
		const uint32_t size = bigEndian(chunk);
		if (!memcmp(chunk + 4, "IDAT", 4)) {
			left = size;
			break;
		}
		if (!memcmp(chunk + 4, "PLTE", 4)) {
			if (size % 3 || size > 768 || !take(input.data(), size)) return false;
			for (uint32_t i = 0; i < size / 3; i++) {
				const uint8_t rgba[4] = {input[i * 3], input[i * 3 + 1], input[i * 3 + 2], 255};
				memcpy(&palette[i], rgba, 4);
			}
			// libpng gives black for colors that the palette does not have
			const uint8_t black[4] = {0, 0, 0, 255};
			for (uint32_t i = size / 3; i < 256; i++) memcpy(&palette[i], black, 4);
			colors = true;
		} else if (!memcmp(chunk + 4, "tRNS", 4)) {
			if (type != 3 || !colors || size > 256 || !take(input.data(), size)) return false;
			for (uint32_t i = 0; i < size; i++) ((uint8_t *)&palette[i])[3] = input[i];
		} else if (!memcmp(chunk + 4, "IEND", 4) || size > 1u << 24 || !skip(size)) {
			return false;
		}
		if (!take(chunk, 4)) return false; // CRC
	}
	if (type == 3 && !colors) return false;

	// The two bytes of the zlib header, then the data alone: no sum of everything that comes out
	uint8_t zlib[2];
	for (uint8_t &b : zlib) {
		while (!left)
			if (!nextData()) return false;
		if (!take(&b, 1)) return false;
		left--;
	}
	if ((zlib[0] & 15) != 8 || (zlib[0] >> 4) > 7 || (zlib[0] << 8 | zlib[1]) % 31 || zlib[1] & 32) return false;
	if (inflateInit2(&z, -15) != Z_OK) return false;
	zReady = true;
	above.assign(rowBytes, 0);
	return true;
}

// After one IDAT: on to the next. Skips its CRC first.
bool PngReader::nextData() {
	uint8_t chunk[12];
	if (noMore || !take(chunk, 12) || memcmp(chunk + 8, "IDAT", 4)) {
		noMore = true;
		return false;
	}
	left = bigEndian(chunk + 4);
	return true;
}

bool PngReader::inflateTo(uint8_t *to, size_t size) {
	z.next_out = to;
	z.avail_out = (uInt)size;
	while (z.avail_out) {
		if (!z.avail_in) {
			while (!left)
				if (!nextData()) return false;
			const size_t n = std::min<size_t>(left, input.size());
			if (!take(input.data(), n)) return false;
			left -= (uint32_t)n;
			z.next_in = input.data();
			z.avail_in = (uInt)n;
		}
		const int result = inflate(&z, Z_NO_FLUSH);
		if (result == Z_STREAM_END) return !z.avail_out;
		if (result != Z_OK) return false;
	}
	return true;
}

bool PngReader::unfilter(int filter, uint8_t *row) {
	const uint8_t *up = above.data();
	const size_t n = rowBytes, step = pixelBytes;
	size_t i = 0;
	switch (filter) {
	case 0: return true;
	case 1:
		if (step == 4) {
			uint32_t left = 0;
			for (; i < n; i += 4) store(row + i, left = add(left, load(row + i)));
		} else {
			for (i = step; i < n; i++) row[i] += row[i - step];
		}
		return true;
	case 2:
		for (; i + 4 <= n; i += 4) store(row + i, add(load(row + i), load(up + i)));
		for (; i < n; i++) row[i] += up[i];
		return true;
	case 3:
		if (step == 4) {
			uint32_t left = 0;
			for (; i < n; i += 4) store(row + i, left = add(load(row + i), average(left, load(up + i))));
		} else {
			for (; i < n; i++) row[i] += ((i >= step ? row[i - step] : 0) + up[i]) >> 1;
		}
		return true;
	case 4:
		for (; i < step && i < n; i++) row[i] += up[i];
		if (step == 4) {
			for (; i < n; i += 4) {
				// where nothing changes, as in the empty parts of most images
				const uint32_t a = load(row + i - 4), b = load(up + i), c = load(up + i - 4);
				if (b == c) store(row + i, add(load(row + i), a));
				else if (a == c) store(row + i, add(load(row + i), b));
				else
					for (size_t k = i; k < i + 4; k++) row[k] += paeth(row[k - 4], up[k], up[k - 4]);
			}
		} else {
			for (; i < n; i++) row[i] += paeth(row[i - step], up[i], up[i - step]);
		}
		return true;
	}
	return false;
}

void PngReader::expand(const uint8_t *row, uint32_t *out) const {
	uint8_t *to = (uint8_t *)out;
	switch (type) {
	case 6: memcpy(out, row, rowBytes); break;
	case 2:
		for (int x = 0; x < w; x++, row += 3, to += 4) {
			to[0] = row[0];
			to[1] = row[1];
			to[2] = row[2];
			to[3] = 255;
		}
		break;
	case 0:
		for (int x = 0; x < w; x++, to += 4) {
			to[0] = to[1] = to[2] = row[x];
			to[3] = 255;
		}
		break;
	case 4:
		for (int x = 0; x < w; x++, to += 4) {
			to[0] = to[1] = to[2] = row[x * 2];
			to[3] = row[x * 2 + 1];
		}
		break;
	case 3:
		if (depth == 8) {
			for (int x = 0; x < w; x++) out[x] = palette[row[x]];
		} else {
			const int mask = (1 << depth) - 1;
			for (int x = 0; x < w; x++) {
				const int bit = x * depth;
				out[x] = palette[row[bit >> 3] >> (8 - depth - (bit & 7)) & mask];
			}
		}
		break;
	}
}

bool PngReader::rows(int count, uint32_t *out) {
	// zlib is fast while it has room for 258 bytes more, so several rows at once; but no large block, and
	// nothing that leaves the processor's cache
	const size_t RAW_BYTES = 32 * 1024;
	const size_t stride = rowBytes + 1;
	const int batch = (int)std::max<size_t>(1, RAW_BYTES / stride);
	if (raw.empty()) raw.resize(stride * std::min(batch, h));
	while (count > 0) {
		const int n = std::min(std::min(count, batch), h);
		if (!inflateTo(raw.data(), stride * n)) return false;
		for (int y = 0; y < n; y++, out += w) {
			uint8_t *line = raw.data() + stride * y;
			if (!unfilter(line[0], line + 1)) return false;
			memcpy(above.data(), line + 1, rowBytes);
			expand(line + 1, out);
		}
		count -= n;
	}
	return true;
}
