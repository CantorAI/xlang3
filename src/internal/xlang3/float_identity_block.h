/*
Copyright (C) 2026 CantorAI Inc. and The XLang Foundation
Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/
#pragma once

#include "xlang3/value.h"

#include <cassert>

#if defined(_WIN32) && defined(XLANG3_BUILD_SHARED) && defined(_M_X64) && \
    !defined(_M_ARM64EC) && !defined(__clang__) && !defined(__INTEL_COMPILER) && \
    !defined(__CUDACC__) && defined(_MSC_FULL_VER) && _MSC_FULL_VER == 195136256
#define XLANG3_HAS_FLOAT_IDENTITY_BLOCK 1
// MSVC 19.51.36256 x64 uses this ABI spelling for the inline allocator's
// existing COMDAT atomic. The alternate name is a reference, not new storage
// or an export. This works with the automatic and preserved export lists.
extern "C" std::atomic<uint32_t> indexed_reduction_trial_float_counter;
#pragma comment(linker, "/alternatename:indexed_reduction_trial_float_counter=?next@?1??next_float_identity@xlang3@@YAIXZ@4U?$atomic@I@std@@A")
#else
#define XLANG3_HAS_FLOAT_IDENTITY_BLOCK 0
#endif

namespace xlang3 {
namespace {

#if XLANG3_HAS_FLOAT_IDENTITY_BLOCK
constexpr uint32_t kFloatIdentityMask = 0x3fffffffu;

struct FloatIdentityBlock {
  uint32_t first;
  uint32_t count;
  uint32_t before_zero;
  uint32_t tail_after_zero;

  uint32_t operator[](uint32_t position) const noexcept {
    assert(position < count);
    if (before_zero < count && position >= before_zero) {
      if (position + 1u == count) return tail_after_zero;
      ++position;
    }
    return (first + position) & kFloatIdentityMask;
  }
};

// Reserve only identities for already executed operations whose intermediate
// results cannot escape. Keep scalar allocations for partial execution.
[[nodiscard]] inline FloatIdentityBlock reserve_float_identity_block(uint32_t count) noexcept {
  assert(count != 0 && count <= kFloatIdentityMask);
  const uint32_t first =
      indexed_reduction_trial_float_counter.fetch_add(count, std::memory_order_relaxed) & kFloatIdentityMask;
  const uint32_t before_zero = first == 0 ? 0u : kFloatIdentityMask - first + 1u;
  return {first, count, before_zero, before_zero < count ? next_float_identity() : 0u};
}
#endif

} // namespace
} // namespace xlang3
