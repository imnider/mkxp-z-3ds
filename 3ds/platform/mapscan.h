// SPDX-License-Identifier: GPL-2.0-or-later
// mapscan.h: what a map of RPG Maker XP will show, without Ruby.
//
// To read the images of a map before the player enters it, their names are needed, and Marshal.load of the map would
// stop the game for 11 to 47 ms (New 2DS XL). This goes through the file's bytes instead, on any thread.
#ifndef MAPSCAN_H
#define MAPSCAN_H

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

struct MapScan {
	int tileset = 0;                     // its number in Tilesets.rxdata
	std::vector<std::string> characters; // of all pages of all events, each name once
};

// False if it is not a map, or is damaged.
bool scanMap(const uint8_t *data, size_t size, MapScan &out);

#endif
