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

/*
 * OLE compound file support.  The file is divided into sectors.  The file
 * allocation table (FAT) has the next sector number for every sector.  Streams
 * shorter than a cutoff are instead stored in 64-byte sectors of the "mini
 * stream", which has its own allocation table.
 *
 * https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-cfb/
 */

#include "openslide-private.h"
#include "openslide-decode-ole.h"

#include <glib.h>
#include <string.h>

static const uint8_t MAGIC[] = {
  0xd0, 0xcf, 0x11, 0xe0, 0xa1, 0xb1, 0x1a, 0xe1
};

#define HEADER_SIZE 512
#define HEADER_FAT_ENTRIES 109
#define END_OF_CHAIN 0xfffffffe
#define NO_ENTRY 0xffffffff
#define DIR_ENTRY_SIZE 128
#define DIR_NAME_SIZE 64
#define TYPE_STORAGE 1
#define TYPE_STREAM 2
#define TYPE_ROOT 5
#define MINI_SECTOR_SIZE 64

struct _openslide_ole {
  int64_t file_size;
  int64_t sector_size;
  int64_t mini_cutoff;

  // uint32_t next sector numbers
  GArray *fat;
  uint8_t *mini_fat;
  int64_t mini_fat_len;

  uint8_t *mini_stream;
  int64_t mini_stream_size;

  // path -> struct stream
  GHashTable *streams;
};

struct stream {
  uint32_t start;
  int64_t length;
};

struct dir_node {
  uint32_t index;
  char *prefix;
};

static uint16_t get_uint16(const uint8_t *buf) {
  return buf[0] | buf[1] << 8;
}

static uint32_t get_uint32(const uint8_t *buf) {
  uint32_t value;
  memcpy(&value, buf, sizeof(value));
  return GUINT32_FROM_LE(value);
}

void _openslide_ole_close(struct _openslide_ole *ole) {
  g_array_free(ole->fat, true);
  g_free(ole->mini_fat);
  g_free(ole->mini_stream);
  g_hash_table_destroy(ole->streams);
  g_free(ole);
}

static bool read_sectors(struct _openslide_ole *ole,
                         struct _openslide_file *f,
                         int64_t sector, uint8_t *buf, int64_t length,
                         GError **err) {
  // the header takes up the space of one sector
  if (!_openslide_fseek(f, (sector + 1) * ole->sector_size, SEEK_SET, err) ||
      !_openslide_fread_exact(f, buf, length, err)) {
    g_prefix_error(err, "Reading OLE sector %"PRId64": ", sector);
    return false;
  }
  return true;
}

// Read a chain of sectors, plus a terminating zero byte
static uint8_t *read_chain(struct _openslide_ole *ole,
                           struct _openslide_file *f,
                           uint32_t sector, int64_t length,
                           GError **err) {
  // also prevents huge allocations
  if (length > ole->file_size) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "OLE stream is larger than the file");
    return NULL;
  }
  const uint32_t *fat = (const uint32_t *) (void *) ole->fat->data;
  g_autofree uint8_t *buf = g_malloc(length + 1);
  int64_t pos = 0;
  while (pos < length) {
    // combine consecutive sectors into one read
    int64_t first = sector;
    int64_t size = 0;
    do {
      if (sector >= ole->fat->len) {
        g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                    "Invalid OLE sector number %u", sector);
        return NULL;
      }
      size += ole->sector_size;
      sector = fat[sector];
    } while (pos + size < length &&
             sector == first + size / ole->sector_size);
    size = MIN(size, length - pos);
    if (!read_sectors(ole, f, first, buf + pos, size, err)) {
      return NULL;
    }
    pos += size;
  }
  buf[length] = 0;
  return g_steal_pointer(&buf);
}

static bool load_fat(struct _openslide_ole *ole, struct _openslide_file *f,
                     const uint8_t *header, GError **err) {
  int64_t fat_sectors = get_uint32(header + 44);
  if (fat_sectors > ole->file_size / ole->sector_size) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Invalid OLE allocation table size");
    return false;
  }

  // The sector numbers of the FAT are in the header, continued in a chain of
  // sectors.  Stop when we have all of them, because Motic MDS files don't
  // terminate the chain.
  int64_t per_sector = ole->sector_size / 4;
  g_autofree uint8_t *list = g_malloc(ole->sector_size);
  g_autofree uint8_t *fat = g_malloc(ole->sector_size);
  memcpy(list, header + 76, HEADER_FAT_ENTRIES * 4);
  int64_t list_len = HEADER_FAT_ENTRIES;
  uint32_t next_list = get_uint32(header + 68);
  int64_t list_pos = 0;
  for (int64_t i = 0; i < fat_sectors; i++) {
    if (list_pos == list_len) {
      if (!read_sectors(ole, f, next_list, list, ole->sector_size, err)) {
        return false;
      }
      list_pos = 0;
      list_len = per_sector - 1;
      next_list = get_uint32(list + list_len * 4);
    }
    if (!read_sectors(ole, f, get_uint32(list + 4 * list_pos++),
                      fat, ole->sector_size, err)) {
      return false;
    }
    for (int64_t j = 0; j < per_sector; j++) {
      uint32_t value = get_uint32(fat + 4 * j);
      g_array_append_val(ole->fat, value);
    }
  }
  return true;
}

// Read a chain up to its end
static uint8_t *read_whole_chain(struct _openslide_ole *ole,
                                 struct _openslide_file *f,
                                 uint32_t start, int64_t *length,
                                 GError **err) {
  int64_t count = 0;
  for (uint32_t sector = start; sector != END_OF_CHAIN;
       sector = g_array_index(ole->fat, uint32_t, sector)) {
    if (sector >= ole->fat->len || ++count > ole->fat->len) {
      g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                  "Invalid OLE sector chain");
      return NULL;
    }
  }
  *length = count * ole->sector_size;
  return read_chain(ole, f, start, *length, err);
}

static void dir_node_clear(void *data) {
  struct dir_node *node = data;
  g_free(node->prefix);
}

static void push_node(GArray *stack, uint32_t index, const char *prefix) {
  if (index != NO_ENTRY) {
    struct dir_node node = {
      .index = index,
      .prefix = g_strdup(prefix),
    };
    g_array_append_val(stack, node);
  }
}

// Siblings are in a binary tree, and storages point to a tree of children
static bool load_directory(struct _openslide_ole *ole,
                           const uint8_t *dir, int64_t count, bool large,
                           GError **err) {
  g_autofree bool *visited = g_new0(bool, count);
  g_autoptr(GArray) stack = g_array_new(false, false, sizeof(struct dir_node));
  g_array_set_clear_func(stack, dir_node_clear);
  push_node(stack, get_uint32(dir + 76), "");
  while (stack->len) {
    struct dir_node *top =
      &g_array_index(stack, struct dir_node, stack->len - 1);
    uint32_t index = top->index;
    g_autofree char *prefix = g_steal_pointer(&top->prefix);
    g_array_set_size(stack, stack->len - 1);

    if (index >= count || visited[index]) {
      g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                  "Invalid OLE directory");
      return false;
    }
    visited[index] = true;

    const uint8_t *entry = dir + index * DIR_ENTRY_SIZE;
    push_node(stack, get_uint32(entry + 68), prefix);
    push_node(stack, get_uint32(entry + 72), prefix);

    // little-endian UTF-16, zero-terminated unless it fills the field
    gunichar2 name16[DIR_NAME_SIZE / 2];
    for (int i = 0; i < DIR_NAME_SIZE / 2; i++) {
      name16[i] = get_uint16(entry + 2 * i);
    }
    g_autofree char *name =
      g_utf16_to_utf8(name16, DIR_NAME_SIZE / 2, NULL, NULL, err);
    if (!name) {
      g_prefix_error(err, "Reading OLE directory: ");
      return false;
    }
    // limits the path length to a sane value, also in nested storages
    if (strlen(prefix) > 1024) {
      g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                  "OLE directory is nested too deeply");
      return false;
    }

    if (entry[66] == TYPE_STORAGE) {
      g_autofree char *child_prefix = g_strdup_printf("%s%s/", prefix, name);
      push_node(stack, get_uint32(entry + 76), child_prefix);
    } else if (entry[66] == TYPE_STREAM) {
      struct stream *stream = g_new(struct stream, 1);
      stream->start = get_uint32(entry + 116);
      stream->length = get_uint32(entry + 120);
      if (large) {
        // drop the sign bit, reading will fail anyway
        stream->length |=
          (int64_t) (get_uint32(entry + 124) & 0x7fffffff) << 32;
      }
      g_hash_table_insert(ole->streams,
                          g_strdup_printf("%s%s", prefix, name), stream);
    }
  }
  return true;
}

struct _openslide_ole *_openslide_ole_open(struct _openslide_file *f,
                                           GError **err) {
  int64_t file_size = _openslide_fsize(f, err);
  if (file_size == -1) {
    return NULL;
  }
  uint8_t header[HEADER_SIZE];
  if (!_openslide_fseek(f, 0, SEEK_SET, err) ||
      !_openslide_fread_exact(f, header, sizeof(header), err)) {
    return NULL;
  }
  if (memcmp(header, MAGIC, sizeof(MAGIC))) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Not an OLE compound file");
    return NULL;
  }
  // version 3 has 512-byte sectors, version 4 has 4096-byte sectors
  int version = get_uint16(header + 26);
  int sector_shift = get_uint16(header + 30);
  if (!(version == 3 && sector_shift == 9) &&
      !(version == 4 && sector_shift == 12)) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Unsupported OLE version %d with sector shift %d",
                version, sector_shift);
    return NULL;
  }

  g_autoptr(_openslide_ole) ole = g_new0(struct _openslide_ole, 1);
  ole->file_size = file_size;
  ole->sector_size = 1 << sector_shift;
  ole->mini_cutoff = get_uint32(header + 56);
  ole->fat = g_array_new(false, false, sizeof(uint32_t));
  ole->streams = g_hash_table_new_full(g_str_hash, g_str_equal,
                                       g_free, g_free);
  if (!load_fat(ole, f, header, err)) {
    return NULL;
  }

  int64_t dir_len;
  g_autofree uint8_t *dir =
    read_whole_chain(ole, f, get_uint32(header + 48), &dir_len, err);
  if (!dir) {
    return NULL;
  }
  if (!dir_len || dir[66] != TYPE_ROOT) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Couldn't find OLE root entry");
    return NULL;
  }
  if (!load_directory(ole, dir, dir_len / DIR_ENTRY_SIZE, version == 4, err)) {
    return NULL;
  }

  // the root entry has the mini stream
  ole->mini_stream_size = get_uint32(dir + 120);
  ole->mini_stream = read_chain(ole, f, get_uint32(dir + 116),
                                ole->mini_stream_size, err);
  if (!ole->mini_stream) {
    return NULL;
  }
  if (ole->mini_stream_size) {
    int64_t length;
    ole->mini_fat = read_whole_chain(ole, f, get_uint32(header + 60),
                                     &length, err);
    if (!ole->mini_fat) {
      return NULL;
    }
    ole->mini_fat_len = length / 4;
  }
  return g_steal_pointer(&ole);
}

bool _openslide_ole_find(struct _openslide_ole *ole, const char *path,
                         int64_t *start, int64_t *length) {
  struct stream *stream = g_hash_table_lookup(ole->streams, path);
  if (!stream) {
    return false;
  }
  *start = stream->start;
  *length = stream->length;
  return true;
}

uint8_t *_openslide_ole_read(struct _openslide_ole *ole,
                             struct _openslide_file *f,
                             int64_t start, int64_t length,
                             GError **err) {
  if (length >= ole->mini_cutoff) {
    return read_chain(ole, f, start, length, err);
  }

  // short stream
  if (length > ole->mini_stream_size) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "OLE stream is larger than the mini stream");
    return NULL;
  }
  g_autofree uint8_t *buf = g_malloc(length + 1);
  int64_t sector = start;
  for (int64_t pos = 0; pos < length; pos += MINI_SECTOR_SIZE) {
    int64_t size = MIN(MINI_SECTOR_SIZE, length - pos);
    if (sector >= ole->mini_fat_len ||
        sector * MINI_SECTOR_SIZE + size > ole->mini_stream_size) {
      g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                  "Invalid OLE mini sector number %"PRId64, sector);
      return NULL;
    }
    memcpy(buf + pos, ole->mini_stream + sector * MINI_SECTOR_SIZE, size);
    sector = get_uint32(ole->mini_fat + 4 * sector);
  }
  buf[length] = 0;
  return g_steal_pointer(&buf);
}
