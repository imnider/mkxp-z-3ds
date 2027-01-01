// SPDX-License-Identifier: GPL-2.0-or-later
// filecache.h: copies of a game's small files in one file that stays open.
//
// The 3DS opens a file by going through its folder from the start: 4 ms with 40 files in it, 84 with 834,
// and every time again. Reading a part of a file that is already open takes 5 to 9 (New 2DS XL, see
// apps/sdbench in the main repository). So each small file is copied here when the game first uses it, from the bytes
// that were just read.
//
// BASE.pak holds the files one after the other, BASE.idx where each one is, with a checksum of both. What
// was not written whole (the console was turned off) fails its check and is read from the game again.
// Deleting the two files is always safe.
//
// Not safe for several threads on its own: see filesystem.cpp.
#ifndef FILECACHE_H
#define FILECACHE_H

#include <stddef.h>
#include <stdint.h>

#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class FileCache {
public:
	typedef std::shared_ptr<std::vector<uint8_t>> Bytes;

	static const size_t MAX_FILE = 512 * 1024;

	FileCache() {}
	~FileCache() { close(); }
	FileCache(const FileCache &) = delete;
	FileCache &operator=(const FileCache &) = delete;

	// Creates the files if they do not exist. False if that is not possible: then nothing is kept.
	bool open(const std::string &base);
	void close();
	bool isOpen() const { return pak >= 0; }

	// The game's folder has this file with this size. Nothing is given out before that: a copy of another
	// size is from an older version of the game. (A change that keeps the size is not noticed.)
	void seen(const std::string &name, uint64_t size);
	// The file is being written: its copy is old.
	void forget(const std::string &name);

	// The whole file, or null.
	Bytes get(const std::string &name);

	// Keeps a file, later: step() writes it. Ignored if it is too large or too many are waiting.
	void add(const std::string &name, const Bytes &bytes);
	bool waiting() const { return !queue.empty(); }
	// Writes the next part, at most PART bytes. False when nothing is left to write.
	bool step();

private:
	static const size_t PART = 16 * 1024;
	static const size_t MAX_WAITING = 1536 * 1024;
	static const uint32_t MAX_PAK = 256u << 20;

	struct Entry {
		uint32_t offset, size, crc;
		bool seen;
	};
	struct Waiting {
		std::string name;
		Bytes bytes;
	};
	void load();
	void stopWriting();

	int pak = -1, idx = -1;
	uint32_t pakEnd = 0, idxEnd = 0;
	std::unordered_map<std::string, Entry> entries;
	std::deque<Waiting> queue;
	size_t queued = 0, written = 0; // bytes waiting; of the first one, already in the file
	bool readOnly = false;
};

#endif
