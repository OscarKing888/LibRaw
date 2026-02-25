/* -*- C++ -*-
 * arw_fix - Fix ARW files damaged by exiftool (Compression tag 7 -> 32767)
 *           Compare mode: compare two ARW/TIFF structures, output CSV diff.
 *           Restore mode: use good file layout, overwrite with bad file image data.
 * Copyright 2025 LibRaw LLC (info@libraw.org)
 *
 * Standalone tool, no LibRaw dependency.
 * Usage:
 *   Fix:     arw_fix <input.ARW> [-v]           -> output <input_fix.ARW>
 *   Compare: arw_fix <file1> <file2>            -> CSV structure diff to stdout
 *   Restore: arw_fix --restore <bad.ARW> <good.ARW>  -> output <bad_restored.ARW>
 *   (Restore without a good reference is not supported: exiftool reorders data
 *    and correct offsets cannot be inferred from the damaged file alone.)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

static const unsigned TIFF_TAG_COMPRESSION = 259;  /* 0x0103 */
static const unsigned TIFF_TAG_IMAGE_WIDTH = 256;
static const unsigned TIFF_TAG_IMAGE_LENGTH = 257;
static const unsigned TIFF_TAG_MODEL = 272;
static const unsigned TIFF_TAG_PHOTOMETRIC_INTERPRETATION = 262;
static const unsigned TIFF_TAG_STRIP_OFFSETS = 273;
static const unsigned TIFF_TAG_STRIP_BYTE_COUNTS = 279;
static const unsigned TIFF_TAG_SAMPLES_PER_PIXEL = 277;
static const unsigned TIFF_TAG_TILE_OFFSETS = 324;
static const unsigned TIFF_TAG_TILE_BYTE_COUNTS = 325;
static const unsigned TIFF_TAG_SUBIFD = 330;
static const unsigned TIFF_TAG_JPEG_INTERCHANGE_FORMAT = 513;
static const unsigned TIFF_TAG_JPEG_INTERCHANGE_FORMAT_LEN = 514;
static const unsigned TIFF_TAG_EXIF_IFD_POINTER = 34665;
static const unsigned TIFF_TAG_GPS_INFO_IFD_POINTER = 34853;
static const unsigned TIFF_TAG_INTEROP_IFD_POINTER = 40965;
static const unsigned TIFF_TYPE_SHORT      = 3;
static const unsigned TIFF_TYPE_LONG       = 4;
static const unsigned TIFF_PHOTOMETRIC_RGB = 2;
static const unsigned TIFF_PHOTOMETRIC_CFA = 32803;
static const uint16_t SONY_ARW_COMPRESSION = 32767;
static const uint16_t BAD_COMPRESSION     = 7;

#define MAX_TIFF_TAGS 2048
#define MAX_TIFF_IFDS 512
#define MAX_SEG_ARRAY_VALUES 4096

typedef struct {
  int   ifd_index;
  uint16_t tag;
  uint16_t type;
  uint32_t count;
  uint32_t value;       /* 4-byte value field (inline value or offset) */
  size_t   value_offset; /* byte offset in buffer of value (for patching) */
} tiff_tag_t;

typedef struct {
  int found;
  int ifd_index;
  uint16_t offset_tag;
  uint16_t length_tag;
  uint32_t offset;
  uint32_t length;
  size_t offset_value_offset;
  size_t length_value_offset;
} image_segment_t;

typedef enum {
  RESTORE_PROFILE_GENERIC = 0,
  RESTORE_PROFILE_A12_ILCE_1M2,
  RESTORE_PROFILE_A7M5_ILCE_7M5
} restore_profile_t;

static tiff_tag_t g_tags_a[MAX_TIFF_TAGS];
static int        g_num_a;
static tiff_tag_t g_tags_b[MAX_TIFF_TAGS];
static int        g_num_b;

static int g_verbose = 0;

/* Get 16-bit value in file byte order (we patch in place, so use file order) */
static uint16_t get16(const unsigned char *p, int little_endian)
{
  if (little_endian)
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
  return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static void put16(unsigned char *p, uint16_t val, int little_endian)
{
  if (little_endian) {
    p[0] = (unsigned char)(val & 0xff);
    p[1] = (unsigned char)(val >> 8);
  } else {
    p[0] = (unsigned char)(val >> 8);
    p[1] = (unsigned char)(val & 0xff);
  }
}

static uint32_t get32(const unsigned char *p, int little_endian)
{
  if (little_endian)
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put32(unsigned char *p, uint32_t val, int little_endian)
{
  if (little_endian) {
    p[0] = (unsigned char)(val & 0xff);
    p[1] = (unsigned char)((val >> 8) & 0xff);
    p[2] = (unsigned char)((val >> 16) & 0xff);
    p[3] = (unsigned char)((val >> 24) & 0xff);
  } else {
    p[0] = (unsigned char)((val >> 24) & 0xff);
    p[1] = (unsigned char)((val >> 16) & 0xff);
    p[2] = (unsigned char)((val >> 8) & 0xff);
    p[3] = (unsigned char)(val & 0xff);
  }
}

/* Collect TIFF IFD/tag structure into tags[]; returns count or -1 on error. */
static int collect_tiff_structure(const unsigned char *buf, size_t buf_size,
                                  tiff_tag_t *tags, int max_tags, int *out_count)
{
  uint32_t pending_ifds[MAX_TIFF_IFDS];
  int pending_n = 0, pending_pos = 0;
  uint32_t visited_ifds[MAX_TIFF_IFDS];
  int visited_n = 0;
  int n = 0;
  int ifd_idx = 0;

  if (buf_size < 8) return -1;
  {
    int le = (buf[0] == 0x49 && buf[1] == 0x49);
    if (!le && !(buf[0] == 0x4d && buf[1] == 0x4d)) return -1;
    if (get16(buf + 2, le) != 42) return -1;
    pending_ifds[pending_n++] = get32(buf + 4, le);

    while (pending_pos < pending_n && n < max_tags && ifd_idx < MAX_TIFF_IFDS) {
      uint32_t cur_ifd = pending_ifds[pending_pos++];
      int seen = 0;
      uint16_t num_entries;
      size_t entries_end;

      if (cur_ifd == 0 || cur_ifd + 2 > (uint32_t)buf_size)
        continue;

      for (int i = 0; i < visited_n; i++) {
        if (visited_ifds[i] == cur_ifd) {
          seen = 1;
          break;
        }
      }
      if (seen)
        continue;
      visited_ifds[visited_n++] = cur_ifd;

      num_entries = get16(buf + cur_ifd, le);
      if (num_entries > 512)
        continue;
      entries_end = cur_ifd + 2 + (size_t)num_entries * 12;
      if (entries_end + 4 > buf_size)
        continue;

      for (uint16_t i = 0; i < num_entries && n < max_tags; i++) {
        size_t eo = cur_ifd + 2 + (size_t)i * 12;
        uint16_t tag, type;
        uint32_t count, value;
        if (eo + 12 > buf_size)
          break;
        tag   = get16(buf + eo + 0, le);
        type  = get16(buf + eo + 2, le);
        count = get32(buf + eo + 4, le);
        value = get32(buf + eo + 8, le);

        tags[n].ifd_index    = ifd_idx;
        tags[n].tag          = tag;
        tags[n].type         = type;
        tags[n].count        = count;
        tags[n].value        = value;
        tags[n].value_offset = eo + 8;
        n++;

        if (pending_n >= MAX_TIFF_IFDS)
          continue;

        if ((tag == TIFF_TAG_EXIF_IFD_POINTER ||
             tag == TIFF_TAG_GPS_INFO_IFD_POINTER ||
             tag == TIFF_TAG_INTEROP_IFD_POINTER) && count == 1) {
          if (value != 0 && pending_n < MAX_TIFF_IFDS)
            pending_ifds[pending_n++] = value;
          continue;
        }

        if (tag == TIFF_TAG_SUBIFD) {
          if (count == 1) {
            if (value != 0 && pending_n < MAX_TIFF_IFDS)
              pending_ifds[pending_n++] = value;
          } else if (count > 1) {
            size_t arr_off = (size_t)value;
            if (arr_off + (size_t)count * 4 <= buf_size) {
              for (uint32_t j = 0; j < count && pending_n < MAX_TIFF_IFDS; j++) {
                uint32_t sub_off = get32(buf + arr_off + (size_t)j * 4, le);
                if (sub_off != 0)
                  pending_ifds[pending_n++] = sub_off;
              }
            }
          }
        }
      }

      {
        uint32_t next_ifd = get32(buf + entries_end, le);
        if (next_ifd != 0 && pending_n < MAX_TIFF_IFDS)
          pending_ifds[pending_n++] = next_ifd;
      }

      ifd_idx++;
    }
  }

  *out_count = n;
  return (n > 0) ? 0 : -1;
}

/* Get tag value by (ifd_index, tag_id); returns 0 if not found. */
static uint32_t get_tag_value(const tiff_tag_t *tags, int num, int ifd_index, uint16_t tag_id)
{
  for (int i = 0; i < num; i++)
    if (tags[i].ifd_index == ifd_index && tags[i].tag == tag_id)
      return tags[i].value;
  return 0;
}

/* Get tag value's byte offset in buffer (for patching). Returns (size_t)-1 if not found. */
static size_t get_tag_value_offset(const tiff_tag_t *tags, int num, int ifd_index, uint16_t tag_id)
{
  for (int i = 0; i < num; i++)
    if (tags[i].ifd_index == ifd_index && tags[i].tag == tag_id)
      return tags[i].value_offset;
  return (size_t)-1;
}

static const tiff_tag_t *find_tag_entry(const tiff_tag_t *tags, int num, int ifd_index, uint16_t tag_id)
{
  for (int i = 0; i < num; i++)
    if (tags[i].ifd_index == ifd_index && tags[i].tag == tag_id)
      return &tags[i];
  return NULL;
}

static int get_ascii_tag_value(const unsigned char *buf, size_t buf_size,
                               const tiff_tag_t *tags, int num,
                               int ifd_index, uint16_t tag_id,
                               char *out, size_t out_size)
{
  const tiff_tag_t *t = find_tag_entry(tags, num, ifd_index, tag_id);
  size_t n;
  if (!out || out_size < 2)
    return -1;
  out[0] = '\0';
  if (!t || t->type != 2 || t->count == 0)
    return -1;

  n = (size_t)t->count;
  if (n > 0 && n > out_size - 1)
    n = out_size - 1;

  if (t->count <= 4) {
    if (t->value_offset + n > buf_size)
      return -1;
    memcpy(out, buf + t->value_offset, n);
  } else {
    size_t off = (size_t)t->value;
    if (off + n > buf_size)
      return -1;
    memcpy(out, buf + off, n);
  }
  out[n] = '\0';

  for (size_t i = 0; i < n; i++) {
    if (out[i] == '\0') {
      out[i] = '\0';
      break;
    }
  }
  return 0;
}

static int read_tag_u32_array(const unsigned char *buf, size_t buf_size,
                              const tiff_tag_t *tag, int little_endian,
                              uint32_t *out_vals, uint32_t max_vals)
{
  if (!tag || !out_vals || tag->count == 0 || tag->count > max_vals)
    return -1;

  if (tag->count == 1) {
    out_vals[0] = tag->value;
    return 0;
  }

  if (!(tag->type == TIFF_TYPE_LONG || tag->type == TIFF_TYPE_SHORT))
    return -1;

  {
    size_t base = (size_t)tag->value;
    size_t elem_sz = (tag->type == TIFF_TYPE_SHORT) ? 2u : 4u;
    size_t need = (size_t)tag->count * elem_sz;
    if (base + need > buf_size)
      return -1;
    for (uint32_t i = 0; i < tag->count; i++) {
      size_t off = base + (size_t)i * elem_sz;
      out_vals[i] = (tag->type == TIFF_TYPE_SHORT) ? (uint32_t)get16(buf + off, little_endian)
                                                   : get32(buf + off, little_endian);
    }
  }
  return 0;
}

static int write_tag_u32_array(unsigned char *buf, size_t buf_size,
                               const tiff_tag_t *tag, int little_endian,
                               const uint32_t *vals)
{
  if (!tag || !vals || tag->count == 0)
    return -1;

  if (tag->count == 1) {
    if (tag->value_offset + 4 > buf_size)
      return -1;
    put32(buf + tag->value_offset, vals[0], little_endian);
    return 0;
  }

  if (!(tag->type == TIFF_TYPE_LONG || tag->type == TIFF_TYPE_SHORT))
    return -1;

  {
    size_t base = (size_t)tag->value;
    size_t elem_sz = (tag->type == TIFF_TYPE_SHORT) ? 2u : 4u;
    size_t need = (size_t)tag->count * elem_sz;
    if (base + need > buf_size)
      return -1;
    for (uint32_t i = 0; i < tag->count; i++) {
      size_t off = base + (size_t)i * elem_sz;
      if (tag->type == TIFF_TYPE_SHORT) {
        if (vals[i] > 0xFFFFu)
          return -1;
        put16(buf + off, (uint16_t)vals[i], little_endian);
      } else {
        put32(buf + off, vals[i], little_endian);
      }
    }
  }
  return 0;
}

static restore_profile_t restore_profile_from_model(const char *model)
{
  if (!model || !*model)
    return RESTORE_PROFILE_GENERIC;
  if (strcmp(model, "ILCE-1M2") == 0)
    return RESTORE_PROFILE_A12_ILCE_1M2;
  if (strcmp(model, "ILCE-7M5") == 0)
    return RESTORE_PROFILE_A7M5_ILCE_7M5;
  return RESTORE_PROFILE_GENERIC;
}

static const char *restore_profile_name(restore_profile_t p)
{
  switch (p) {
    case RESTORE_PROFILE_A12_ILCE_1M2: return "A12/ILCE-1M2";
    case RESTORE_PROFILE_A7M5_ILCE_7M5: return "A7M5/ILCE-7M5";
    default: return "generic";
  }
}

static restore_profile_t detect_restore_profile(const unsigned char *buf, size_t buf_size,
                                                const tiff_tag_t *tags, int num,
                                                char *model_out, size_t model_out_size)
{
  if (model_out && model_out_size)
    model_out[0] = '\0';
  if (get_ascii_tag_value(buf, buf_size, tags, num, 0, (uint16_t)TIFF_TAG_MODEL,
                          model_out, model_out_size) != 0)
    return RESTORE_PROFILE_GENERIC;
  return restore_profile_from_model(model_out);
}

static int same_segment(const image_segment_t *a, const image_segment_t *b)
{
  return a->found && b->found &&
         a->ifd_index == b->ifd_index &&
         a->offset_tag == b->offset_tag &&
         a->length_tag == b->length_tag;
}

static const char *segment_kind_name(uint16_t offset_tag)
{
  switch (offset_tag) {
    case TIFF_TAG_JPEG_INTERCHANGE_FORMAT: return "jpegif";
    case TIFF_TAG_STRIP_OFFSETS: return "strip";
    case TIFF_TAG_TILE_OFFSETS: return "tile";
    default: return "segment";
  }
}

/* Extract a single contiguous image payload from an IFD using known offset/length tag pairs.
 * Only count==1 is supported here; multi-strip/tile arrays are skipped. */
static int extract_segment_pair(const tiff_tag_t *tags, int num, int ifd_index,
                                uint16_t off_tag, uint16_t len_tag,
                                image_segment_t *out_seg)
{
  const tiff_tag_t *t_off = find_tag_entry(tags, num, ifd_index, off_tag);
  const tiff_tag_t *t_len = find_tag_entry(tags, num, ifd_index, len_tag);
  if (!t_off || !t_len)
    return 0;
  if (t_off->count != 1 || t_len->count != 1)
    return 0;
  if (!((t_off->type == TIFF_TYPE_LONG) || (t_off->type == TIFF_TYPE_SHORT)))
    return 0;
  if (!((t_len->type == TIFF_TYPE_LONG) || (t_len->type == TIFF_TYPE_SHORT)))
    return 0;
  if (!t_off->value || !t_len->value)
    return 0;

  out_seg->found = 1;
  out_seg->ifd_index = ifd_index;
  out_seg->offset_tag = off_tag;
  out_seg->length_tag = len_tag;
  out_seg->offset = t_off->value;
  out_seg->length = t_len->value;
  out_seg->offset_value_offset = t_off->value_offset;
  out_seg->length_value_offset = t_len->value_offset;
  return 1;
}

static int max_ifd_index_in_tags(const tiff_tag_t *tags, int num)
{
  int max_ifd = -1;
  for (int i = 0; i < num; i++)
    if (tags[i].ifd_index > max_ifd)
      max_ifd = tags[i].ifd_index;
  return max_ifd;
}

static int ifd_has_known_image_segment(const tiff_tag_t *tags, int num, int ifd_index)
{
  return (find_tag_entry(tags, num, ifd_index, (uint16_t)TIFF_TAG_JPEG_INTERCHANGE_FORMAT) &&
          find_tag_entry(tags, num, ifd_index, (uint16_t)TIFF_TAG_JPEG_INTERCHANGE_FORMAT_LEN)) ||
         (find_tag_entry(tags, num, ifd_index, (uint16_t)TIFF_TAG_STRIP_OFFSETS) &&
          find_tag_entry(tags, num, ifd_index, (uint16_t)TIFF_TAG_STRIP_BYTE_COUNTS)) ||
         (find_tag_entry(tags, num, ifd_index, (uint16_t)TIFF_TAG_TILE_OFFSETS) &&
          find_tag_entry(tags, num, ifd_index, (uint16_t)TIFF_TAG_TILE_BYTE_COUNTS));
}

static int patch_rawlike_compression_tags(unsigned char *buf, size_t buf_size,
                                          const tiff_tag_t *tags, int num,
                                          int little_endian)
{
  int patched = 0;
  int max_ifd = max_ifd_index_in_tags(tags, num);
  for (int ifd = 0; ifd <= max_ifd; ifd++) {
    uint32_t photo = get_tag_value(tags, num, ifd, (uint16_t)TIFF_TAG_PHOTOMETRIC_INTERPRETATION);
    uint32_t spp = get_tag_value(tags, num, ifd, (uint16_t)TIFF_TAG_SAMPLES_PER_PIXEL);
    size_t vo;
    uint16_t cval;

    if (!(photo == TIFF_PHOTOMETRIC_CFA || spp == 1))
      continue;
    if (!ifd_has_known_image_segment(tags, num, ifd))
      continue;
    vo = get_tag_value_offset(tags, num, ifd, (uint16_t)TIFF_TAG_COMPRESSION);
    if (vo == (size_t)-1 || vo + 2 > buf_size)
      continue;
    cval = get16(buf + vo, little_endian);
    if (cval == BAD_COMPRESSION) {
      put16(buf + vo, SONY_ARW_COMPRESSION, little_endian);
      patched++;
    }
  }
  return patched;
}

/* Some Sony files (notably ILCE-1M2/A12 samples) expose RAW both as a contiguous strip payload
 * and as tile offset/bytecount arrays in the same IFD. Sony viewers may use the tile arrays.
 * After relocating/copying the strip payload, remap tile offsets to the new strip destination
 * when all tiles fall inside the selected bad strip range. */
static int remap_tile_arrays_from_strip_mapping(unsigned char *out_buf, size_t out_size,
                                                const unsigned char *bad_buf, size_t bad_size,
                                                const tiff_tag_t *good_tags, int good_num,
                                                const tiff_tag_t *bad_tags, int bad_num,
                                                const image_segment_t *good_raw,
                                                const image_segment_t *bad_raw,
                                                size_t raw_dst_off,
                                                int little_endian)
{
  const tiff_tag_t *g_toff, *g_tcnt, *b_toff, *b_tcnt;
  uint32_t count;
  uint32_t bad_offs[MAX_SEG_ARRAY_VALUES];
  uint32_t bad_lens[MAX_SEG_ARRAY_VALUES];
  uint32_t out_offs[MAX_SEG_ARRAY_VALUES];
  uint32_t out_lens[MAX_SEG_ARRAY_VALUES];

  if (!good_raw || !bad_raw || !good_raw->found || !bad_raw->found)
    return 0;
  if (good_raw->offset_tag != TIFF_TAG_STRIP_OFFSETS || bad_raw->offset_tag != TIFF_TAG_STRIP_OFFSETS)
    return 0;

  g_toff = find_tag_entry(good_tags, good_num, good_raw->ifd_index, (uint16_t)TIFF_TAG_TILE_OFFSETS);
  g_tcnt = find_tag_entry(good_tags, good_num, good_raw->ifd_index, (uint16_t)TIFF_TAG_TILE_BYTE_COUNTS);
  b_toff = find_tag_entry(bad_tags, bad_num, bad_raw->ifd_index, (uint16_t)TIFF_TAG_TILE_OFFSETS);
  b_tcnt = find_tag_entry(bad_tags, bad_num, bad_raw->ifd_index, (uint16_t)TIFF_TAG_TILE_BYTE_COUNTS);
  if (!g_toff || !g_tcnt || !b_toff || !b_tcnt)
    return 0;
  if (g_toff->count == 0 || g_toff->count != g_tcnt->count ||
      b_toff->count != b_tcnt->count || g_toff->count != b_toff->count)
    return 0;
  if (g_toff->count == 1)
    return 0; /* single-segment already handled by main path */
  if (g_toff->count > MAX_SEG_ARRAY_VALUES)
    return -1;

  count = g_toff->count;
  if (read_tag_u32_array(bad_buf, bad_size, b_toff, little_endian, bad_offs, count) != 0 ||
      read_tag_u32_array(bad_buf, bad_size, b_tcnt, little_endian, bad_lens, count) != 0)
    return -1;

  {
    size_t bad_raw_start = (size_t)bad_raw->offset;
    size_t bad_raw_end = bad_raw_start + (size_t)bad_raw->length;
    for (uint32_t i = 0; i < count; i++) {
      size_t seg_off = (size_t)bad_offs[i];
      size_t seg_len = (size_t)bad_lens[i];
      if (seg_len == 0) {
        out_offs[i] = (uint32_t)raw_dst_off;
        out_lens[i] = 0;
        continue;
      }
      if (seg_off < bad_raw_start || seg_off + seg_len > bad_raw_end)
        return 0; /* not mappable from selected strip payload; leave template arrays untouched */
      if (raw_dst_off + (seg_off - bad_raw_start) > 0xFFFFFFFFu)
        return -1;
      out_offs[i] = (uint32_t)(raw_dst_off + (seg_off - bad_raw_start));
      out_lens[i] = bad_lens[i];
    }
  }

  if (write_tag_u32_array(out_buf, out_size, g_toff, little_endian, out_offs) != 0 ||
      write_tag_u32_array(out_buf, out_size, g_tcnt, little_endian, out_lens) != 0)
    return -1;

  return (int)count;
}

/* Preview is expected in IFD0 as JPEGInterchangeFormat/Length for Sony ARW. */
static int find_preview_segment(const tiff_tag_t *tags, int num, image_segment_t *out_seg)
{
  memset(out_seg, 0, sizeof(*out_seg));
  if (extract_segment_pair(tags, num, 0,
                           (uint16_t)TIFF_TAG_JPEG_INTERCHANGE_FORMAT,
                           (uint16_t)TIFF_TAG_JPEG_INTERCHANGE_FORMAT_LEN,
                           out_seg))
    return 0;
  return -1;
}

/* Pick RAW candidate from known tag pairs across IFDs.
 * Heuristics prefer raw-like IFDs (CFA photometric / single-sample) over JPEG previews,
 * then ARW compression (32767, or damaged 7 on raw IFD), then larger payload. */
static int find_raw_segment(const tiff_tag_t *tags, int num,
                            const image_segment_t *preview_seg,
                            restore_profile_t profile,
                            image_segment_t *out_seg)
{
  static const uint16_t k_pairs[][2] = {
    { (uint16_t)TIFF_TAG_JPEG_INTERCHANGE_FORMAT, (uint16_t)TIFF_TAG_JPEG_INTERCHANGE_FORMAT_LEN },
    { (uint16_t)TIFF_TAG_STRIP_OFFSETS, (uint16_t)TIFF_TAG_STRIP_BYTE_COUNTS },
    { (uint16_t)TIFF_TAG_TILE_OFFSETS, (uint16_t)TIFF_TAG_TILE_BYTE_COUNTS }
  };

  int max_ifd = max_ifd_index_in_tags(tags, num);
  uint64_t best_score = 0;
  image_segment_t best;
  memset(&best, 0, sizeof(best));

  for (int ifd = 0; ifd <= max_ifd; ifd++) {
    uint32_t compression = get_tag_value(tags, num, ifd, (uint16_t)TIFF_TAG_COMPRESSION);
    uint32_t photo = get_tag_value(tags, num, ifd, (uint16_t)TIFF_TAG_PHOTOMETRIC_INTERPRETATION);
    uint32_t spp = get_tag_value(tags, num, ifd, (uint16_t)TIFF_TAG_SAMPLES_PER_PIXEL);
    for (unsigned k = 0; k < sizeof(k_pairs) / sizeof(k_pairs[0]); k++) {
      image_segment_t cand;
      uint64_t score;
      memset(&cand, 0, sizeof(cand));
      if (!extract_segment_pair(tags, num, ifd, k_pairs[k][0], k_pairs[k][1], &cand))
        continue;
      if (same_segment(&cand, preview_seg))
        continue;
      if (profile == RESTORE_PROFILE_A12_ILCE_1M2 &&
          cand.offset_tag == TIFF_TAG_JPEG_INTERCHANGE_FORMAT &&
          photo == TIFF_PHOTOMETRIC_RGB && spp >= 3)
        continue;

      score = (uint64_t)cand.length;
      if (photo == TIFF_PHOTOMETRIC_CFA)
        score += ((uint64_t)1 << 63);
      if (spp == 1)
        score += ((uint64_t)1 << 62);
      if (!(photo == TIFF_PHOTOMETRIC_RGB && spp >= 3) && (photo != 0 || spp != 0))
        score += ((uint64_t)1 << 56);

      if (compression == SONY_ARW_COMPRESSION)
        score += ((uint64_t)1 << 61);
      else if (compression == BAD_COMPRESSION) {
        /* Compression=7 is common for previews; only mildly prefer unless IFD also looks raw-like. */
        score += ((uint64_t)1 << 59);
        if (photo == TIFF_PHOTOMETRIC_CFA || spp == 1)
          score += ((uint64_t)1 << 60);
      } else if (compression != 0)
        score += ((uint64_t)1 << 60);
      if (cand.offset_tag == TIFF_TAG_STRIP_OFFSETS || cand.offset_tag == TIFF_TAG_TILE_OFFSETS)
        score += ((uint64_t)1 << 58);
      if (profile == RESTORE_PROFILE_A12_ILCE_1M2 &&
          (cand.offset_tag == TIFF_TAG_STRIP_OFFSETS || cand.offset_tag == TIFF_TAG_TILE_OFFSETS))
        score += ((uint64_t)1 << 55);
      if (profile == RESTORE_PROFILE_A7M5_ILCE_7M5 &&
          cand.offset_tag == TIFF_TAG_JPEG_INTERCHANGE_FORMAT)
        score += ((uint64_t)1 << 55);
      if (cand.ifd_index > 0)
        score += ((uint64_t)1 << 57);

      if (!best.found || score > best_score) {
        best = cand;
        best_score = score;
      }
    }
  }

  if (!best.found)
    return -1;
  *out_seg = best;
  return 0;
}

/* Restore using template as a fixed layout skeleton.
 * Keep the full template file (metadata/IFDs intact), replace only preview/raw slots with bad file bytes,
 * zero-fill the remaining bytes in those slots to avoid leaking template image content, and patch tags.
 * Limitation: bad preview/raw payloads must fit into the corresponding template slots.
 * Returns 0 on success; sets *out_buf and *out_size. */
static int restore_layout(const unsigned char *good_buf, size_t good_size,
                         const unsigned char *bad_buf, size_t bad_size,
                         const tiff_tag_t *good_tags, int good_num,
                         const tiff_tag_t *bad_tags, int bad_num,
                         int good_little_endian,
                         unsigned char **out_buf, size_t *out_size)
{
  image_segment_t good_preview, bad_preview, good_raw, bad_raw;
  uint32_t good_raw_comp, bad_raw_comp, good_raw_w, good_raw_h, bad_raw_w, bad_raw_h;
  uint32_t good_raw_photo, bad_raw_photo, good_raw_spp, bad_raw_spp;
  int patched_selected_raw_compression = 0;
  int patched_rawlike_compressions = 0;
  int remapped_tile_entries = 0;
  restore_profile_t good_profile, bad_profile, active_profile;
  char good_model[64], bad_model[64];

  memset(&good_preview, 0, sizeof(good_preview));
  memset(&bad_preview, 0, sizeof(bad_preview));
  memset(&good_raw, 0, sizeof(good_raw));
  memset(&bad_raw, 0, sizeof(bad_raw));
  good_profile = detect_restore_profile(good_buf, good_size, good_tags, good_num, good_model, sizeof(good_model));
  bad_profile  = detect_restore_profile(bad_buf, bad_size, bad_tags, bad_num, bad_model, sizeof(bad_model));
  active_profile = (bad_profile != RESTORE_PROFILE_GENERIC) ? bad_profile : good_profile;

  if (good_profile != RESTORE_PROFILE_GENERIC &&
      bad_profile != RESTORE_PROFILE_GENERIC &&
      good_profile != bad_profile) {
    fprintf(stderr,
            "restore: model mismatch (template %s / %s, bad %s / %s)\n",
            *good_model ? good_model : "unknown", restore_profile_name(good_profile),
            *bad_model ? bad_model : "unknown", restore_profile_name(bad_profile));
    return -1;
  }

  if (find_preview_segment(good_tags, good_num, &good_preview) != 0 ||
      find_preview_segment(bad_tags, bad_num, &bad_preview) != 0 ||
      find_raw_segment(good_tags, good_num, &good_preview, active_profile, &good_raw) != 0 ||
      find_raw_segment(bad_tags, bad_num, &bad_preview, active_profile, &bad_raw) != 0)
    return -1;

  good_raw_comp = get_tag_value(good_tags, good_num, good_raw.ifd_index, (uint16_t)TIFF_TAG_COMPRESSION);
  bad_raw_comp  = get_tag_value(bad_tags, bad_num, bad_raw.ifd_index, (uint16_t)TIFF_TAG_COMPRESSION);
  good_raw_w = get_tag_value(good_tags, good_num, good_raw.ifd_index, (uint16_t)TIFF_TAG_IMAGE_WIDTH);
  good_raw_h = get_tag_value(good_tags, good_num, good_raw.ifd_index, (uint16_t)TIFF_TAG_IMAGE_LENGTH);
  bad_raw_w  = get_tag_value(bad_tags, bad_num, bad_raw.ifd_index, (uint16_t)TIFF_TAG_IMAGE_WIDTH);
  bad_raw_h  = get_tag_value(bad_tags, bad_num, bad_raw.ifd_index, (uint16_t)TIFF_TAG_IMAGE_LENGTH);
  good_raw_photo = get_tag_value(good_tags, good_num, good_raw.ifd_index, (uint16_t)TIFF_TAG_PHOTOMETRIC_INTERPRETATION);
  bad_raw_photo  = get_tag_value(bad_tags, bad_num, bad_raw.ifd_index, (uint16_t)TIFF_TAG_PHOTOMETRIC_INTERPRETATION);
  good_raw_spp   = get_tag_value(good_tags, good_num, good_raw.ifd_index, (uint16_t)TIFF_TAG_SAMPLES_PER_PIXEL);
  bad_raw_spp    = get_tag_value(bad_tags, bad_num, bad_raw.ifd_index, (uint16_t)TIFF_TAG_SAMPLES_PER_PIXEL);

  if ((size_t)good_preview.offset + (size_t)good_preview.length > good_size ||
      (size_t)good_raw.offset + (size_t)good_raw.length > good_size ||
      (size_t)bad_preview.offset + (size_t)bad_preview.length > bad_size ||
      (size_t)bad_raw.offset + (size_t)bad_raw.length > bad_size)
    return -1;
  {
    size_t gp0 = (size_t)good_preview.offset, gp1 = gp0 + (size_t)good_preview.length;
    size_t gr0 = (size_t)good_raw.offset, gr1 = gr0 + (size_t)good_raw.length;
    size_t bp0 = (size_t)bad_preview.offset, bp1 = bp0 + (size_t)bad_preview.length;
    size_t br0 = (size_t)bad_raw.offset, br1 = br0 + (size_t)bad_raw.length;
    if (!((gp1 <= gr0) || (gr1 <= gp0)) || !((bp1 <= br0) || (br1 <= bp0)))
      return -1;
  }

  if (good_raw_w && good_raw_h && bad_raw_w && bad_raw_h &&
      (good_raw_w != bad_raw_w || good_raw_h != bad_raw_h)) {
    fprintf(stderr,
            "restore: template/raw dimensions mismatch (%ux%u vs %ux%u); use same model/resolution template\n",
            (unsigned)good_raw_w, (unsigned)good_raw_h,
            (unsigned)bad_raw_w, (unsigned)bad_raw_h);
    return -1;
  }

  /* Keep full template layout to preserve metadata/IFDs that may live after preview/raw. */
  size_t preview_dst_off = (size_t)good_preview.offset;
  size_t raw_dst_off = (size_t)good_raw.offset;
  int append_mode = (bad_preview.length > good_preview.length || bad_raw.length > good_raw.length);
  size_t total = good_size;
  if (append_mode) {
    size_t cursor = good_size;
    int preview_first = ((size_t)good_preview.offset <= (size_t)good_raw.offset);
#define ALIGN4(x) (((x) + 3u) & ~(size_t)3u)
    if (preview_first) {
      cursor = ALIGN4(cursor);
      preview_dst_off = cursor;
      cursor += (size_t)bad_preview.length;
      cursor = ALIGN4(cursor);
      raw_dst_off = cursor;
      cursor += (size_t)bad_raw.length;
    } else {
      cursor = ALIGN4(cursor);
      raw_dst_off = cursor;
      cursor += (size_t)bad_raw.length;
      cursor = ALIGN4(cursor);
      preview_dst_off = cursor;
      cursor += (size_t)bad_preview.length;
    }
#undef ALIGN4
    total = cursor;
    if (total > 0xFFFFFFFFu || preview_dst_off > 0xFFFFFFFFu || raw_dst_off > 0xFFFFFFFFu) {
      fprintf(stderr, "restore: rebuilt file exceeds classic TIFF 32-bit offset limit\n");
      return -1;
    }
  }

  unsigned char *out = (unsigned char *)malloc(total);
  if (!out) return -1;

  memcpy(out, good_buf, good_size);
  if (total > good_size)
    memset(out + good_size, 0, total - good_size);
  /* Wipe template image slots before writing bad payloads so no template pixels remain. */
  memset(out + (size_t)good_preview.offset, 0, (size_t)good_preview.length);
  memset(out + (size_t)good_raw.offset, 0, (size_t)good_raw.length);
  memcpy(out + preview_dst_off, bad_buf + (size_t)bad_preview.offset, (size_t)bad_preview.length);
  memcpy(out + raw_dst_off, bad_buf + (size_t)bad_raw.offset, (size_t)bad_raw.length);

  /* Patch tags to chosen destination offsets (slot or appended) with bad payload lengths. */
  size_t vo;
  vo = good_preview.offset_value_offset;
  if (vo != (size_t)-1 && vo + 4 <= total)
    put32(out + vo, (uint32_t)preview_dst_off, good_little_endian);
  vo = good_preview.length_value_offset;
  if (vo != (size_t)-1 && vo + 4 <= total)
    put32(out + vo, (uint32_t)bad_preview.length, good_little_endian);
  vo = good_raw.offset_value_offset;
  if (vo != (size_t)-1 && vo + 4 <= total)
    put32(out + vo, (uint32_t)raw_dst_off, good_little_endian);
  vo = good_raw.length_value_offset;
  if (vo != (size_t)-1 && vo + 4 <= total)
    put32(out + vo, (uint32_t)bad_raw.length, good_little_endian);

  /* If the selected RAW IFD was exiftool-damaged (Compression=7), fix only that IFD entry. */
  vo = get_tag_value_offset(good_tags, good_num, good_raw.ifd_index, (uint16_t)TIFF_TAG_COMPRESSION);
  if (vo != (size_t)-1 && vo + 2 <= total) {
    uint16_t cval = get16(out + vo, good_little_endian);
    if (cval == BAD_COMPRESSION) {
      put16(out + vo, SONY_ARW_COMPRESSION, good_little_endian);
      patched_selected_raw_compression = 1;
    }
  }
  patched_rawlike_compressions = patch_rawlike_compression_tags(out, total, good_tags, good_num, good_little_endian);
  remapped_tile_entries = remap_tile_arrays_from_strip_mapping(out, total,
                                                              bad_buf, bad_size,
                                                              good_tags, good_num,
                                                              bad_tags, bad_num,
                                                              &good_raw, &bad_raw,
                                                              raw_dst_off,
                                                              good_little_endian);
  if (remapped_tile_entries < 0) {
    free(out);
    return -1;
  }

  if (g_verbose) {
    fprintf(stderr,
            "Restore: profile %s (template model='%s', bad model='%s')\n"
            "Restore: kept template layout (%zu bytes)\n"
            "  Data placement: %s (output %zu bytes)\n"
            "  Preview: IFD%d %s tags %u/%u slot %u->%u at 0x%X -> dst 0x%X\n"
            "  Raw:     IFD%d %s tags %u/%u slot %u->%u at 0x%X -> dst 0x%X (comp good=%u bad=%u, photo good/bad=%u/%u, spp good/bad=%u/%u)\n",
            restore_profile_name(active_profile),
            *good_model ? good_model : "?",
            *bad_model ? bad_model : "?",
            good_size,
            append_mode ? "append-to-EOF (template slots kept zeroed)" : "in-template slots",
            total,
            good_preview.ifd_index, segment_kind_name(good_preview.offset_tag),
            (unsigned)good_preview.offset_tag, (unsigned)good_preview.length_tag,
            (unsigned)good_preview.length, (unsigned)bad_preview.length, (unsigned)good_preview.offset, (unsigned)preview_dst_off,
            good_raw.ifd_index, segment_kind_name(good_raw.offset_tag),
            (unsigned)good_raw.offset_tag, (unsigned)good_raw.length_tag,
            (unsigned)good_raw.length, (unsigned)bad_raw.length, (unsigned)good_raw.offset, (unsigned)raw_dst_off,
            (unsigned)good_raw_comp, (unsigned)bad_raw_comp,
            (unsigned)good_raw_photo, (unsigned)bad_raw_photo,
            (unsigned)good_raw_spp, (unsigned)bad_raw_spp);
    if (patched_selected_raw_compression)
      fprintf(stderr, "  Patched selected RAW IFD Compression 7 -> 32767\n");
    if (patched_rawlike_compressions > 0)
      fprintf(stderr, "  Patched %d additional raw-like Compression tag(s) 7 -> 32767\n",
              patched_rawlike_compressions);
    if (remapped_tile_entries > 0)
      fprintf(stderr, "  Remapped %d tile offset/count entries from selected strip RAW mapping\n",
              remapped_tile_entries);
    if (!same_segment(&good_raw, &bad_raw)) {
      fprintf(stderr,
              "  Note: template RAW segment tags/IFD differ from bad file (template IFD%d %u/%u, bad IFD%d %u/%u)\n",
              good_raw.ifd_index, (unsigned)good_raw.offset_tag, (unsigned)good_raw.length_tag,
              bad_raw.ifd_index, (unsigned)bad_raw.offset_tag, (unsigned)bad_raw.length_tag);
    }
  }

  *out_buf = out;
  *out_size = total;
  return 0;
}

/* Build path for restored output: same dir as bad file, basename_restored.extension */
static int build_restored_path(const char *bad_path, char *out_path, size_t out_size)
{
  const char *last_slash = strrchr(bad_path, '/');
#ifdef _WIN32
  const char *last_bs = strrchr(bad_path, '\\');
  if (last_bs && (!last_slash || last_bs > last_slash))
    last_slash = last_bs;
#endif
  const char *base = last_slash ? last_slash + 1 : bad_path;
  const char *dot   = strrchr(base, '.');
  size_t dir_len = (size_t)(base - bad_path);
  size_t base_name_len = dot ? (size_t)(dot - base) : strlen(base);
  int n;
  if (dir_len > 0)
    n = (int)snprintf(out_path, out_size, "%.*s%.*s_restored%s",
                      (int)dir_len, bad_path, (int)base_name_len, base, dot ? dot : ".ARW");
  else
    n = (int)snprintf(out_path, out_size, "%.*s_restored%s",
                      (int)base_name_len, base, dot ? dot : ".ARW");
  return (n >= 0 && (size_t)n < out_size) ? 0 : -1;
}

/* CSV: escape field (quote if contains comma, quote or newline; double quotes). */
static void csv_put(FILE *fp, const char *s)
{
  int need_quote = 0;
  const char *p = s;
  while (*p) { if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') { need_quote = 1; break; } p++; }
  if (need_quote) fputc('"', fp);
  for (p = s; *p; p++) {
    if (*p == '"') fputc('"', fp);
    fputc((unsigned char)*p, fp);
  }
  if (need_quote) fputc('"', fp);
}

static const char* type_name(uint16_t type)
{
  switch (type) {
    case 1: return "BYTE";
    case 2: return "ASCII";
    case 3: return "SHORT";
    case 4: return "LONG";
    case 5: return "RATIONAL";
    case 7: return "UNDEFINED";
    case 9: return "SLONG";
    case 10: return "SRATIONAL";
    case 11: return "FLOAT";
    case 12: return "DOUBLE";
    default: return "?";
  }
}

/* TIFF/EXIF tag ID -> meaning (common tags in ARW and general TIFF). */
static const char* tag_meaning(uint16_t tag)
{
  switch (tag) {
    case 254: return "NewSubfileType";
    case 255: return "SubfileType";
    case 256: return "ImageWidth";
    case 257: return "ImageLength";
    case 258: return "BitsPerSample";
    case 259: return "Compression";
    case 262: return "PhotometricInterpretation";
    case 263: return "Threshholding";
    case 266: return "FillOrder";
    case 269: return "DocumentName";
    case 270: return "ImageDescription";
    case 271: return "Make";
    case 272: return "Model";
    case 273: return "StripOffsets";
    case 274: return "Orientation";
    case 277: return "SamplesPerPixel";
    case 278: return "RowsPerStrip";
    case 279: return "StripByteCounts";
    case 282: return "XResolution";
    case 283: return "YResolution";
    case 284: return "PlanarConfiguration";
    case 296: return "ResolutionUnit";
    case 301: return "TransferFunction";
    case 305: return "Software";
    case 306: return "DateTime";
    case 315: return "Artist";
    case 318: return "WhitePoint";
    case 319: return "PrimaryChromaticities";
    case 330: return "SubIFD";
    case 513: return "JPEGInterchangeFormat";
    case 514: return "JPEGInterchangeFormatLength";
    case 529: return "YCbCrCoefficients";
    case 530: return "YCbCrSubSampling";
    case 531: return "YCbCrPositioning";
    case 532: return "ReferenceBlackWhite";
    case 33434: return "ExposureTime";
    case 33437: return "FNumber";
    case 34665: return "ExifIFDPointer";
    case 34853: return "GPSInfoIFDPointer";
    case 40965: return "InteropIFDPointer";
    case 41728: return "FileSource";
    case 41985: return "FocalLengthIn35mmFormat";
    case 41986: return "SceneCaptureType";
    default: return "";
  }
}

/* Compare two tag lists and output CSV to fp. */
static void compare_and_output_csv(FILE *fp,
  const char *path_a, const char *path_b)
{
  fprintf(fp, "# File1,%s\n", path_a);
  fprintf(fp, "# File2,%s\n", path_b);
  fprintf(fp, "IFD_Index,Tag_ID,Tag_Hex,Tag_Meaning,Type,Count,Value_File1,Value_File2,Status,Note\n");
  /* Build set of (ifd, tag) from both; for each key output one row. */
  int ia = 0, ib = 0;
  while (ia < g_num_a || ib < g_num_b) {
    int ifd_a = (ia < g_num_a) ? g_tags_a[ia].ifd_index : 999999;
    int ifd_b = (ib < g_num_b) ? g_tags_b[ib].ifd_index : 999999;
    uint16_t tag_a = (ia < g_num_a) ? g_tags_a[ia].tag : 0xFFFF;
    uint16_t tag_b = (ib < g_num_b) ? g_tags_b[ib].tag : 0xFFFF;

    int cmp = 0;
    if (ia >= g_num_a) cmp = 1;
    else if (ib >= g_num_b) cmp = -1;
    else {
      if (ifd_a != ifd_b) cmp = (ifd_a < ifd_b) ? -1 : 1;
      else if (tag_a != tag_b) cmp = (tag_a < tag_b) ? -1 : 1;
    }

    if (cmp <= 0) {
      int ifd = ifd_a;
      uint16_t tag = tag_a;
      uint16_t type_a = (ia < g_num_a) ? g_tags_a[ia].type : 0;
      uint32_t count_a = (ia < g_num_a) ? g_tags_a[ia].count : 0;
      uint32_t val_a  = (ia < g_num_a) ? g_tags_a[ia].value : 0;
      uint32_t val_b  = 0;
      uint16_t type_b = 0;
      uint32_t count_b = 0;
      int in_b = 0;
      if (ib < g_num_b && g_tags_b[ib].ifd_index == ifd && g_tags_b[ib].tag == tag) {
        type_b = g_tags_b[ib].type;
        count_b = g_tags_b[ib].count;
        val_b = g_tags_b[ib].value;
        in_b = 1;
        ib++;
      }
      const char *status = "Only_in_File1";
      const char *note = "";
      if (in_b) {
        if (type_a != type_b || count_a != count_b || val_a != val_b) {
          status = "Different";
          if (tag == TIFF_TAG_COMPRESSION && type_a == TIFF_TYPE_SHORT)
            note = "exiftool_damage_7_vs_32767";
        } else
          status = "Same";
      }

      char va[24], vb[24];
      snprintf(va, sizeof(va), "%u", (unsigned)val_a);
      snprintf(vb, sizeof(vb), "%u", (unsigned)val_b);
      if (!in_b) vb[0] = '\0';

      fprintf(fp, "%d,%u,0x%04X,", ifd, (unsigned)tag, (unsigned)tag);
      csv_put(fp, tag_meaning(tag));
      fprintf(fp, ",%s,%u,", type_name(type_a), (unsigned)count_a);
      csv_put(fp, va);
      fputc(',', fp);
      csv_put(fp, vb);
      fprintf(fp, ",%s,%s\n", status, note);
      ia++;
    } else {
      int ifd = ifd_b;
      uint16_t tag = tag_b;
      uint16_t type_b = g_tags_b[ib].type;
      uint32_t count_b = g_tags_b[ib].count;
      uint32_t val_b = g_tags_b[ib].value;
      fprintf(fp, "%d,%u,0x%04X,", ifd, (unsigned)tag, (unsigned)tag);
      csv_put(fp, tag_meaning(tag));
      fprintf(fp, ",%s,%u,", type_name(type_b), (unsigned)count_b);
      csv_put(fp, "");
      fputc(',', fp);
      char vb[24];
      snprintf(vb, sizeof(vb), "%u", (unsigned)val_b);
      csv_put(fp, vb);
      fprintf(fp, ",Only_in_File2,\n");
      ib++;
    }
  }
}

/* Walk IFD chain and patch any Compression=7 to 32767. Returns number of patches. */
static int patch_compression_in_ifd(unsigned char *buf, size_t buf_size,
                                    uint32_t ifd0_offset, int little_endian)
{
  int patch_count = 0;
  uint32_t next_ifd = ifd0_offset;

  while (next_ifd != 0 && next_ifd + 2 <= buf_size) {
    uint16_t num_entries = get16(buf + next_ifd, little_endian);
    if (num_entries > 512) /* sanity */
      break;

    size_t entries_end = next_ifd + 2 + (size_t)num_entries * 12;
    if (entries_end + 4 > buf_size) /* next IFD offset */
      break;

    for (uint16_t i = 0; i < num_entries; i++) {
      size_t entry_off = next_ifd + 2 + (size_t)i * 12;
      if (entry_off + 12 > buf_size)
        break;

      uint16_t tag   = get16(buf + entry_off + 0, little_endian);
      uint16_t type  = get16(buf + entry_off + 2, little_endian);
      /* uint32_t count = get32(buf + entry_off + 4, little_endian); */
      size_t value_off = entry_off + 8;

      if (tag == TIFF_TAG_COMPRESSION && type == TIFF_TYPE_SHORT) {
        uint16_t val = get16(buf + value_off, little_endian);
        if (val == BAD_COMPRESSION) {
          put16(buf + value_off, SONY_ARW_COMPRESSION, little_endian);
          patch_count++;
          if (g_verbose)
            fprintf(stderr, "  Patched Compression 7 -> 32767 at IFD offset 0x%x, entry %u\n",
                    (unsigned)next_ifd, (unsigned)i);
        }
      }
    }

    next_ifd = get32(buf + entries_end, little_endian);
    if (next_ifd == 0)
      break;
  }

  return patch_count;
}

/* Parse TIFF header and run patch on IFD chain. Returns patch count or -1 on error. */
static int patch_file_buffer(unsigned char *buf, size_t buf_size)
{
  if (buf_size < 8)
    return -1;

  int little_endian;
  if (buf[0] == 0x49 && buf[1] == 0x49)
    little_endian = 1;
  else if (buf[0] == 0x4d && buf[1] == 0x4d)
    little_endian = 0;
  else
    return -1;

  uint16_t magic = get16(buf + 2, little_endian);
  if (magic != 42)
    return -1;

  uint32_t ifd0 = get32(buf + 4, little_endian);
  if (ifd0 >= buf_size)
    return -1;

  return patch_compression_in_ifd(buf, buf_size, ifd0, little_endian);
}

/* Build output path: same dir, basename_fix.extension */
static int build_output_path(const char *input, char *output, size_t out_size)
{
  const char *last_slash = strrchr(input, '/');
#ifdef _WIN32
  const char *last_bs = strrchr(input, '\\');
  if (last_bs && (!last_slash || last_bs > last_slash))
    last_slash = last_bs;
#endif
  const char *base = last_slash ? last_slash + 1 : input;
  const char *dot  = strrchr(base, '.');

  size_t dir_len = (size_t)(base - input);
  size_t base_name_len = dot ? (size_t)(dot - base) : strlen(base);

  int n;
  if (dir_len > 0) {
    n = (int)snprintf(output, out_size, "%.*s%.*s_fix%s",
                      (int)dir_len, input,
                      (int)base_name_len, base,
                      dot ? dot : ".ARW");
  } else {
    n = (int)snprintf(output, out_size, "%.*s_fix%s",
                      (int)base_name_len, base,
                      dot ? dot : ".ARW");
  }
  return (n >= 0 && (size_t)n < out_size) ? 0 : -1;
}

static int load_file(const char *path, unsigned char **out_buf, size_t *out_size)
{
  FILE *fp = fopen(path, "rb");
  if (!fp) return -1;
  if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
  long sz = ftell(fp);
  if (sz < 0 || sz > (long)(1024 * 1024 * 1024)) { fclose(fp); return -1; }
  rewind(fp);
  unsigned char *buf = (unsigned char *)malloc((size_t)sz);
  if (!buf) { fclose(fp); return -1; }
  if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) { free(buf); fclose(fp); return -1; }
  fclose(fp);
  *out_buf = buf;
  *out_size = (size_t)sz;
  return 0;
}

#define TEMPLATE_NAME "arw_fix_template.ARW"
#define TEMPLATE_A12_NAME "arw_fix_template_a12.ARW"
#define TEMPLATE_A7M5_NAME "arw_fix_template_a7m5.ARW"

static int file_exists_readable(const char *path)
{
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  fclose(f);
  return 1;
}

static const char *path_basename_ptr(const char *path)
{
  const char *last_slash = strrchr(path, '/');
#ifdef _WIN32
  const char *last_bs = strrchr(path, '\\');
  if (last_bs && (!last_slash || last_bs > last_slash))
    last_slash = last_bs;
#endif
  return last_slash ? last_slash + 1 : path;
}

static int is_template_like_path(const char *path)
{
  const char *base = path_basename_ptr(path);
  const char *dot = strrchr(base, '.');
  if (strncmp(base, "arw_fix_template", 16) != 0)
    return 0;
  if (!dot)
    return 1;
  return (strcmp(dot, ".ARW") == 0 || strcmp(dot, ".arw") == 0);
}

static int build_sibling_path(const char *ref_path, const char *new_name, char *out_path, size_t out_size)
{
  const char *base = path_basename_ptr(ref_path);
  size_t dir_len = (size_t)(base - ref_path);
  int n;
  if (dir_len > 0)
    n = (int)snprintf(out_path, out_size, "%.*s%s", (int)dir_len, ref_path, new_name);
  else
    n = (int)snprintf(out_path, out_size, "%s", new_name);
  return (n >= 0 && (size_t)n < out_size) ? 0 : -1;
}

static const char *template_name_for_profile(restore_profile_t profile)
{
  switch (profile) {
    case RESTORE_PROFILE_A12_ILCE_1M2: return TEMPLATE_A12_NAME;
    case RESTORE_PROFILE_A7M5_ILCE_7M5: return TEMPLATE_A7M5_NAME;
    default: return TEMPLATE_NAME;
  }
}

/* Resolve named layout template path: current dir, then exe directory. */
static int resolve_named_template_path(const char *argv0, const char *template_name,
                                       char *out_path, size_t out_size)
{
  if (out_size < 32) return -1;
  if (file_exists_readable(template_name)) {
    strncpy(out_path, template_name, out_size - 1);
    out_path[out_size - 1] = '\0';
    return 0;
  }
  {
    const char *slash = strrchr(argv0, '/');
#ifdef _WIN32
    const char *bs = strrchr(argv0, '\\');
    if (bs && (!slash || bs > slash)) slash = bs;
#endif
    if (slash) {
      size_t dirlen = (size_t)(slash - argv0 + 1);
      if (dirlen + strlen(template_name) < out_size) {
        memcpy(out_path, argv0, dirlen);
        strcpy(out_path + dirlen, template_name);
        if (file_exists_readable(out_path))
          return 0;
      }
    }
  }
  return -1;
}

/* Resolve layout template path: current dir, then exe directory. Puts path in out_path, max out_size. Returns 0 if found. */
static int resolve_template_path(const char *argv0, char *out_path, size_t out_size)
{
  return resolve_named_template_path(argv0, TEMPLATE_NAME, out_path, out_size);
}

static int resolve_template_path_for_profile(const char *argv0, restore_profile_t profile,
                                             char *out_path, size_t out_size)
{
  const char *primary = template_name_for_profile(profile);
  if (resolve_named_template_path(argv0, primary, out_path, out_size) == 0)
    return 0;
  if (profile != RESTORE_PROFILE_GENERIC)
    return resolve_named_template_path(argv0, TEMPLATE_NAME, out_path, out_size);
  return -1;
}

int main(int argc, char **argv)
{
  const char *me = argv[0] ? argv[0] : "arw_fix";
  if (argc < 2) {
    fprintf(stderr, "Usage:\n");
    fprintf(stderr, "  Fix:     %s <input.ARW> [-v]\n", me);
    fprintf(stderr, "  Compare: %s <file1> <file2>   (CSV to stdout)\n", me);
    fprintf(stderr, "  Restore: %s --restore <bad.ARW> [good.ARW]\n", me);
    fprintf(stderr, "           If good.ARW omitted, uses " TEMPLATE_NAME " (layout reference).\n");
    fprintf(stderr, "Fix: filename_fix.ARW. Restore: filename_restored.ARW.\n");
    return 1;
  }

  int restore_mode = 0;
  const char *input_path = NULL;
  const char *input_path2 = NULL;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0)
      g_verbose = 1;
    else if (strcmp(argv[i], "--restore") == 0)
      restore_mode = 1;
    else if (!input_path)
      input_path = argv[i];
    else if (!input_path2)
      input_path2 = argv[i];
    else {
      fprintf(stderr, "%s: unexpected argument '%s'\n", me, argv[i]);
      return 1;
    }
  }

  /* Restore mode: --restore <bad> [good]. If no good file, use template (layout baked once). */
  if (restore_mode && input_path) {
    const char *bad_path = input_path;
    char template_path_buf[4096];
    char auto_template_path_buf[4096];
    const char *good_path = input_path2;
    unsigned char *good_buf = NULL, *bad_buf = NULL;
    size_t good_size = 0, bad_size = 0;
    char bad_model[64];
    restore_profile_t bad_profile;

    if (load_file(bad_path, &bad_buf, &bad_size) != 0) {
      fprintf(stderr, "%s: cannot read bad file %s\n", me, bad_path);
      return 1;
    }
    if (collect_tiff_structure(bad_buf, bad_size, g_tags_a, MAX_TIFF_TAGS, &g_num_a) != 0) {
      fprintf(stderr, "%s: not valid TIFF/ARW (bad): %s\n", me, bad_path);
      free(bad_buf);
      return 1;
    }
    bad_profile = detect_restore_profile(bad_buf, bad_size, g_tags_a, g_num_a, bad_model, sizeof(bad_model));

    if (!good_path) {
      if (resolve_template_path_for_profile(argv[0], bad_profile, template_path_buf, sizeof(template_path_buf)) != 0) {
        fprintf(stderr, "%s: --restore with one file requires " TEMPLATE_NAME " as layout reference.\n", me);
        if (bad_profile != RESTORE_PROFILE_GENERIC)
          fprintf(stderr, "  Tried model-specific template %s and fallback " TEMPLATE_NAME ".\n",
                  template_name_for_profile(bad_profile));
        fprintf(stderr, "  Copy a good ARW (opens in Sony viewer) to " TEMPLATE_NAME " (or model-specific template) in current dir or exe dir.\n");
        free(bad_buf);
        return 1;
      }
      good_path = template_path_buf;
      if (g_verbose)
        fprintf(stderr, "Using layout template: %s\n", good_path);
    } else if (is_template_like_path(good_path) && bad_profile != RESTORE_PROFILE_GENERIC) {
      const char *wanted_name = template_name_for_profile(bad_profile);
      if (strcmp(path_basename_ptr(good_path), wanted_name) != 0 &&
          build_sibling_path(good_path, wanted_name, auto_template_path_buf, sizeof(auto_template_path_buf)) == 0 &&
          file_exists_readable(auto_template_path_buf)) {
        if (g_verbose)
          fprintf(stderr, "Auto-switched template by bad model %s: %s -> %s\n",
                  *bad_model ? bad_model : "unknown", good_path, auto_template_path_buf);
        good_path = auto_template_path_buf;
      }
    }

    if (load_file(good_path, &good_buf, &good_size) != 0) {
      fprintf(stderr, "%s: cannot read good file %s\n", me, good_path);
      free(bad_buf);
      return 1;
    }
    if (collect_tiff_structure(good_buf, good_size, g_tags_b, MAX_TIFF_TAGS, &g_num_b) != 0) {
      fprintf(stderr, "%s: not valid TIFF/ARW (good): %s\n", me, good_path);
      free(good_buf); free(bad_buf);
      return 1;
    }
    int good_le = (good_buf[0] == 0x49 && good_buf[1] == 0x49);
    unsigned char *restored_buf = NULL;
    size_t restored_size = 0;
    if (restore_layout(good_buf, good_size, bad_buf, bad_size,
                      g_tags_b, g_num_b, g_tags_a, g_num_a, good_le,
                      &restored_buf, &restored_size) != 0) {
      fprintf(stderr, "%s: restore failed (missing raw/preview tags, incompatible layout, or invalid bounds)\n", me);
      free(good_buf); free(bad_buf);
      return 1;
    }
    free(good_buf);
    free(bad_buf);
    char out_path[4096];
    if (build_restored_path(bad_path, out_path, sizeof(out_path)) != 0) {
      fprintf(stderr, "%s: output path too long\n", me);
      free(restored_buf);
      return 1;
    }
    FILE *out = fopen(out_path, "wb");
    if (!out) {
      perror(out_path);
      free(restored_buf);
      return 1;
    }
    if (fwrite(restored_buf, 1, restored_size, out) != restored_size) {
      fprintf(stderr, "%s: write error\n", me);
      fclose(out);
      free(restored_buf);
      return 1;
    }
    fclose(out);
    free(restored_buf);
    if (g_verbose)
      fprintf(stderr, "Restored layout: %s\n", out_path);
    else
      printf("%s\n", out_path);
    return 0;
  }

  /* Compare mode: 2 files, no --restore */
  if (input_path && input_path2 && !restore_mode) {
    unsigned char *buf_a = NULL, *buf_b = NULL;
    size_t size_a = 0, size_b = 0;
    if (load_file(input_path, &buf_a, &size_a) != 0) {
      fprintf(stderr, "%s: cannot read %s\n", me, input_path);
      return 1;
    }
    if (load_file(input_path2, &buf_b, &size_b) != 0) {
      fprintf(stderr, "%s: cannot read %s\n", me, input_path2);
      free(buf_a);
      return 1;
    }
    if (collect_tiff_structure(buf_a, size_a, g_tags_a, MAX_TIFF_TAGS, &g_num_a) != 0) {
      fprintf(stderr, "%s: not valid TIFF/ARW: %s\n", me, input_path);
      free(buf_a); free(buf_b);
      return 1;
    }
    if (collect_tiff_structure(buf_b, size_b, g_tags_b, MAX_TIFF_TAGS, &g_num_b) != 0) {
      fprintf(stderr, "%s: not valid TIFF/ARW: %s\n", me, input_path2);
      free(buf_a); free(buf_b);
      return 1;
    }
    free(buf_a);
    free(buf_b);
    compare_and_output_csv(stdout, input_path, input_path2);
    return 0;
  }

  if (restore_mode && !input_path) {
    fprintf(stderr, "%s: --restore requires <bad.ARW> and optionally <good.ARW> or " TEMPLATE_NAME "\n", me);
    return 1;
  }

  if (!input_path) {
    fprintf(stderr, "%s: no input file given\n", me);
    return 1;
  }

  FILE *fp = fopen(input_path, "rb");
  if (!fp) {
    perror(input_path);
    return 1;
  }

  if (fseek(fp, 0, SEEK_END) != 0) {
    perror("fseek");
    fclose(fp);
    return 1;
  }
  long file_size = ftell(fp);
  if (file_size < 0 || file_size > (long)(1024 * 1024 * 1024)) {
    fprintf(stderr, "%s: invalid or too large file size\n", me);
    fclose(fp);
    return 1;
  }
  rewind(fp);

  size_t size = (size_t)file_size;
  unsigned char *buf = (unsigned char *)malloc(size);
  if (!buf) {
    fprintf(stderr, "%s: out of memory\n", me);
    fclose(fp);
    return 1;
  }

  if (fread(buf, 1, size, fp) != size) {
    fprintf(stderr, "%s: read error\n", me);
    free(buf);
    fclose(fp);
    return 1;
  }
  fclose(fp);

  int n = patch_file_buffer(buf, size);
  if (n < 0) {
    fprintf(stderr, "%s: not a valid TIFF/ARW or parse error\n", me);
    free(buf);
    return 1;
  }

  if (n == 0) {
    if (g_verbose)
      fprintf(stderr, "%s: no Compression=7 tag found, file unchanged\n", me);
    free(buf);
    return 0;
  }

  char out_path[4096];
  if (build_output_path(input_path, out_path, sizeof(out_path)) != 0) {
    fprintf(stderr, "%s: output path too long\n", me);
    free(buf);
    return 1;
  }

  FILE *out = fopen(out_path, "wb");
  if (!out) {
    perror(out_path);
    free(buf);
    return 1;
  }

  if (fwrite(buf, 1, size, out) != size) {
    fprintf(stderr, "%s: write error\n", me);
    fclose(out);
    free(buf);
    return 1;
  }
  fclose(out);
  free(buf);

  if (g_verbose)
    fprintf(stderr, "Patched %d tag(s), wrote %s\n", n, out_path);
  else
    printf("%s\n", out_path);

  return 0;
}
