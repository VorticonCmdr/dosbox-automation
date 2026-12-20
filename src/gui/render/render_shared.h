// SPDX-FileCopyrightText: 2026 The DOSBox Staging Team
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef DOSBOX_RENDER_SHARED_H
#define DOSBOX_RENDER_SHARED_H

#include <cstdint>

#include "misc/rendered_image.h"

void RENDER_UpdateSharedFrame(const RenderedImage& image);
RenderedImage RENDER_GetSharedFrame();
bool RENDER_HasSharedFrame();

// FNV-1a over everything that decides what `image` looks like: its
// dimensions, pixel format, the palette if it is indexed, and the
// visible pixels of every row. Safe on any thread, the image is only
// read.
uint64_t RENDER_HashImage(const RenderedImage& image);

// RENDER_HashImage of the shared frame, computed once in
// RENDER_UpdateSharedFrame (where the mutex and the source buffer are
// already held) rather than by every caller that only wants to know if
// the frame changed.
uint64_t RENDER_GetSharedFrameHash();

#endif // DOSBOX_RENDER_SHARED_H
