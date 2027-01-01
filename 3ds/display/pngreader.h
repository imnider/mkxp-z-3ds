// SPDX-License-Identifier: GPL-2.0-or-later
// pngreader.h: reads the usual PNG files faster than libpng, a few rows at a time.
//
// libpng copies every row several times, works byte by byte and sums all decompressed data. Here zlib
// writes many rows at once and each goes straight to its place, four bytes at a time. Left to libpng:
// interlaced files, 16 bits per channel, and a transparent color in an image without palette.
#ifndef PNGREADER_H
#define PNGREADER_H

#include <stddef.h>
#include <stdint.h>
#include <zlib.h>

#include <vector>

class PngReader {
public:
	// Returns the bytes read, less than size only at the end.
	typedef size_t (*Read)(void *from, void *to, size_t size);

	PngReader(Read read, void *from) : read(read), from(from) {}
	~PngReader();
	PngReader(const PngReader &) = delete;
	PngReader &operator=(const PngReader &) = delete;

	// Reads up to the pixels. False if this is not a file for this class or it is damaged.
	bool open();
	int width() const { return w; }
	int height() const { return h; }

	// The next count rows (RGBA bytes). False if the file is damaged.
	bool rows(int count, uint32_t *out);

private:
	bool take(void *to, size_t size) { return read(from, to, size) == size; }
	bool skip(size_t size);
	bool nextData();
	bool inflateTo(uint8_t *to, size_t size);
	bool unfilter(int filter, uint8_t *row);
	void expand(const uint8_t *row, uint32_t *out) const;

	Read read;
	void *from;
	int w = 0, h = 0, depth = 0, type = 0;
	size_t rowBytes = 0, pixelBytes = 0; // pixelBytes: at least 1
	uint32_t palette[256];
	uint32_t left = 0;   // of this IDAT
	bool noMore = false; // no IDAT follows
	z_stream z = {};
	bool zReady = false;
	std::vector<uint8_t> input, raw, above;
};

#endif
