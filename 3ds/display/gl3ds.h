// SPDX-License-Identifier: GPL-2.0-or-later
// mkxp-z-3ds: entry points of the 3DS GL implementation (gl3ds.cpp) besides the `gl` table.
#ifndef GL3DS_H
#define GL3DS_H

#include <string>

// What mkxp-z takes for the window: twice the top screen, see initC3D in gl3ds.cpp
enum { GL3DS_SCREEN_W = 800, GL3DS_SCREEN_H = 480 };

// Ends the frame: shows what was drawn into framebuffer 0 on the top screen. Called by
// Graphics where the desktop build calls SDL_GL_SwapWindow (hook in src/display/graphics.cpp).
void gl3dsPresent();

// Called by the main thread after every aptMainLoop(): resumes rendering paused for HOME or sleep
// mode (gl3ds.cpp, gpuLock).
void gl3dsAptResumed();
// Called by the main thread when the system asks the app to close, before rendering resumes:
// draws, clears and presents submit nothing from then on.
void gl3dsCloseRequested();
// Called by the main thread once the RGSS thread has stopped, before gfxExit: waits up to 2 s for
// the GPU, then ends citro3d (C3D_Fini: its GPU command queue, VBlank callbacks and APT hook), so
// the next app finds the GPU as the system expects. False if the GPU did not finish in time
// (citro3d is then left as it is). Nothing renders afterwards.
bool gl3dsShutdown();
// Texture memory known to gl3ds, for the frame profile (KiB, count).
void gl3dsTextureStats(unsigned *linearKb, unsigned *vramKb, unsigned *count, unsigned *deadKb);

// Fills the bound texture with an image, a few rows at a time.
class PackedImage;
void gl3dsUploadPacked(const PackedImage &image);
// The same in steps, for an image that is being read. The texture must stay bound.
void gl3dsUploadBegin(int width, int height);
void gl3dsUploadRows(int y, int width, int count, const uint32_t *pixels);

// Changes a part (RGBA) of the bound texture that no frame of the last few has shown. Without that promise,
// glTexSubImage2D must copy a texture that the GPU may still be reading: 30 ms for a page of map tiles.
void gl3dsUploadUnseen(int x, int y, int width, int height, const void *pixels);

// Gives back the memory of textures that are deleted but that the GPU may still be reading, and of images
// kept for speed. False if there was nothing. Only for the RGSS thread.
bool gl3dsFreeUnused();

// Whether a texture for a bitmap of this size can be drawn into: it must fit in one bank of VRAM.
bool gl3dsCanDrawInto(int width, int height);

// What the heap can still give, in bytes (in pieces).
size_t gl3dsHeapFree(bool recount = true);

// Textures by size in memory, for diagnosis: "1024x1024 2, 512x512 9 (VRAM 1), ...", largest first.
std::string gl3dsTextureSizes();

// False when there was no memory for the texture's pixels.
bool gl3dsTextureReady(unsigned name);

#endif
