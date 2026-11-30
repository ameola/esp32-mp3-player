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

// For std::vector and friends: elements in PSRAM (internal RAM without it).
template <typename T>
struct PsramAllocator {
  using value_type = T;
  PsramAllocator() = default;
  template <typename U>
  PsramAllocator(const PsramAllocator<U> &) {}
  T *allocate(size_t n) {
    void *p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(n * sizeof(T));
    if (!p) abort();
    return static_cast<T *>(p);
  }
  void deallocate(T *p, size_t) { free(p); }
  template <typename U>
  bool operator==(const PsramAllocator<U> &) const { return true; }
  template <typename U>
  bool operator!=(const PsramAllocator<U> &) const { return false; }
};
