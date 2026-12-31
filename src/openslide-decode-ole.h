/*
 *  OpenSlide, a library for reading whole slide image files
 *
 *  Copyright (c) 2026 Kevin Teng
 *  All rights reserved.
 *
 *  OpenSlide is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU Lesser General Public License as
 *  published by the Free Software Foundation, version 2.1.
 *
 *  OpenSlide is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 *  GNU Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with OpenSlide. If not, see
 *  <http://www.gnu.org/licenses/>.
 *
 */

#pragma once

#include "openslide-private.h"

#include <stdint.h>
#include <glib.h>

/* Read-only support for OLE compound files (MS-CFB) */

struct _openslide_ole;

struct _openslide_ole *_openslide_ole_open(struct _openslide_file *f,
                                           GError **err);

void _openslide_ole_close(struct _openslide_ole *ole);

typedef struct _openslide_ole _openslide_ole;
G_DEFINE_AUTOPTR_CLEANUP_FUNC(_openslide_ole, _openslide_ole_close)

// Find a stream by its path, such as "storage/stream".
bool _openslide_ole_find(struct _openslide_ole *ole, const char *path,
                         int64_t *start, int64_t *length);

// Read a stream returned by _openslide_ole_find(), plus a terminating zero
// byte.  Thread-safe if each thread has its own file handle.
uint8_t *_openslide_ole_read(struct _openslide_ole *ole,
                             struct _openslide_file *f,
                             int64_t start, int64_t length,
                             GError **err);
