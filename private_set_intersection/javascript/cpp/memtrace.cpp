// Bench only, linked into wasm_node_memtrace.js and nothing else: a
// tracking layer over emmalloc that attributes the linear memory one PSI call
// grows to the owner tag (cpp/util/mem_tag.h) live at each allocation.
//
// malloc and its family are defined here as strong symbols over emmalloc's weak
// aliases, and forward to emmalloc unchanged, so the heap layout and its growth
// are the shipped allocator's. The tracking table is allocated by MemTraceStart
// before the call is measured, and nothing here allocates while tracking.
//
// At every growth of the linear memory the per-tag live counts are copied, so
// the copy taken at the last growth is the live set at the moment the memory
// reached its final size.

#ifndef PSI_MEMTRACE
#define PSI_MEMTRACE
#endif

#include <emscripten/bind.h>
#include <emscripten/emmalloc.h>
#include <emscripten/heap.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "private_set_intersection/cpp/util/mem_tag.h"

namespace psi_memtrace {
int g_tag = kOther;
}  // namespace psi_memtrace

namespace {

using psi_memtrace::kTagCount;

constexpr std::uint32_t kRegionHeader = 2 * sizeof(std::size_t);
constexpr std::uint32_t kHistSizes = 1024;

struct Entry {
  std::uint32_t ptr;
  std::uint32_t requested;
  std::uint32_t region;
  std::uint32_t tag;
};

struct TagStats {
  std::uint32_t count;
  double requested;
  double region;
  std::uint32_t large_count;
  double large_requested;
  std::uint32_t large_max;
  std::uint32_t hist[kHistSizes];
};

struct Snapshot {
  double seq;
  std::uint32_t heap_size;
  std::uint32_t sbrk_top;
  std::uint32_t dynamic_heap;
  std::uint32_t free_payload;
  std::uint32_t free_regions;
  std::uint32_t live_count;
  double live_requested;
  double live_region;
  std::uint32_t untracked_freed_count;
  double untracked_freed_region;
  TagStats tags[kTagCount];
};

bool g_active = false;
Entry* g_table = nullptr;
std::uint32_t g_mask = 0;
std::uint32_t g_shift = 0;
double g_seq = 0;
std::uint32_t g_last_heap = 0;
std::uint32_t g_table_overflow = 0;
std::uint32_t g_growths = 0;
double g_max_live_region = 0;
double g_max_live_seq = 0;
Snapshot g_live;
Snapshot g_base;
Snapshot g_at_growth;

std::uint32_t Home(std::uint32_t ptr) {
  return ((ptr >> 3) * 2654435761u) >> g_shift;
}

Entry* Find(std::uint32_t ptr) {
  for (std::uint32_t i = Home(ptr);; i = (i + 1) & g_mask) {
    if (g_table[i].ptr == ptr) return &g_table[i];
    if (g_table[i].ptr == 0) return nullptr;
  }
}

void Erase(Entry* entry) {
  std::uint32_t i = static_cast<std::uint32_t>(entry - g_table);
  std::uint32_t j = i;
  for (;;) {
    j = (j + 1) & g_mask;
    if (g_table[j].ptr == 0) break;
    const std::uint32_t k = Home(g_table[j].ptr);
    const bool stays = (i <= j) ? (i < k && k <= j) : (i < k || k <= j);
    if (!stays) {
      g_table[i] = g_table[j];
      i = j;
    }
  }
  g_table[i].ptr = 0;
}

void Count(TagStats& stats, std::uint32_t requested, std::uint32_t region,
           int sign) {
  stats.count += sign;
  stats.requested += sign * static_cast<double>(requested);
  stats.region += sign * static_cast<double>(region);
  if (requested < kHistSizes) {
    stats.hist[requested] += sign;
  } else {
    stats.large_count += sign;
    stats.large_requested += sign * static_cast<double>(requested);
    if (sign > 0 && requested > stats.large_max) stats.large_max = requested;
  }
}

void ReadHeap(Snapshot& s) {
  s.heap_size = static_cast<std::uint32_t>(emscripten_get_heap_size());
  s.sbrk_top = reinterpret_cast<std::uintptr_t>(sbrk(0));
  s.dynamic_heap = emmalloc_dynamic_heap_size();
  std::size_t map[32];
  s.free_regions = emmalloc_compute_free_dynamic_memory_fragmentation_map(map);
  s.free_payload = emmalloc_free_dynamic_memory();
}

void Track(void* ptr, std::size_t requested, int tag) {
  if (!g_active || ptr == nullptr) return;
  g_seq += 1;
  const std::uint32_t key = reinterpret_cast<std::uintptr_t>(ptr);
  const std::uint32_t region =
      static_cast<std::uint32_t>(emmalloc_usable_size(ptr)) + kRegionHeader;
  std::uint32_t i = Home(key);
  std::uint32_t probes = 0;
  while (g_table[i].ptr != 0) {
    i = (i + 1) & g_mask;
    if (++probes > g_mask) {
      g_table_overflow += 1;
      return;
    }
  }
  g_table[i] = {key, static_cast<std::uint32_t>(requested), region,
                static_cast<std::uint32_t>(tag)};
  g_live.live_count += 1;
  g_live.live_requested += requested;
  g_live.live_region += region;
  Count(g_live.tags[tag], static_cast<std::uint32_t>(requested), region, 1);
  // Aligning this block's payload can grow the used region just below it:
  // emmalloc moves the boundary up and adds the gap to that region. Its size
  // is in the footer just below this block's header.
  const std::uint32_t below = *reinterpret_cast<const std::uint32_t*>(
      key - sizeof(std::size_t) - sizeof(std::size_t));
  if ((below & 1u) == 0 && below != 0 && below < key) {
    if (Entry* prev = Find(key - below)) {
      if (prev->region != below) {
        const double grown = static_cast<double>(below) - prev->region;
        g_live.tags[prev->tag].region += grown;
        g_live.live_region += grown;
        prev->region = below;
      }
    }
  }
  if (g_live.live_region > g_max_live_region) {
    g_max_live_region = g_live.live_region;
    g_max_live_seq = g_seq;
  }
  const std::uint32_t heap = static_cast<std::uint32_t>(emscripten_get_heap_size());
  if (heap != g_last_heap) {
    g_last_heap = heap;
    g_growths += 1;
    g_live.seq = g_seq;
    ReadHeap(g_live);
    std::memcpy(&g_at_growth, &g_live, sizeof(Snapshot));
  }
}

void Untrack(void* ptr) {
  if (!g_active || ptr == nullptr) return;
  Entry* entry = Find(reinterpret_cast<std::uintptr_t>(ptr));
  if (entry == nullptr) {
    g_live.untracked_freed_count += 1;
    g_live.untracked_freed_region +=
        static_cast<double>(emmalloc_usable_size(ptr)) + kRegionHeader;
    return;
  }
  g_live.live_count -= 1;
  g_live.live_requested -= entry->requested;
  g_live.live_region -= entry->region;
  Count(g_live.tags[entry->tag], entry->requested, entry->region, -1);
  Erase(entry);
}

emscripten::val TagsToVal(const Snapshot& s) {
  emscripten::val tags = emscripten::val::array();
  for (int t = 0; t < kTagCount; ++t) {
    const TagStats& stats = s.tags[t];
    emscripten::val tag = emscripten::val::object();
    tag.set("tag", t);
    tag.set("count", stats.count);
    tag.set("requested", stats.requested);
    tag.set("region", stats.region);
    tag.set("largeCount", stats.large_count);
    tag.set("largeRequested", stats.large_requested);
    tag.set("largeMax", stats.large_max);
    emscripten::val hist = emscripten::val::array();
    for (std::uint32_t size = 0; size < kHistSizes; ++size) {
      if (stats.hist[size] == 0) continue;
      emscripten::val pair = emscripten::val::array();
      pair.call<void>("push", size);
      pair.call<void>("push", stats.hist[size]);
      hist.call<void>("push", pair);
    }
    tag.set("hist", hist);
    tags.call<void>("push", tag);
  }
  return tags;
}

emscripten::val SnapshotToVal(const Snapshot& s) {
  emscripten::val out = emscripten::val::object();
  out.set("seq", s.seq);
  out.set("heapSize", s.heap_size);
  out.set("sbrkTop", s.sbrk_top);
  out.set("dynamicHeap", s.dynamic_heap);
  out.set("freePayload", s.free_payload);
  out.set("freeRegions", s.free_regions);
  out.set("liveCount", s.live_count);
  out.set("liveRequested", s.live_requested);
  out.set("liveRegion", s.live_region);
  out.set("untrackedFreedCount", s.untracked_freed_count);
  out.set("untrackedFreedRegion", s.untracked_freed_region);
  out.set("tags", TagsToVal(s));
  return out;
}

void MemTraceStart(int log2_capacity) {
  g_active = false;
  if (g_table != nullptr) emmalloc_free(g_table);
  const std::uint32_t capacity = 1u << log2_capacity;
  g_table = static_cast<Entry*>(emmalloc_malloc(capacity * sizeof(Entry)));
  std::memset(g_table, 0, capacity * sizeof(Entry));
  g_mask = capacity - 1;
  g_shift = 32 - log2_capacity;
  g_seq = 0;
  g_table_overflow = 0;
  g_growths = 0;
  g_max_live_region = 0;
  g_max_live_seq = 0;
  std::memset(&g_live, 0, sizeof(Snapshot));
  ReadHeap(g_live);
  std::memcpy(&g_base, &g_live, sizeof(Snapshot));
  std::memcpy(&g_at_growth, &g_live, sizeof(Snapshot));
  g_last_heap = g_live.heap_size;
  psi_memtrace::g_tag = psi_memtrace::kOther;
  g_active = true;
}

emscripten::val MemTraceStop() {
  g_active = false;
  g_live.seq = g_seq;
  ReadHeap(g_live);
  emscripten::val out = emscripten::val::object();
  out.set("regionHeader", kRegionHeader);
  out.set("tableOverflow", g_table_overflow);
  out.set("growths", g_growths);
  out.set("maxLiveRegion", g_max_live_region);
  out.set("maxLiveSeq", g_max_live_seq);
  out.set("base", SnapshotToVal(g_base));
  out.set("atLastGrowth", SnapshotToVal(g_at_growth));
  out.set("end", SnapshotToVal(g_live));
  return out;
}

}  // namespace

extern "C" {

void* malloc(std::size_t size) {
  void* ptr = emmalloc_malloc(size);
  Track(ptr, size, psi_memtrace::g_tag);
  return ptr;
}

void free(void* ptr) {
  Untrack(ptr);
  emmalloc_free(ptr);
}

void* calloc(std::size_t num, std::size_t size) {
  void* ptr = emmalloc_calloc(num, size);
  Track(ptr, num * size, psi_memtrace::g_tag);
  return ptr;
}

void* realloc(void* ptr, std::size_t size) {
  if (ptr == nullptr) return malloc(size);
  if (size == 0) {
    free(ptr);
    return nullptr;
  }
  int tag = psi_memtrace::g_tag;
  if (g_active) {
    if (Entry* entry = Find(reinterpret_cast<std::uintptr_t>(ptr)))
      tag = static_cast<int>(entry->tag);
  }
  Untrack(ptr);
  void* moved = emmalloc_realloc(ptr, size);
  Track(moved, size, tag);
  return moved;
}

void* memalign(std::size_t alignment, std::size_t size) {
  void* ptr = emmalloc_memalign(alignment, size);
  Track(ptr, size, psi_memtrace::g_tag);
  return ptr;
}

void* aligned_alloc(std::size_t alignment, std::size_t size) {
  return memalign(alignment, size);
}

int posix_memalign(void** memptr, std::size_t alignment, std::size_t size) {
  if (alignment % sizeof(void*) != 0) return EINVAL;
  *memptr = memalign(alignment, size);
  return *memptr ? 0 : ENOMEM;
}

}  // extern "C"

EMSCRIPTEN_BINDINGS(PSI_MemTrace) {
  emscripten::function("MemTraceStart", &MemTraceStart);
  emscripten::function("MemTraceStop", &MemTraceStop);
}
