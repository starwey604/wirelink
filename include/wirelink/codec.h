/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_CODEC_H
#define WIRELINK_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef WL_HOT_ATTR
#define WL_HOT_ATTR
#endif

#define WL_CODEC_MAX_FIELDS 256U

typedef struct {
  const uint8_t *data;
  size_t length;
} wl_codec_bytes_t;

typedef struct {
  const char *data;
  size_t length;
} wl_codec_string_t;

/* The returned view borrows a non-NULL, NUL-terminated string. */
static inline wl_codec_string_t wl_codec_str(const char *cstr) {
  const wl_codec_string_t value = {cstr, strlen(cstr)};
  return value;
}

#define WL_STR(literal) wl_codec_str(literal)

/* max_len excludes the string terminator; buf has at least max_len + 1 bytes.
 * Both setters leave the length and destination unchanged on failure. */
static inline bool wl_codec_inline_str_set(size_t *out_len, char *buf,
                                            size_t max_len, const char *cstr) {
  if (out_len == NULL || buf == NULL || cstr == NULL) return false;
  size_t length = 0U;
  while (cstr[length] != '\0') {
    if (length == max_len) return false;
    ++length;
  }
  memmove(buf, cstr, length + 1U);
  *out_len = length;
  return true;
}

static inline bool wl_codec_inline_bytes_set(size_t *out_len, uint8_t *buf,
                                              size_t max_len, const void *data,
                                              size_t length) {
  if (out_len == NULL || buf == NULL || length > max_len ||
      (data == NULL && length != 0U)) return false;
  if (length != 0U) memmove(buf, data, length);
  *out_len = length;
  return true;
}

typedef int32_t wl_codec_status_t;
enum {
  WL_CODEC_OK = 0,
  WL_CODEC_ERR_MALFORMED,
  WL_CODEC_ERR_OVERFLOW,
  WL_CODEC_ERR_CAPACITY,
  WL_CODEC_ERR_WIRE_TYPE,
  WL_CODEC_ERR_DUPLICATE_FIELD,
  WL_CODEC_ERR_UTF8,
  WL_CODEC_ERR_INVALID_VALUE,
  WL_CODEC_ERR_MISSING_REQUIRED_FIELD
};

typedef enum wl_codec_kind {
  WL_CODEC_KIND_UINT32 = 0,
  WL_CODEC_KIND_INT32 = 1,
  WL_CODEC_KIND_SINT32 = 2,
  WL_CODEC_KIND_UINT64 = 3,
  WL_CODEC_KIND_INT64 = 4,
  WL_CODEC_KIND_SINT64 = 5,
  WL_CODEC_KIND_FIXED32 = 6,
  WL_CODEC_KIND_FIXED64 = 7,
  WL_CODEC_KIND_FLOAT32 = 8,
  WL_CODEC_KIND_FLOAT64 = 9,
  WL_CODEC_KIND_BOOL = 10,
  WL_CODEC_KIND_BYTES = 11,
  WL_CODEC_KIND_STRING = 12,
  WL_CODEC_KIND_INLINE_BYTES = 13,
  WL_CODEC_KIND_INLINE_STRING = 14,
  WL_CODEC_KIND_ENUM = 15,
  WL_CODEC_KIND_MESSAGE = 16
} wl_codec_kind_t;

typedef enum wl_codec_card {
  WL_CODEC_CARD_OPTIONAL = 0,
  WL_CODEC_CARD_REQUIRED = 1,
  WL_CODEC_CARD_REPEATED = 2,
  WL_CODEC_CARD_PACKED = 3,
  WL_CODEC_CARD_REQUIRED_PACKED = 4,
  WL_CODEC_CARD_BOUNDED_REPEATED = 5
} wl_codec_card_t;

typedef enum wl_codec_lookup {
  WL_CODEC_LOOKUP_LINEAR = 0,
  WL_CODEC_LOOKUP_DENSE = 1,
  WL_CODEC_LOOKUP_BINARY = 2
} wl_codec_lookup_t;

typedef struct wl_codec_desc wl_codec_desc_t;

typedef void (*wl_codec_clear_fn)(void *msg);
typedef wl_codec_status_t (*wl_codec_measure_fn)(const void *msg,
                                                 size_t *out_size);
typedef wl_codec_status_t (*wl_codec_encode_fn)(const void *msg, uint8_t *out,
                                                size_t out_capacity,
                                                size_t *out_length);
typedef wl_codec_status_t (*wl_codec_decode_fn)(const uint8_t *input,
                                                size_t input_length, void *out);

/* Bounded repeated: offset addresses the inline array, count_offset its size_t
 * count, and capacity_offset is the literal capacity. Inline string/bytes
 * elements use presence_offset for their data offset within each element. */
typedef struct wl_codec_field {
  uint16_t number;
  uint8_t kind;
  uint8_t cardinality;
  uint8_t wire_type;
  uint8_t scalar_size;
  uint8_t is_signed;
  uint8_t key_len;
  uint8_t key[3];
  uint8_t has_default;
  uint16_t presence_offset;
  uint16_t offset;
  uint16_t count_offset;
  uint16_t capacity_offset;
  uint32_t max_length;
  uint32_t element_stride;
  uint64_t default_bits;
  const char *string_default;
  const wl_codec_desc_t *child;
} wl_codec_field_t;

struct wl_codec_desc {
  const wl_codec_field_t *fields;
  size_t field_count;
  size_t struct_size;
  size_t presence_bytes;
  uint16_t min_number;
  uint16_t max_number;
  uint8_t lookup;
  uint8_t has_repeated; /* This message or a child needs external repeated storage. */
  const uint16_t *dense_map;
  wl_codec_clear_fn clear;
  wl_codec_measure_fn measure;
  wl_codec_encode_fn encode;
  wl_codec_decode_fn decode;
};

WL_HOT_ATTR wl_codec_status_t wl_codec_getv_slow(const uint8_t **cursor,
                                                 const uint8_t *end,
                                                 uint64_t *out);
WL_HOT_ATTR uint8_t *wl_codec_putv_slow(uint8_t *cursor, uint64_t value);
WL_HOT_ATTR size_t wl_codec_vsize_slow(uint64_t value);
WL_HOT_ATTR wl_codec_status_t wl_codec_utf8(const uint8_t *data, size_t length);
WL_HOT_ATTR wl_codec_status_t wl_codec_skip(const uint8_t **cursor,
                                            const uint8_t *end,
                                            uint8_t wire_type);
WL_HOT_ATTR const wl_codec_field_t *
wl_codec_find_field(const wl_codec_desc_t *desc, uint16_t number);
WL_HOT_ATTR void wl_codec_clear(const wl_codec_desc_t *desc, void *msg);
WL_HOT_ATTR wl_codec_status_t wl_codec_measure(const wl_codec_desc_t *desc,
                                               const void *msg,
                                               size_t *out_size);
WL_HOT_ATTR wl_codec_status_t wl_codec_encode(const wl_codec_desc_t *desc,
                                              const void *msg, uint8_t *out,
                                              size_t out_capacity,
                                              size_t *out_length);
WL_HOT_ATTR wl_codec_status_t wl_codec_decode(const wl_codec_desc_t *desc,
                                              const uint8_t *input,
                                              size_t input_length, void *out,
                                              void *scratch);
/* Generated Node callback locals: tagged, self-contained descriptors only.
 * On failure discard dst; the ordinary decode above commits only on success. */
#define WL_CODEC_HAS_LOCAL_DECODE 1
WL_HOT_ATTR wl_codec_status_t wl_codec_decode_local(const wl_codec_desc_t *desc,
                                                    const uint8_t *input,
                                                    size_t input_length, void *dst);
WL_HOT_ATTR wl_codec_status_t
wl_codec_positional_measure(const wl_codec_desc_t *desc, const void *msg,
                            size_t *out_size);
WL_HOT_ATTR wl_codec_status_t
wl_codec_positional_encode(const wl_codec_desc_t *desc, const void *msg,
                           uint8_t *out, size_t out_capacity,
                           size_t *out_length);
WL_HOT_ATTR wl_codec_status_t
wl_codec_positional_decode(const wl_codec_desc_t *desc, const uint8_t *input,
                           size_t input_length, void *out, void *scratch);

static inline wl_codec_status_t wl_codec_getv(const uint8_t **cursor,
                                              const uint8_t *end,
                                              uint64_t *out) {
  if (*cursor != NULL && end != NULL && *cursor < end &&
      (**cursor & 0x80U) == 0U) {
    *out = *(*cursor)++;
    return WL_CODEC_OK;
  }
  return wl_codec_getv_slow(cursor, end, out);
}

static inline uint8_t *wl_codec_putv(uint8_t *cursor, uint64_t value) {
  if (value < 0x80U) {
    *cursor++ = (uint8_t)value;
    return cursor;
  }
  return wl_codec_putv_slow(cursor, value);
}

/* Accelerates mismatched-alignment bulk byte copies on ARM cores with hardware
 * unaligned access without violating strict C11 aliasing rules. */
static inline void wl_codec_copy_bytes(void *dst, const void *src, size_t n) {
  if (n == 0U) return;
#if defined(__ARM_FEATURE_UNALIGNED) && (__ARM_FEATURE_UNALIGNED != 0)
  if (n >= 16U && ((((uintptr_t)dst ^ (uintptr_t)src) & 3U) != 0U)) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    do {
      uint32_t w0, w1, w2, w3;
      memcpy(&w0, s, 4U);
      memcpy(&w1, s + 4U, 4U);
      memcpy(&w2, s + 8U, 4U);
      memcpy(&w3, s + 12U, 4U);
      memcpy(d, &w0, 4U);
      memcpy(d + 4U, &w1, 4U);
      memcpy(d + 8U, &w2, 4U);
      memcpy(d + 12U, &w3, 4U);
      s += 16U;
      d += 16U;
      n -= 16U;
    } while (n >= 16U);
    while (n >= 4U) {
      uint32_t w;
      memcpy(&w, s, 4U);
      memcpy(d, &w, 4U);
      s += 4U;
      d += 4U;
      n -= 4U;
    }
    while (n != 0U) {
      *d++ = *s++;
      --n;
    }
    return;
  }
#endif
  memcpy(dst, src, n);
}

static inline size_t wl_codec_vsize(uint64_t value) {
  if (value < 0x80U) {
    return 1U;
  }
  return wl_codec_vsize_slow(value);
}

static inline uint32_t wl_codec_zz32(int32_t value) {
  return ((uint32_t)value << 1U) ^ ((uint32_t)0 - ((uint32_t)value >> 31U));
}

static inline int32_t wl_codec_unzz32(uint32_t value) {
  return (int32_t)((value >> 1U) ^ ((uint32_t)0 - (value & 1U)));
}

static inline uint64_t wl_codec_zz64(int64_t value) {
  return ((uint64_t)value << 1U) ^ ((uint64_t)0 - ((uint64_t)value >> 63U));
}

static inline int64_t wl_codec_unzz64(uint64_t value) {
  return (int64_t)((value >> 1U) ^ ((uint64_t)0 - (value & 1U)));
}

static inline uint32_t wl_codec_get_le32(const uint8_t *in) {
  return (uint32_t)in[0] | ((uint32_t)in[1] << 8U) |
         ((uint32_t)in[2] << 16U) | ((uint32_t)in[3] << 24U);
}

static inline void wl_codec_put_le32(uint8_t *out, uint32_t value) {
  out[0] = (uint8_t)value;
  out[1] = (uint8_t)(value >> 8U);
  out[2] = (uint8_t)(value >> 16U);
  out[3] = (uint8_t)(value >> 24U);
}

static inline uint64_t wl_codec_get_le64(const uint8_t *in) {
  return (uint64_t)in[0] | ((uint64_t)in[1] << 8U) |
         ((uint64_t)in[2] << 16U) | ((uint64_t)in[3] << 24U) |
         ((uint64_t)in[4] << 32U) | ((uint64_t)in[5] << 40U) |
         ((uint64_t)in[6] << 48U) | ((uint64_t)in[7] << 56U);
}

static inline void wl_codec_put_le64(uint8_t *out, uint64_t value) {
  out[0] = (uint8_t)value;
  out[1] = (uint8_t)(value >> 8U);
  out[2] = (uint8_t)(value >> 16U);
  out[3] = (uint8_t)(value >> 24U);
  out[4] = (uint8_t)(value >> 32U);
  out[5] = (uint8_t)(value >> 40U);
  out[6] = (uint8_t)(value >> 48U);
  out[7] = (uint8_t)(value >> 56U);
}

#ifdef __cplusplus
}
#endif

#endif
