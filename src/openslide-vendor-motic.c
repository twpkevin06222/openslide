/*
 *  OpenSlide, a library for reading whole slide image files
 *
 *  Copyright (c) 2007-2013 Carnegie Mellon University
 *  Copyright (c) 2011 Google, Inc.
 *  Copyright (c) 2024-2025 peterchen183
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
 * Motic (mdsx, mds) support.  Based on the reverse engineering of the formats
 * in https://github.com/openslide/openslide/pull/624 by peterchen183.
 *
 * Both formats have the same XML documents and JPEG tiles in a different
 * container.  The XML is UTF-16, in some files Base64-encoded, and padded with
 * zeros.  Levels are downsampled by 2, except that the last one is the whole
 * slide scaled to fit one tile, so downsamples must come from the Scale
 * element.
 *
 * MDSX files are little-endian and start with "BKIO".  At byte 84 is a
 * directory of 16-byte entries: a 32-bit key, 4 zero bytes, and the 32-bit
 * offset and length of a table.  A table is a 32-bit entry count, then
 * 10-byte entries: 2 zero bytes, and the 32-bit offset and length of a blob.
 * The first five directory entries point to tables with a single blob, see
 * enum below.  One entry per level follows, whose table lists the tiles in
 * row-major order.
 *
 * MDS files are OLE compound files.  Tiles are streams named
 * DSI0/<Scale>/<row>_<column>.
 *
 * quickhash comes from both XML blobs and the first tile of the last level.
 *
 */

#include "openslide-private.h"
#include "openslide-decode-jpeg.h"
#include "openslide-decode-ole.h"
#include "openslide-decode-xml.h"

#include <glib.h>
#include <math.h>
#include <string.h>

static const char MAGIC[] = {'B', 'K', 'I', 'O'};

static const char MDS_PROPERTY_XML[] = "Property";
static const char MDS_IMAGE_XML[] = "DSI0/MoticDigitalSlideImage";

#define DIRECTORY_OFFSET 84
#define DIRECTORY_ENTRY_SIZE 16
#define TABLE_HEADER_SIZE 4
#define TABLE_ENTRY_SIZE 10
#define MAX_XML_SIZE (16 << 20)
#define MAX_TILE_SIZE 8192

// directory indexes
enum {
  DIR_PROPERTY_XML = 1,
  DIR_MACRO = 2,
  DIR_LABEL = 3,
  DIR_IMAGE_XML = 4,
  DIR_LEVEL0 = 5,
};

// directory keys
#define KEY_FIRST 100
#define KEY_LEVEL 105

// Part of an MDSX file, or a stream in an MDS file
struct blob {
  int64_t offset;
  int64_t length;
};

struct motic_ops_data {
  char *filename;
  struct _openslide_ole *ole;  // NULL for MDSX
};

struct level {
  struct _openslide_level base;
  struct _openslide_grid *grid;

  int64_t tiles_across;
  struct blob *tiles;
};

struct associated_image {
  struct _openslide_associated_image base;
  uint8_t *data;
  int64_t length;
};

static void destroy_level(struct level *l) {
  if (l->grid) {
    _openslide_grid_destroy(l->grid);
  }
  g_free(l->tiles);
  g_free(l);
}
OPENSLIDE_DEFINE_G_DESTROY_NOTIFY_WRAPPER(destroy_level)

static void destroy(openslide_t *osr) {
  struct motic_ops_data *data = osr->data;
  g_free(data->filename);
  if (data->ole) {
    _openslide_ole_close(data->ole);
  }
  g_free(data);

  for (int32_t i = 0; i < osr->level_count; i++) {
    destroy_level((struct level *) osr->levels[i]);
  }
  g_free(osr->levels);
}

// Read a blob, plus a terminating zero byte.  Check the size of the file
// first, so an invalid length can't cause a huge allocation.
static uint8_t *read_blob(struct _openslide_file *f,
                          struct _openslide_ole *ole,
                          struct blob blob,
                          GError **err) {
  if (ole) {
    return _openslide_ole_read(ole, f, blob.offset, blob.length, err);
  }

  int64_t file_size = _openslide_fsize(f, err);
  if (file_size == -1) {
    return NULL;
  }
  if (blob.offset + blob.length > file_size) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Data at %"PRId64" with length %"PRId64" is past end of file",
                blob.offset, blob.length);
    return NULL;
  }
  g_autofree uint8_t *buf = g_malloc(blob.length + 1);
  if (!_openslide_fseek(f, blob.offset, SEEK_SET, err) ||
      !_openslide_fread_exact(f, buf, blob.length, err)) {
    return NULL;
  }
  buf[blob.length] = 0;
  return g_steal_pointer(&buf);
}

static bool read_tile(openslide_t *osr,
                      cairo_t *cr,
                      struct _openslide_level *level,
                      int64_t tile_col, int64_t tile_row,
                      void *arg,
                      GError **err) {
  struct motic_ops_data *data = osr->data;
  struct level *l = (struct level *) level;
  struct _openslide_file *f = arg;
  int64_t tw = l->base.tile_w;
  int64_t th = l->base.tile_h;

  // cache
  g_autoptr(_openslide_cache_entry) cache_entry = NULL;
  uint32_t *tiledata = _openslide_cache_get(osr->cache,
                                            level, tile_col, tile_row,
                                            &cache_entry);
  if (!tiledata) {
    struct blob blob = l->tiles[tile_row * l->tiles_across + tile_col];
    g_autofree uint8_t *jpeg = read_blob(f, data->ole, blob, err);
    if (!jpeg) {
      return false;
    }
    g_autofree uint32_t *buf = g_new(uint32_t, tw * th);
    if (!_openslide_jpeg_decode_buffer(jpeg, blob.length, buf, tw, th, err)) {
      return false;
    }

    // clip, if necessary
    if (!_openslide_clip_tile(buf,
                              tw, th,
                              l->base.w - tile_col * tw,
                              l->base.h - tile_row * th,
                              err)) {
      return false;
    }

    // put it in the cache
    tiledata = g_steal_pointer(&buf);
    _openslide_cache_put(osr->cache, level, tile_col, tile_row,
                         tiledata, tw * th * 4,
                         &cache_entry);
  }

  // draw it
  g_autoptr(cairo_surface_t) surface =
    cairo_image_surface_create_for_data((unsigned char *) tiledata,
                                        CAIRO_FORMAT_ARGB32,
                                        tw, th, tw * 4);
  cairo_set_source_surface(cr, surface, 0, 0);
  cairo_paint(cr);

  return true;
}

static bool paint_region(openslide_t *osr, cairo_t *cr,
                         int64_t x, int64_t y,
                         struct _openslide_level *level,
                         int32_t w, int32_t h,
                         GError **err) {
  struct motic_ops_data *data = osr->data;
  struct level *l = (struct level *) level;

  g_autoptr(_openslide_file) f = _openslide_fopen(data->filename, err);
  if (!f) {
    return false;
  }
  return _openslide_grid_paint_region(l->grid, cr, f,
                                      x / l->base.downsample,
                                      y / l->base.downsample,
                                      level, w, h,
                                      err);
}

static const struct _openslide_ops motic_ops = {
  .paint_region = paint_region,
  .destroy = destroy,
};

static bool get_associated_image_data(struct _openslide_associated_image *_img,
                                      uint32_t *dest,
                                      GError **err) {
  struct associated_image *img = (struct associated_image *) _img;
  return _openslide_jpeg_decode_buffer(img->data, img->length, dest,
                                       img->base.w, img->base.h, err);
}

static void destroy_associated_image(struct _openslide_associated_image *_img) {
  struct associated_image *img = (struct associated_image *) _img;
  g_free(img->data);
  g_free(img);
}

static const struct _openslide_associated_image_ops motic_associated_ops = {
  .get_argb_data = get_associated_image_data,
  .destroy = destroy_associated_image,
};

static uint32_t get_uint32(const uint8_t *buf) {
  uint32_t value;
  memcpy(&value, buf, sizeof(value));
  return GUINT32_FROM_LE(value);
}

static bool motic_mdsx_detect(const char *filename,
                              struct _openslide_tifflike *tl,
                              GError **err) {
  // reject TIFFs
  if (tl) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Is a TIFF file");
    return false;
  }

  g_autoptr(_openslide_file) f = _openslide_fopen(filename, err);
  if (!f) {
    return false;
  }
  char magic[sizeof(MAGIC)];
  if (!_openslide_fread_exact(f, magic, sizeof(magic), err)) {
    return false;
  }
  if (memcmp(magic, MAGIC, sizeof(MAGIC))) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Not a Motic MDSX file");
    return false;
  }
  return true;
}

// Read the table for an MDSX directory entry
static struct blob *read_table(struct _openslide_file *f,
                               int64_t index, uint32_t key,
                               int64_t *count,
                               GError **err) {
  struct blob entry_blob = {
    .offset = DIRECTORY_OFFSET + index * DIRECTORY_ENTRY_SIZE,
    .length = DIRECTORY_ENTRY_SIZE,
  };
  g_autofree uint8_t *entry = read_blob(f, NULL, entry_blob, err);
  if (!entry) {
    g_prefix_error(err, "Reading directory: ");
    return NULL;
  }
  if (get_uint32(entry) != key || get_uint32(entry + 4) != 0) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Unexpected directory entry %"PRId64, index);
    return NULL;
  }

  struct blob table_blob = {
    .offset = get_uint32(entry + 8),
    .length = get_uint32(entry + 12),
  };
  g_autofree uint8_t *table = read_blob(f, NULL, table_blob, err);
  if (!table) {
    g_prefix_error(err, "Reading table %"PRId64": ", index);
    return NULL;
  }
  if (table_blob.length < TABLE_HEADER_SIZE + TABLE_ENTRY_SIZE ||
      get_uint32(table) !=
      (table_blob.length - TABLE_HEADER_SIZE) / TABLE_ENTRY_SIZE) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Invalid size of table %"PRId64, index);
    return NULL;
  }

  *count = get_uint32(table);
  g_autofree struct blob *blobs = g_new(struct blob, *count);
  for (int64_t i = 0; i < *count; i++) {
    const uint8_t *p = table + TABLE_HEADER_SIZE + i * TABLE_ENTRY_SIZE;
    if (p[0] || p[1]) {
      // always zero so far; maybe the high bits of the offset in large files
      g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                  "Unsupported entry %"PRId64" in table %"PRId64, i, index);
      return NULL;
    }
    blobs[i].offset = get_uint32(p + 2);
    blobs[i].length = get_uint32(p + 6);
  }
  return g_steal_pointer(&blobs);
}

// Get the only blob of one of the first MDSX directory entries
static bool get_single_blob(struct _openslide_file *f, int64_t index,
                            struct blob *blob, GError **err) {
  int64_t count;
  g_autofree struct blob *blobs =
    read_table(f, index, KEY_FIRST + index, &count, err);
  if (!blobs) {
    return false;
  }
  *blob = blobs[0];
  return true;
}

static xmlDoc *read_xml(struct _openslide_file *f,
                        struct _openslide_ole *ole,
                        struct blob blob,
                        struct _openslide_hash *quickhash1,
                        GError **err) {
  if (blob.length > MAX_XML_SIZE) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "XML too large: %"PRId64" bytes", blob.length);
    return NULL;
  }
  g_autofree uint8_t *buf = read_blob(f, ole, blob, err);
  if (!buf) {
    g_prefix_error(err, "Reading XML: ");
    return NULL;
  }
  _openslide_hash_data(quickhash1, buf, blob.length);

  gsize len = blob.length;
  if (buf[0] != '<') {
    if (strlen((char *) buf) < 2) {
      g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED, "Empty XML");
      return NULL;
    }
    g_base64_decode_inplace((char *) buf, &len);
  }

  // little-endian UTF-16 to UTF-8, up to the zero padding
  glong utf16_len = len / 2;
  g_autofree gunichar2 *utf16 = g_new(gunichar2, utf16_len + 1);
  memcpy(utf16, buf, utf16_len * 2);
  for (glong i = 0; i < utf16_len; i++) {
    utf16[i] = GUINT16_FROM_LE(utf16[i]);
  }
  g_autofree char *xml = g_utf16_to_utf8(utf16, utf16_len, NULL, NULL, err);
  if (!xml) {
    g_prefix_error(err, "Converting XML to UTF-8: ");
    return NULL;
  }

  // skip the XML declaration, which says it's UTF-16
  char *body = g_str_has_prefix(xml, "<?xml") ? strstr(xml, "?>") : NULL;
  return _openslide_xml_parse(body ? body + 2 : xml, err);
}

// Add the "value" attributes of all descendants
static void add_properties(openslide_t *osr, xmlNode *parent,
                           const char *prefix) {
  for (xmlNode *node = parent->children; node; node = node->next) {
    if (node->type != XML_ELEMENT_NODE) {
      continue;
    }
    g_autofree char *name = g_strdup_printf("%s.%s", prefix, node->name);
    g_autoptr(xmlChar) value = xmlGetProp(node, BAD_CAST "value");
    if (value && *value) {
      g_hash_table_insert(osr->properties,
                          g_strdup(name), g_strdup((char *) value));
    }
    add_properties(osr, node, name);
  }
}

// Get an integer property that must be positive and fit in 32 bits
static bool get_positive_prop(openslide_t *osr, const char *name,
                              int64_t *result, GError **err) {
  const char *value = g_hash_table_lookup(osr->properties, name);
  if (!value || !_openslide_parse_int64(value, result) ||
      *result < 1 || *result > INT32_MAX) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Missing or invalid property %s", name);
    return false;
  }
  return true;
}

static bool get_positive_level_prop(openslide_t *osr,
                                    int64_t level, const char *name,
                                    int64_t *result, GError **err) {
  g_autofree char *key = g_strdup_printf("motic.Layer%"PRId64".%s",
                                         level, name);
  return get_positive_prop(osr, key, result, err);
}

// Get the tiles of an MDS level
static struct blob *find_tiles(struct _openslide_ole *ole, const char *scale,
                               int64_t tiles_across, int64_t tiles_down,
                               GError **err) {
  // not allocated in advance, because the tile count may be invalid
  g_autoptr(GArray) tiles = g_array_new(false, false, sizeof(struct blob));
  for (int64_t row = 0; row < tiles_down; row++) {
    for (int64_t col = 0; col < tiles_across; col++) {
      g_autofree char *path =
        g_strdup_printf("DSI0/%s/%04"PRId64"_%04"PRId64, scale, row, col);
      struct blob blob;
      if (!_openslide_ole_find(ole, path, &blob.offset, &blob.length)) {
        g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                    "Couldn't find tile %s", path);
        return NULL;
      }
      g_array_append_val(tiles, blob);
    }
  }
  return (struct blob *) (void *) g_array_free(g_steal_pointer(&tiles), false);
}

// Get the tiles of an MDSX level
static struct blob *read_tiles(struct _openslide_file *f, int64_t level_num,
                               int64_t tiles_across, int64_t tiles_down,
                               GError **err) {
  int64_t count;
  g_autofree struct blob *tiles =
    read_table(f, DIR_LEVEL0 + level_num,
               KEY_LEVEL | ((uint32_t) level_num << 16), &count, err);
  if (!tiles) {
    return NULL;
  }
  // both are 32-bit
  if (tiles_across * tiles_down != count) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Level %"PRId64" has %"PRId64" tiles, expected "
                "%"PRId64"x%"PRId64,
                level_num, count, tiles_across, tiles_down);
    return NULL;
  }
  return g_steal_pointer(&tiles);
}

static struct level *create_level(openslide_t *osr,
                                  struct _openslide_file *f,
                                  struct _openslide_ole *ole,
                                  int64_t level_num,
                                  int64_t base_w, int64_t base_h,
                                  int64_t tile_w, int64_t tile_h,
                                  GError **err) {
  int64_t tiles_across, tiles_down;
  if (!get_positive_level_prop(osr, level_num, "Cols", &tiles_across, err) ||
      !get_positive_level_prop(osr, level_num, "Rows", &tiles_down, err)) {
    return NULL;
  }
  g_autofree char *scale_key = g_strdup_printf("motic.Layer%"PRId64".Scale",
                                               level_num);
  const char *scale_str = g_hash_table_lookup(osr->properties, scale_key);
  double scale = scale_str ? _openslide_parse_double(scale_str) : NAN;
  // also false for NaN
  if (!(scale > 0 && scale <= 1)) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Missing or invalid property %s", scale_key);
    return NULL;
  }

  g_autofree struct blob *tiles = ole ?
    find_tiles(ole, scale_str, tiles_across, tiles_down, err) :
    read_tiles(f, level_num, tiles_across, tiles_down, err);
  if (!tiles) {
    return NULL;
  }

  struct level *l = g_new0(struct level, 1);
  l->base.downsample = 1 / scale;
  l->base.w = MAX(round(base_w * scale), 1);
  l->base.h = MAX(round(base_h * scale), 1);
  l->base.tile_w = tile_w;
  l->base.tile_h = tile_h;
  l->tiles_across = tiles_across;
  l->grid = _openslide_grid_create_simple(osr,
                                          tiles_across, tiles_down,
                                          tile_w, tile_h,
                                          read_tile);
  for (int64_t i = 0; i < tiles_across * tiles_down; i++) {
    if (!tiles[i].length) {
      _openslide_grid_simple_set_missing(l->grid,
                                         i % tiles_across, i / tiles_across);
    }
  }
  l->tiles = g_steal_pointer(&tiles);
  return l;
}

static bool add_associated_image(openslide_t *osr, const char *name,
                                 struct _openslide_file *f,
                                 struct _openslide_ole *ole,
                                 struct blob blob,
                                 GError **err) {
  // optional
  if (!blob.length) {
    return true;
  }

  g_autofree uint8_t *data = read_blob(f, ole, blob, err);
  int32_t w, h;
  if (!data ||
      !_openslide_jpeg_decode_buffer_dimensions(data, blob.length,
                                                &w, &h, err)) {
    g_prefix_error(err, "Can't read %s associated image: ", name);
    return false;
  }
  struct associated_image *img = g_new0(struct associated_image, 1);
  img->base.ops = &motic_associated_ops;
  img->base.w = w;
  img->base.h = h;
  img->data = g_steal_pointer(&data);
  img->length = blob.length;
  g_hash_table_insert(osr->associated_images, g_strdup(name), img);
  return true;
}

// Open a slide in either container.  Takes ownership of ole on success.
static bool open_slide(openslide_t *osr, const char *filename,
                       struct _openslide_file *f,
                       struct _openslide_ole *ole,
                       struct blob property_xml, struct blob image_xml,
                       struct blob macro, struct blob label,
                       struct _openslide_hash *quickhash1,
                       GError **err) {
  // vendor properties
  g_autoptr(xmlDoc) property_doc =
    read_xml(f, ole, property_xml, quickhash1, err);
  if (!property_doc) {
    return false;
  }
  add_properties(osr, xmlDocGetRootElement(property_doc), "motic");

  g_autoptr(xmlDoc) image_doc = read_xml(f, ole, image_xml, quickhash1, err);
  if (!image_doc) {
    return false;
  }
  g_autoptr(xmlXPathContext) ctx = _openslide_xml_xpath_create(image_doc);
  xmlNode *matrix =
    _openslide_xml_xpath_get_node(ctx, "/MoticDigitalSlideImage/ImageMatrix");
  if (!matrix) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Couldn't find ImageMatrix element");
    return false;
  }
  add_properties(osr, matrix, "motic");

  // standard properties
  int64_t bg;
  const char *bg_str = g_hash_table_lookup(osr->properties,
                                           "motic.BackgroundColor");
  if (bg_str && _openslide_parse_int64(bg_str, &bg)) {
    _openslide_set_background_color_prop(osr,
                                         (bg >> 16) & 0xFF,
                                         (bg >> 8) & 0xFF,
                                         bg & 0xFF);
  }
  _openslide_duplicate_double_prop(osr, "motic.ScanObjective",
                                   OPENSLIDE_PROPERTY_NAME_OBJECTIVE_POWER);
  _openslide_duplicate_double_prop(osr, "motic.Scale",
                                   OPENSLIDE_PROPERTY_NAME_MPP_X);
  _openslide_duplicate_double_prop(osr, "motic.Scale",
                                   OPENSLIDE_PROPERTY_NAME_MPP_Y);
  _openslide_duplicate_str_prop(osr, "motic.Barcode",
                                OPENSLIDE_PROPERTY_NAME_BARCODE);

  // levels
  int64_t base_w, base_h, tile_w, tile_h, level_count;
  if (!get_positive_prop(osr, "motic.Width", &base_w, err) ||
      !get_positive_prop(osr, "motic.Height", &base_h, err) ||
      !get_positive_prop(osr, "motic.CellWidth", &tile_w, err) ||
      !get_positive_prop(osr, "motic.CellHeight", &tile_h, err) ||
      !get_positive_prop(osr, "motic.LayerCount", &level_count, err)) {
    return false;
  }
  if (tile_w > MAX_TILE_SIZE || tile_h > MAX_TILE_SIZE) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Unsupported tile size %"PRId64"x%"PRId64, tile_w, tile_h);
    return false;
  }
  g_autoptr(GPtrArray) level_array =
    g_ptr_array_new_with_free_func(OPENSLIDE_G_DESTROY_NOTIFY_WRAPPER(destroy_level));
  for (int64_t i = 0; i < level_count; i++) {
    struct level *l = create_level(osr, f, ole, i, base_w, base_h,
                                   tile_w, tile_h, err);
    if (!l) {
      return false;
    }
    g_ptr_array_add(level_array, l);
  }

  // the XML in MDS files has nothing unique, so also hash some pixels
  struct level *last = level_array->pdata[level_array->len - 1];
  g_autofree uint8_t *tile = read_blob(f, ole, last->tiles[0], err);
  if (!tile) {
    return false;
  }
  _openslide_hash_data(quickhash1, tile, last->tiles[0].length);

  // associated images
  if (!add_associated_image(osr, "macro", f, ole, macro, err) ||
      !add_associated_image(osr, "label", f, ole, label, err)) {
    return false;
  }

  // store osr data
  struct motic_ops_data *data = g_new0(struct motic_ops_data, 1);
  data->filename = g_strdup(filename);
  data->ole = ole;

  g_assert(osr->data == NULL);
  g_assert(osr->levels == NULL);
  osr->level_count = level_array->len;
  osr->levels = (struct _openslide_level **)
    g_ptr_array_free(g_steal_pointer(&level_array), false);
  osr->data = data;
  osr->ops = &motic_ops;
  return true;
}

static bool motic_mdsx_open(openslide_t *osr, const char *filename,
                            struct _openslide_tifflike *tl G_GNUC_UNUSED,
                            struct _openslide_hash *quickhash1,
                            GError **err) {
  g_autoptr(_openslide_file) f = _openslide_fopen(filename, err);
  if (!f) {
    return false;
  }
  struct blob property_xml, image_xml, macro, label;
  return get_single_blob(f, DIR_PROPERTY_XML, &property_xml, err) &&
         get_single_blob(f, DIR_IMAGE_XML, &image_xml, err) &&
         get_single_blob(f, DIR_MACRO, &macro, err) &&
         get_single_blob(f, DIR_LABEL, &label, err) &&
         open_slide(osr, filename, f, NULL,
                    property_xml, image_xml, macro, label, quickhash1, err);
}

static bool motic_mds_detect(const char *filename,
                             struct _openslide_tifflike *tl,
                             GError **err) {
  // reject TIFFs
  if (tl) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Is a TIFF file");
    return false;
  }

  g_autoptr(_openslide_file) f = _openslide_fopen(filename, err);
  if (!f) {
    return false;
  }
  g_autoptr(_openslide_ole) ole = _openslide_ole_open(f, err);
  if (!ole) {
    return false;
  }
  // many other formats are OLE compound files
  struct blob blob;
  if (!_openslide_ole_find(ole, MDS_IMAGE_XML, &blob.offset, &blob.length)) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Not a Motic MDS file");
    return false;
  }
  return true;
}

static bool motic_mds_open(openslide_t *osr, const char *filename,
                           struct _openslide_tifflike *tl G_GNUC_UNUSED,
                           struct _openslide_hash *quickhash1,
                           GError **err) {
  g_autoptr(_openslide_file) f = _openslide_fopen(filename, err);
  if (!f) {
    return false;
  }
  g_autoptr(_openslide_ole) ole = _openslide_ole_open(f, err);
  if (!ole) {
    return false;
  }
  struct blob property_xml, image_xml;
  if (!_openslide_ole_find(ole, MDS_PROPERTY_XML,
                           &property_xml.offset, &property_xml.length) ||
      !_openslide_ole_find(ole, MDS_IMAGE_XML,
                           &image_xml.offset, &image_xml.length)) {
    g_set_error(err, OPENSLIDE_ERROR, OPENSLIDE_ERROR_FAILED,
                "Couldn't find XML streams");
    return false;
  }
  // optional
  struct blob macro = {0};
  struct blob label = {0};
  _openslide_ole_find(ole, "Macro", &macro.offset, &macro.length);
  _openslide_ole_find(ole, "Label", &label.offset, &label.length);

  if (!open_slide(osr, filename, f, ole,
                  property_xml, image_xml, macro, label, quickhash1, err)) {
    return false;
  }
  // now owned by osr
  g_steal_pointer(&ole);
  return true;
}

const struct _openslide_format _openslide_format_motic_mds = {
  .name = "motic-mds",
  .vendor = "motic",
  .detect = motic_mds_detect,
  .open = motic_mds_open,
};

const struct _openslide_format _openslide_format_motic_mdsx = {
  .name = "motic-mdsx",
  .vendor = "motic",
  .detect = motic_mdsx_detect,
  .open = motic_mdsx_open,
};
