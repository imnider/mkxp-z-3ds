// SPDX-License-Identifier: GPL-2.0-or-later
// packedimage.h: an image kept in main memory with one byte per pixel where its colors allow it.
//
// An RGBA image needs one block for all its pixels: 2 MB for an attack animation, 16 MB for a tileset
// (taller than a texture can be, so it stays in main memory). A game that has been running for a while
// no longer has such blocks. Here every STRIP rows have their own palette of up to 256
// colors and their own small block (a strip with more colors stays RGBA). No color changes. PNG files are
// packed while they are read, so the RGBA image never exists as a whole.
#ifndef PACKEDIMAGE_H
#define PACKEDIMAGE_H

#include <SDL_rwops.h>
#include <stdint.h>

#include <memory>
#include <utility>
#include <string>
#include <vector>

class PackedImage {
public:
	static const int STRIP = 32;

	// Takes the rows of an image while it is read. Packing does not help images with many colors, so
	// those that fit in a texture go straight there.
	struct Sink {
		virtual ~Sink() {}
		// False if this size is not wanted: the image is then only packed.
		virtual bool begin(int width, int height) = 0;
		virtual void rows(int y, int count, const uint32_t *pixels) = 0;
		// Whether to go on packing for later use, with this many bytes so far.
		virtual bool keep(size_t bytes) = 0;
	};

	// Where the time of load() goes, in system ticks, added up since the program started. memory: asking
	// how much is free. open, close: any file the game loads by name. begin: the
	// PNG header. texture: getting one. keep: adding the image to those kept.
	struct Times {
		uint64_t open = 0, close = 0, begin = 0, texture = 0, read = 0, decode = 0, upload = 0, pack = 0, memory = 0, keep = 0;
		uint32_t images = 0, cached = 0; // cached: any file, see filecache.h
	};
	// Adds the time of a block to one of them
	struct Timer {
		uint64_t &sum;
		const uint64_t start;
		explicit Timer(uint64_t &sum);
		~Timer();
	};
	static thread_local Times times; // of the thread that asks

	// Packs a PNG file. Null, with ops back at the start, if it is not a PNG or interlaced; null with
	// an error if it cannot be read. With a sink that takes the image, the result may have no pixels:
	// see complete().
	static std::shared_ptr<PackedImage> load(SDL_RWops &ops, std::string &error, Sink *sink = nullptr);
	// The same on another thread, without touching anything of the RGSS thread: only heap, and no image wider
	// than a texture or that takes more than maxBytes. Null if it was not possible.
	static std::shared_ptr<PackedImage> loadApart(SDL_RWops &ops, size_t maxBytes);
	bool complete() const { return h == 0 || !strips.empty(); }
	// Whether rows are missing (allowGaps): not to be used again, there may be memory next time.
	bool hasGaps() const { return gaps > 0; }

	// Packs pixels that are already in memory. Throws std::bad_alloc. heapOnly: never in linear memory.
	static std::shared_ptr<PackedImage> fromPixels(const uint32_t *pixels, int width, int height, bool heapOnly = false);

	// A copy with every color changed. Throws std::bad_alloc.
	std::shared_ptr<PackedImage> mapped(uint32_t (*change)(uint32_t color, float by), float by) const;

	// Last resort of load(): rows that fit nowhere become transparent instead of an error, so that a
	// missing effect does not close the game.
	static bool allowGaps;

	// STRIP rows of up to 1024 pixels, for moving images around without a block of memory. Only for the
	// RGSS thread, and only until the next call that loads or uploads an image.
	static uint32_t *rowBuffer();

	size_t bytes() const;
	// Moves all pixels to one block of linear memory, if that leaves `reserve` bytes of it free.
	bool moveToLinear(size_t reserve);
	bool inLinear() const { return whole.data != nullptr; }
	int width() const { return w; }
	int height() const { return h; }

	// Whether the STRIP rows from y (a multiple of STRIP) may have pixels that cannot be seen.
	bool mayHide(int y) const;
	// Copies count pixels (RGBA bytes) from (x, y). The range must be inside the image.
	void copyRow(int x, int y, int count, uint32_t *out) const;

private:
	// Memory for one strip: the heap, or linear memory when the heap has no room or the pixels are many
	// and the textures leave enough.
	struct Block {
		uint8_t *data = nullptr;
		size_t size = 0;
		bool linear = false;
		bool part = false; // of `whole`: not freed on its own
		Block() {}
		Block(Block &&o) noexcept { *this = std::move(o); }
		Block &operator=(Block &&o) noexcept;
		~Block() { reset(); }
		void reset();
		void allocate(size_t bytes, bool preferLinear, bool heapOnly); // throws std::bad_alloc
	};
	struct Strip {
		enum Kind : uint8_t { ONE_COLOR, PALETTE, PIXELS } kind = ONE_COLOR;
		uint32_t color = 0; // ONE_COLOR
		Block block;        // PALETTE: 256 colors, then a byte per pixel. PIXELS: RGBA
	};

	static std::shared_ptr<PackedImage> load(SDL_RWops &ops, std::string &error, Sink *sink, uint32_t *ownRows, size_t maxBytes);
	static Strip pack(const uint32_t *pixels, size_t count, bool heapOnly);

	int w = 0, h = 0;
	int gaps = 0;
	Block whole; // see moveToLinear
	std::vector<Strip> strips;
};

#endif
