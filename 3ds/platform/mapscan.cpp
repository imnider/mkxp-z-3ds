// SPDX-License-Identifier: GPL-2.0-or-later
// mapscan.cpp: see mapscan.h. The format is Ruby's Marshal 4.8 (doc/marshal.rdoc).
#include "mapscan.h"

#include <string.h>

#include <algorithm>

namespace {
class Scanner {
public:
	Scanner(const uint8_t *data, size_t size, MapScan &out) : p(data), end(data + size), out(out) {}

	bool run() {
		if (end - p < 2 || p[0] != 4 || p[1] != 8) return false;
		p += 2;
		return value(0, nullptr) && out.tileset > 0;
	}

private:
	static const int MAX_DEPTH = 64; // maps need about 12; the thread has a small stack

	struct Text {
		const char *start = nullptr;
		size_t size = 0;
		bool is(const char *other) const { return size == strlen(other) && !memcmp(start, other, size); }
	};
	struct Found {
		Text text;
		long number = 0;
		bool hasNumber = false;
	};

	const uint8_t *p, *const end;
	MapScan &out;
	std::vector<Text> symbols;

	bool integer(long &n) {
		if (p == end) return false;
		const int c = (int8_t)*p++;
		if (c == 0) n = 0;
		else if (c > 4) n = c - 5;
		else if (c < -4) n = c + 5;
		else {
			const int bytes = c < 0 ? -c : c;
			if (end - p < bytes) return false;
			uint32_t v = c < 0 ? ~0u : 0;
			for (int i = 0; i < bytes; i++) v = (v & ~(0xFFu << (8 * i))) | (uint32_t)p[i] << (8 * i);
			p += bytes;
			n = (int32_t)v;
		}
		return true;
	}

	bool count(long &n) { return integer(n) && n >= 0; }

	bool text(Text &t) {
		long n;
		if (!count(n) || n > end - p) return false;
		t.start = (const char *)p;
		t.size = (size_t)n;
		p += n;
		return true;
	}

	bool symbol(Text &t) {
		if (p == end) return false;
		const uint8_t type = *p++;
		if (type == ':') {
			if (!text(t)) return false;
			symbols.push_back(t);
			return true;
		}
		if (type == ';') {
			long n;
			if (!count(n) || (size_t)n >= symbols.size()) return false;
			t = symbols[n];
			return true;
		}
		// one with an encoding
		if (type != 'I' || p == end || *p != ':' || !symbol(t)) return false;
		long n;
		if (!count(n)) return false;
		while (n-- > 0) {
			Text name;
			if (!symbol(name) || !value(1, nullptr)) return false;
		}
		return true;
	}

	// pairs of a name and a value
	bool members(int depth) {
		long n;
		if (!count(n)) return false;
		while (n-- > 0) {
			Text name;
			if (!symbol(name)) return false;
			const bool character = name.is("@character_name"), tileset = name.is("@tileset_id");
			Found found;
			if (!value(depth, character || tileset ? &found : nullptr)) return false;
			if (character && found.text.size) {
				const std::string s(found.text.start, found.text.size);
				if (std::find(out.characters.begin(), out.characters.end(), s) == out.characters.end()) out.characters.push_back(s);
			}
			if (tileset && found.hasNumber) out.tileset = (int)found.number;
		}
		return true;
	}

	bool values(long n, int depth) {
		while (n-- > 0)
			if (!value(depth, nullptr)) return false;
		return true;
	}

	bool value(int depth, Found *found) {
		if (p == end || ++depth > MAX_DEPTH) return false;
		long n;
		Text t;
		switch (*p) {
		case ':':
		case ';': return symbol(t);
		}
		switch (*p++) {
		case '0':
		case 'T':
		case 'F': return true;
		case 'i':
			if (!integer(n)) return false;
			if (found) found->number = n, found->hasNumber = true;
			return true;
		case '@': return count(n); // an object seen before. Its text is not looked up: RPG Maker writes each name whole
		case '"':
			if (!text(t)) return false;
			if (found) found->text = t;
			return true;
		case 'f':
		case 'c':
		case 'm':
		case 'M': return text(t);
		case '/':
			if (!text(t) || p == end) return false;
			p++;
			return true;
		case 'l':
			if (p == end) return false;
			p++; // sign
			if (!count(n) || n > (end - p) / 2) return false;
			p += n * 2;
			return true;
		case 'I': return value(depth, found) && members(depth);
		case '[': return count(n) && values(n, depth);
		case '{': return count(n) && values(n, depth) && values(n, depth);
		case '}': return count(n) && values(n, depth) && values(n, depth) && value(depth, nullptr);
		case 'o':
		case 'S': return symbol(t) && members(depth);
		case 'u': return symbol(t) && text(t);
		case 'U':
		case 'C':
		case 'e': return symbol(t) && value(depth, found);
		}
		return false;
	}
};
} // namespace

bool scanMap(const uint8_t *data, size_t size, MapScan &out) {
	out = MapScan();
	return Scanner(data, size, out).run();
}
