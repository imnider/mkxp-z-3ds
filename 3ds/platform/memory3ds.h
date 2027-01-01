// SPDX-License-Identifier: GPL-2.0-or-later
// mkxp-z-3ds: see memory3ds.cpp.
#pragma once

#include <stddef.h>

// What the heap can still give: free blocks and the part malloc has not claimed yet. Cheap to ask, and
// right to within a few KiB. Only for the game's thread.
size_t heapFreeBytes();
