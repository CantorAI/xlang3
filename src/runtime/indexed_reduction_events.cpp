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
#include "xlang3/indexed_reduction.h"

#if XLANG3_INDEXED_REDUCTION_PLATFORM
#include <cstdio>

namespace xlang3 {

namespace indexed_reduction_events {
[[msvc::no_tls_guard]] __declspec(thread) uint32_t g_local_event_poll_hint = 0;
[[msvc::no_tls_guard]] __declspec(thread) uint32_t g_global_poll_countdown = 64;

// Append new reduction helpers after ordinary runtime code on MSVC.
#pragma code_seg(push, ".text$zz")

void write_witness(unsigned long long chunks, unsigned long long completed_trips,
                   unsigned long long owned_lease_sets, unsigned long long bounds_side_exits,
                   unsigned long long scheduler_side_exits, unsigned long long pending_side_exits) noexcept {
  std::fprintf(stderr,
      "indexed-reduction-witness: {\"schema\":1,\"chunks\":%llu,\"completed_trips\":%llu,"
      "\"owned_lease_sets\":%llu,\"bounds_side_exits\":%llu,\"scheduler_side_exits\":%llu,"
      "\"pending_side_exits\":%llu}\n",
      chunks, completed_trips, owned_lease_sets, bounds_side_exits,
      scheduler_side_exits, pending_side_exits);
}
} // namespace indexed_reduction_events

uint32_t interpreter_quiet_dispatch_budget() noexcept {
  using namespace indexed_reduction_events;
  return g_local_event_poll_hint == 0 ? g_global_poll_countdown - 1u : 0u;
}

bool interpreter_try_consume_quiet_dispatches(uint32_t count) noexcept {
  if (count == 0) return true;
  if (count > interpreter_quiet_dispatch_budget()) return false;
  indexed_reduction_events::g_global_poll_countdown -= count;
  return true;
}

#pragma code_seg(pop)
} // namespace xlang3
#endif
