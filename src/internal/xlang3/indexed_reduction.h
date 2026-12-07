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

#include <cstddef>
#include <cstdint>

// Native provider code lives in a private archive that does not inherit
// XLANG3_BUILD_SHARED from the shared runtime target.
#if defined(_WIN32) && defined(_M_X64) && defined(NDEBUG) && \
    !defined(XLANG3_EMBEDDED) && !defined(_M_ARM64EC) && !defined(_M_FP_FAST) && \
    !defined(__clang__) && !defined(__INTEL_COMPILER) && !defined(__CUDACC__) && \
    defined(_MSC_FULL_VER) && _MSC_FULL_VER == 195136256 && \
    (!defined(XLANG3_VM_GLOBAL_LOCK) || XLANG3_VM_GLOBAL_LOCK)
#define XLANG3_INDEXED_REDUCTION_PLATFORM 1
#else
#define XLANG3_INDEXED_REDUCTION_PLATFORM 0
#endif

#if XLANG3_INDEXED_REDUCTION_PLATFORM && defined(XLANG3_BUILD_SHARED)
#define XLANG3_INDEXED_REDUCTION_ENABLED 1
#else
#define XLANG3_INDEXED_REDUCTION_ENABLED 0
#endif

#if XLANG3_INDEXED_REDUCTION_PLATFORM
namespace xlang3 {

struct NativeFunctionObject;
struct Value;

bool array_try_readonly_numeric_storage(const Value& receiver,
                                        const NativeFunctionObject* getter,
                                        char typecode, const char*& bytes, size_t& count);

namespace indexed_reduction_events {
// The ordinary poll and quiet batch helpers share these constant-initialized
// slots. Their private archive owns the only definitions used by the DLL.
// The loader supplies their constant initial state on every thread.
[[msvc::no_tls_guard]] extern __declspec(thread) uint32_t g_local_event_poll_hint;
[[msvc::no_tls_guard]] extern __declspec(thread) uint32_t g_global_poll_countdown;
void write_witness(unsigned long long chunks, unsigned long long completed_trips,
                   unsigned long long owned_lease_sets, unsigned long long bounds_side_exits,
                   unsigned long long scheduler_side_exits, unsigned long long pending_side_exits) noexcept;
} // namespace indexed_reduction_events

uint32_t interpreter_quiet_dispatch_budget() noexcept;
bool interpreter_try_consume_quiet_dispatches(uint32_t count) noexcept;

} // namespace xlang3
#endif
