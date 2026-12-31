#pragma once

#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR)
#include <esp_heap_caps.h>
#include <sdkconfig.h>
#endif

// While one is alive, ordinary allocations larger than a std::string's inline buffer come from PSRAM. For building a
// long list of small strings, which would otherwise drain internal RAM. It applies to every task, so keep it short;
// code that needs internal or DMA memory asks for it by capability and is unaffected. Not nestable.
class PreferPsram {
 public:
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR)
  PreferPsram() { heap_caps_malloc_extmem_enable(16); }
  ~PreferPsram() { heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL); }
#else
  PreferPsram() {}
  ~PreferPsram() {}
#endif
  PreferPsram(const PreferPsram&) = delete;
  PreferPsram& operator=(const PreferPsram&) = delete;
};
