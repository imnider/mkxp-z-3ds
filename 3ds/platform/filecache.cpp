// SPDX-License-Identifier: GPL-2.0-or-later
// filecache.cpp: see filecache.h.
#include "filecache.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <new>

namespace {
const uint32_t MAGIC = 0x31435850; // "PXC1": another format needs another number

struct Record {
	uint32_t magic, offset, size, crc;
	uint32_t nameBytes;
	uint32_t check; // of everything above and the name
};

uint32_t checksum(const void *data, size_t size, uint32_t start = 0) {
	return (uint32_t)crc32(start, static_cast<const Bytef *>(data), (uInt)size);
}

uint32_t checkOf(const Record &r, const char *name) {
	return checksum(name, r.nameBytes, checksum(&r, offsetof(Record, check)));
}

bool readAll(int f, uint32_t at, void *to, size_t size) {
	if (lseek(f, (off_t)at, SEEK_SET) != (off_t)at) return false;
	uint8_t *p = static_cast<uint8_t *>(to);
	while (size) {
		const ssize_t n = read(f, p, size);
		if (n <= 0) return false;
		p += n;
		size -= (size_t)n;
	}
	return true;
}

bool writeAll(int f, uint32_t at, const void *from, size_t size) {
	return lseek(f, (off_t)at, SEEK_SET) == (off_t)at && write(f, from, size) == (ssize_t)size;
}
} // namespace

bool FileCache::open(const std::string &base) {
	close();
	pak = ::open((base + ".pak").c_str(), O_RDWR | O_CREAT, 0666);
	idx = ::open((base + ".idx").c_str(), O_RDWR | O_CREAT, 0666);
	if (pak < 0 || idx < 0) {
		close();
		return false;
	}
	try {
		load();
	} catch (const std::bad_alloc &) {
		close();
		return false;
	}
	return true;
}

void FileCache::close() {
	if (pak >= 0) ::close(pak);
	if (idx >= 0) ::close(idx);
	pak = idx = -1;
	entries.clear();
	queue.clear();
	queued = written = 0;
	pakEnd = idxEnd = 0;
	readOnly = false;
}

void FileCache::load() {
	const off_t pakSize = lseek(pak, 0, SEEK_END), idxSize = lseek(idx, 0, SEEK_END);
	if (pakSize < 0 || idxSize < 0 || pakSize > (off_t)(MAX_PAK * 2ull - 1) || idxSize > (16 << 20)) {
		stopWriting();
		return;
	}
	pakEnd = (uint32_t)pakSize;
	std::vector<char> all((size_t)idxSize);
	if (!all.empty() && !readAll(idx, 0, all.data(), all.size())) {
		stopWriting();
		return;
	}
	size_t at = 0;
	while (all.size() - at >= sizeof(Record)) {
		Record r;
		memcpy(&r, &all[at], sizeof r);
		const size_t room = all.size() - at - sizeof r;
		if (r.magic != MAGIC || r.nameBytes > room || r.nameBytes > 1024) break;
		const char *name = all.data() + at + sizeof r;
		if (r.check != checkOf(r, name)) break;
		// the index may have reached the card when the data did not
		if (r.size <= MAX_FILE && r.offset <= pakEnd && r.size <= pakEnd - r.offset)
			entries[std::string(name, r.nameBytes)] = Entry{r.offset, r.size, r.crc, false};
		at += sizeof r + r.nameBytes;
	}
	// what follows a damaged record is lost: new ones go over it
	idxEnd = (uint32_t)at;
	if (at < all.size() && ftruncate(idx, (off_t)at) != 0) stopWriting();
}

void FileCache::stopWriting() {
	readOnly = true;
	queue.clear();
	queued = written = 0;
}

void FileCache::seen(const std::string &name, uint64_t size) {
	auto it = entries.find(name);
	if (it == entries.end()) return;
	if (it->second.size == size) it->second.seen = true;
	else entries.erase(it);
}

void FileCache::forget(const std::string &name) {
	entries.erase(name);
	for (size_t i = queue.size(); i-- > 0;)
		if (queue[i].name == name) {
			queued -= queue[i].bytes->size();
			if (i == 0) written = 0;
			queue.erase(queue.begin() + i);
		}
}

FileCache::Bytes FileCache::get(const std::string &name) {
	if (!isOpen()) return nullptr;
	for (const Waiting &w : queue)
		if (w.name == name) return w.bytes;
	auto it = entries.find(name);
	if (it == entries.end() || !it->second.seen) return nullptr;
	const Entry e = it->second;
	try {
		Bytes bytes = std::make_shared<std::vector<uint8_t>>(e.size);
		if (readAll(pak, e.offset, bytes->data(), e.size) && checksum(bytes->data(), e.size) == e.crc) return bytes;
	} catch (const std::bad_alloc &) {
		return nullptr; // the copy is fine
	}
	entries.erase(it);
	return nullptr;
}

void FileCache::add(const std::string &name, const Bytes &bytes) {
	if (!isOpen() || readOnly || !bytes || bytes->empty() || bytes->size() > MAX_FILE) return;
	if (queued + bytes->size() > MAX_WAITING || pakEnd + queued + bytes->size() > MAX_PAK) return;
	for (const Waiting &w : queue)
		if (w.name == name) return;
	queue.push_back(Waiting{name, bytes});
	queued += bytes->size();
}

bool FileCache::step() {
	if (queue.empty()) return false;
	const Waiting &w = queue.front();
	const size_t size = w.bytes->size();
	if (written < size) {
		const size_t n = std::min(PART + 0, size - written);
		if (!writeAll(pak, pakEnd + (uint32_t)written, w.bytes->data() + written, n)) {
			stopWriting(); // most likely the card is full
			return false;
		}
		written += n;
		return true;
	}
	Record r = {MAGIC, pakEnd, (uint32_t)size, checksum(w.bytes->data(), size), (uint32_t)w.name.size(), 0};
	r.check = checkOf(r, w.name.data());
	std::vector<char> whole(sizeof r + w.name.size());
	memcpy(whole.data(), &r, sizeof r);
	memcpy(whole.data() + sizeof r, w.name.data(), w.name.size());
	if (!writeAll(idx, idxEnd, whole.data(), whole.size())) {
		stopWriting();
		return false;
	}
	idxEnd += (uint32_t)whole.size();
	entries[w.name] = Entry{pakEnd, r.size, r.crc, true};
	pakEnd += r.size;
	queued -= size;
	written = 0;
	queue.pop_front();
	if (queue.empty()) {
		fsync(pak);
		fsync(idx);
		return false;
	}
	return true;
}
