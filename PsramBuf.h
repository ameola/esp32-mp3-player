#pragma once
// Working buffers that aren't on a hot path (indexing, tag reading,
// downloads, the letter strip) go in PSRAM, keeping internal RAM for what
// has to be there: WiFi, Bluetooth, DMA and the decoder. Allocated on first
// use (PSRAM is set up after static constructors run) and kept; internal
// RAM if there's no PSRAM.
#include <esp_heap_caps.h>
#include <stdlib.h>

template <typename T>
T *psramArray(size_t count) {
  void *p = heap_caps_malloc(count * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = malloc(count * sizeof(T));
  if (!p) abort();  // a few KB, once: out of memory this early is a bug
  return static_cast<T *>(p);
}
