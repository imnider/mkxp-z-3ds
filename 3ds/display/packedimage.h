// SPDX-License-Identifier: GPL-2.0-or-later
// packedimage.h: an image kept in main memory with one byte per pixel where its colors allow it.
//
// Tilesets are taller than a texture can be, so they stay in main memory: 256x16064 pixels take
// 16 MB as RGBA, in one block, which a game that has been running for a while no longer has. Here
// every STRIP rows have their own palette of up to 256 colors and their own small block (a strip
// with more colors stays RGBA). No color changes. PNG files are packed while they are read, so the
// RGBA image never exists as a whole.
#ifndef PACKEDIMAGE_H
#define PACKEDIMAGE_H

#include <SDL_rwops.h>
#include <stdint.h>

#include <memory>
#include <string>
#include <vector>

class PackedImage {
public:
	static const int STRIP = 32;

	// Packs a PNG file if it is over maxSize in width or height. Null, with ops back at the start,
	// if it is smaller, not a PNG or interlaced; null with an error if it cannot be read.
	static std::shared_ptr<PackedImage> load(SDL_RWops &ops, int maxSize, std::string &error);

	// Packs pixels that are already in memory. Throws std::bad_alloc.
	static std::shared_ptr<PackedImage> fromPixels(const uint32_t *pixels, int width, int height);

	size_t bytes() const;
	int width() const { return w; }
	int height() const { return h; }

	// Copies count pixels (RGBA bytes) from (x, y). The range must be inside the image.
	void copyRow(int x, int y, int count, uint32_t *out) const;

private:
	struct Strip {
		std::vector<uint32_t> colors; // the palette, or the pixels when index is empty
		std::vector<uint8_t> index;
	};

	static Strip pack(const uint32_t *pixels, size_t count);

	int w = 0, h = 0;
	std::vector<Strip> strips;
};

#endif
