/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_DETAIL_DCACHE_H
#define WIRELINK_ZEPHYR_DETAIL_DCACHE_H

#include "wirelink/span.h"
#include <zephyr/cache.h>
#if defined(CONFIG_DCACHE) && defined(CONFIG_CACHE_ESP32)
#include <esp_cache.h>
#endif

static inline size_t wl_zephyr_dcache_line(wl_span_t span) {
#if defined(CONFIG_DCACHE)
  if (!span.data || !span.length || sys_cache_is_ptr_uncached(span.data)) return 0U;
#if defined(CONFIG_CACHE_CAN_SAY_MEM_COHERENCE)
  if (sys_cache_is_mem_coherent(span.data)) return 0U;
#endif
#if defined(CONFIG_CACHE_ESP32)
  size_t first = esp_cache_get_line_size_by_addr(span.data);
  size_t last = esp_cache_get_line_size_by_addr(span.data + span.length - 1U);
  return MAX(first, last);
#else
  return sys_cache_data_line_size_get();
#endif
#else
  (void)span;
  return 0U;
#endif
}

static inline int wl_zephyr_dcache_invd(void *data, size_t length, size_t line) {
  if (line == 0U || length == 0U) return 0;
  uintptr_t start = ROUND_DOWN((uintptr_t)data, line);
  size_t size = ROUND_UP((uintptr_t)data - start + length, line);
  return sys_cache_data_invd_range((void *)start, size);
}

static inline int wl_zephyr_dcache_flush(void *data, size_t length, size_t line) {
  if (line == 0U || length == 0U) return 0;
  uintptr_t start = ROUND_DOWN((uintptr_t)data, line);
  size_t size = ROUND_UP((uintptr_t)data - start + length, line);
  return sys_cache_data_flush_range((void *)start, size);
}
#endif
