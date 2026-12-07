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

#include "xlang3/indexed_reduction.h"

#if XLANG3_INDEXED_REDUCTION_ENABLED
#include <cstdlib>
#include <cstring>
#include <exception>
#include "xlang3/interpreter_events.h"

#if defined(_MSC_VER) && defined(_M_X64)
#include <xmmintrin.h>
#endif

#include "xlang3/float_identity_block.h"

namespace xlang3 {

namespace {
namespace indexed_reduction {

using ir::Op;
constexpr uint32_t kBackedgeHint = 0x58495234u;

constexpr uint64_t kBinary64Exponent = 0x7ff0000000000000ull;

bool finite_binary64_bits(uint64_t bits) {
  return (bits & kBinary64Exponent) != kBinary64Exponent;
}

bool finite_binary64(double value) {
  uint64_t bits;
  static_assert(sizeof(bits) == sizeof(value), "Binary64 required by the native reduction");
  std::memcpy(&bits, &value, sizeof(bits));
  return finite_binary64_bits(bits);
}

bool floating_point_environment_supported() {
#if defined(_MSC_VER) && defined(_M_X64)
  // Admit round-to-nearest with all exceptions masked, gradual underflow,
  // and denormals preserved. Bits 0..5 are preexisting sticky status flags.
  return (_mm_getcsr() & 0xffc0u) == 0x1f80u;
#else
  return false;
#endif
}

bool enabled() {
  static const bool value = [] {
    const char* flag = std::getenv("XLANG3_GUARDED_INDEXED_REDUCTION");
    return flag == nullptr || flag[0] != '0' || flag[1] != '\0';
  }();
  return value;
}

struct Witness {
  unsigned long long chunks = 0;
  unsigned long long completed_trips = 0;
  unsigned long long owned_lease_sets = 0;
  unsigned long long bounds_side_exits = 0;
  unsigned long long scheduler_side_exits = 0;
  unsigned long long pending_side_exits = 0;
  ~Witness() {
    indexed_reduction_events::write_witness(
        chunks, completed_trips, owned_lease_sets, bounds_side_exits,
        scheduler_side_exits, pending_side_exits);
  }
};

Witness* witness() {
  static const bool active = [] {
    const char* flag = std::getenv("XLANG3_GUARDED_INDEXED_REDUCTION_WITNESS");
    return flag != nullptr && flag[0] == '1' && flag[1] == '\0';
  }();
  if (!active) return nullptr;
  thread_local Witness counts;
  return &counts;
}

enum class Source { Invalid, Local, Read, Product, Sum };
struct Fact {
  Source source = Source::Invalid;
  uint32_t location = 0;
  unsigned reads = 0;
};
struct Definition {
  uint32_t reg = 0;
  Fact fact;
};
struct Read {
  size_t ip = 0;
  uint32_t receiver = 0;
  int index_read = -1;
};
struct Plan {
  size_t backedge = 0;
  uint32_t accumulator = 0;
  std::array<Read, 4> reads{};
  size_t read_count = 0;
  unsigned integer_reads = 0;
  unsigned left = 0;
  unsigned right = 0;
  size_t multiply_ip = 0;
  size_t add_ip = 0;
};

bool analyze(const ir::Function& function, size_t head, Plan& plan) {
  const auto& entry = function.code[head];
  if (entry.b <= head + 3 || entry.b >= function.code.size() ||
      entry.b - head > 24 || !function.cell_slots.empty() || entry.a == entry.c) {
    return false;
  }
  plan.backedge = entry.b - 1;
  const auto& jump = function.code[plan.backedge];
  if (jump.op != Op::Jump || jump.dst != head) return false;

  std::array<Definition, 48> definitions{};
  size_t defined = 0;
  const auto find = [&](uint32_t reg) -> Fact {
    for (size_t i = defined; i != 0; --i) {
      if (definitions[i - 1].reg == reg) return definitions[i - 1].fact;
    }
    return {};
  };
  const auto define = [&](uint32_t reg, Fact fact) {
    if (reg == entry.a || reg >= function.register_count) return false;
    definitions[defined++] = {reg, fact};
    return true;
  };
  bool multiplied = false;
  bool added = false;
  for (size_t ip = head + 1; ip < plan.backedge; ++ip) {
    const auto& in = function.code[ip];
    switch (in.op) {
      case Op::LoadLocal:
        if (!define(in.dst, {Source::Local, in.a})) return false;
        break;
      case Op::LoadLocalPair:
        if (!define(in.dst, {Source::Local, in.a}) ||
            !define(in.b, {Source::Local, in.c})) return false;
        break;
      case Op::GuardedLocalListGetItem: {
        if (in.c != 2 || ip + 2 >= plan.backedge) return false;
        const auto& load = function.code[ip + 1];
        const auto& read = function.code[ip + 2];
        if (load.op != Op::LoadLocalPair || load.a != in.a || load.c != in.b ||
            read.op != Op::GetItem || read.dst != in.dst || read.a != load.dst ||
            read.b != load.b) return false;
        break;
      }
      case Op::GetItem: {
        const Fact receiver = find(in.a);
        const Fact key = find(in.b);
        if (multiplied || receiver.source != Source::Local || receiver.location == entry.dst ||
            (key.source != Source::Read &&
             !(key.source == Source::Local && key.location == entry.dst)) ||
            plan.read_count == plan.reads.size() || in.dst == in.a || in.dst == in.b) return false;
        const auto read_index = static_cast<unsigned>(plan.read_count++);
        const auto previous = key.source == Source::Read ? static_cast<int>(key.location) : -1;
        if (previous >= 0) plan.integer_reads |= 1u << previous;
        plan.reads[read_index] = {ip, receiver.location, previous};
        if (!define(in.dst, {Source::Read, read_index, (1u << read_index) | key.reads})) return false;
        break;
      }
      case Op::Mul: {
        const Fact left = find(in.a);
        const Fact right = find(in.b);
        if (multiplied || left.source != Source::Read || right.source != Source::Read)
          return false;
        multiplied = true;
        plan.multiply_ip = ip;
        plan.left = left.location;
        plan.right = right.location;
        if (((1u << plan.left) | (1u << plan.right)) & plan.integer_reads) return false;
        if (!define(in.dst, {Source::Product, 0, left.reads | right.reads})) return false;
        break;
      }
      case Op::InplaceAdd: {
        const Fact left = find(in.a);
        const Fact right = find(in.b);
        if (added || left.source != Source::Local || left.location == entry.dst ||
            right.source != Source::Product) return false;
        added = true;
        plan.add_ip = ip;
        if (!define(in.dst, {Source::Sum, left.location, right.reads})) return false;
        break;
      }
      case Op::StoreLocal: {
        const Fact value = find(in.a);
        if (ip + 1 != plan.backedge || value.source != Source::Sum || value.location != in.dst ||
            plan.read_count < 2 || value.reads != (1u << plan.read_count) - 1u) return false;
        plan.accumulator = in.dst;
        return true;
      }
      default:
        return false;
    }
  }
  return false;
}

struct ReadLease {
  const char* bytes = nullptr;
  size_t count = 0;
};

bool can_replace(const Value& value) {
  return value.tag != ValueTag::Object || (value.flags & kXlangValueBorrowedRefFlag) != 0;
}

bool can_commit(const XlangVMFrame& frame, const Plan& plan, size_t head) {
  const auto& entry = frame.fn->code[head];
  if (entry.c >= frame.regs.size() || entry.dst >= frame.locals.size() ||
      plan.accumulator >= frame.locals.size() || !can_replace(frame.regs[entry.c]) ||
      !can_replace(frame.locals[entry.dst]) ||
      frame.locals[plan.accumulator].tag != ValueTag::Double) return false;
  const auto valid_local = [&](uint32_t slot) {
    if (slot >= frame.locals.size()) return false;
    if (slot == entry.dst || slot == plan.accumulator) return true;
    // Every other admitted load is one of the rooted native-array receivers
    // proved by the leases. An unrelated load could track a memoryview.
    for (size_t i = 0; i < plan.read_count; ++i) {
      if (plan.reads[i].receiver == slot) return true;
    }
    return false;
  };
  for (size_t ip = head + 1; ip < plan.backedge; ++ip) {
    const auto& in = frame.fn->code[ip];
    if (in.op == Op::StoreLocal) continue;
    if (in.op == Op::GuardedLocalListGetItem) {
      // Even a stock guard miss tracks the old destination. A stale object,
      // including a borrowed memoryview, must take that original path.
      if (in.dst >= frame.regs.size() || frame.regs[in.dst].tag == ValueTag::Object)
        return false;
      continue;
    }
    if (in.dst >= frame.regs.size() || !can_replace(frame.regs[in.dst])) return false;
    if ((in.op == Op::LoadLocal || in.op == Op::LoadLocalPair) && !valid_local(in.a)) return false;
    if (in.op == Op::LoadLocalPair &&
        (!valid_local(in.c) || in.b >= frame.regs.size() || !can_replace(frame.regs[in.b])))
      return false;
  }
  return true;
}

struct Trip {
  int64_t integers[4]{};
  double doubles[4]{};
  uint32_t double_identities[4]{};
  double product = 0;
  double sum = 0;
  uint32_t product_identity = 0;
  uint32_t sum_identity = 0;
};

// Reserve identities only after the completed trips are known. No unexecuted
// trip or failed read consumes a token. The only live results at re-entry
// are the outputs of the final trip and the prior accumulator.
void assign_float_identities(
    const Plan& plan, unsigned completed, Trip& last, uint32_t& previous_identity) {
#if XLANG3_HAS_FLOAT_IDENTITY_BLOCK
  unsigned per_trip = 2;
  for (size_t i = 0; i < plan.read_count; ++i) {
    if ((plan.integer_reads & (1u << i)) == 0) ++per_trip;
  }
  const auto identities = reserve_float_identity_block(completed * per_trip);
  unsigned position = (completed - 1u) * per_trip;
  if (completed > 1) previous_identity = identities[position - 1u];
  for (size_t i = 0; i < plan.read_count; ++i) {
    if ((plan.integer_reads & (1u << i)) == 0)
      last.double_identities[i] = identities[position++];
  }
  last.product_identity = identities[position++];
  last.sum_identity = identities[position];
#else
  for (unsigned trip = 0; trip < completed; ++trip) {
    for (size_t i = 0; i < plan.read_count; ++i) {
      if ((plan.integer_reads & (1u << i)) == 0)
        last.double_identities[i] = next_float_identity();
    }
    last.product_identity = next_float_identity();
    last.sum_identity = next_float_identity();
    if (trip + 2u == completed) previous_identity = last.sum_identity;
  }
#endif
}

bool read_operands(const Plan& plan, const std::array<ReadLease, 4>& leases,
                   int64_t cursor, Trip& result) {
  for (size_t i = 0; i < plan.read_count; ++i) {
    const auto& lease = leases[i];
    const int dependency = plan.reads[i].index_read;
    int64_t index = dependency >= 0 ? result.integers[dependency] : cursor;
    if (index < 0) index += static_cast<int64_t>(lease.count);
    if (index < 0 || static_cast<uint64_t>(index) >= lease.count) return false;
    if ((plan.integer_reads & (1u << i)) != 0) {
      int32_t number;
      std::memcpy(&number, lease.bytes + sizeof(number) * static_cast<size_t>(index), sizeof(number));
      result.integers[i] = number;
    } else {
      uint64_t bits;
      std::memcpy(&bits, lease.bytes + sizeof(bits) * static_cast<size_t>(index), sizeof(bits));
      if (!finite_binary64_bits(bits)) return false;
      std::memcpy(&result.doubles[i], &bits, sizeof(bits));
    }
  }
  return true;
}

XLANG3_HOT_INLINE double rounded_product(const Plan& plan, const Trip& trip) {
  // Preserve the stock intermediate rounding and signed zero.
  const volatile double product = trip.doubles[plan.left] * trip.doubles[plan.right];
  return product;
}

void retire_arithmetic(const Plan& plan, Trip& result, double accumulator,
                       size_t begin, size_t end) {
  if (begin <= plan.multiply_ip && plan.multiply_ip < end) {
    result.product = rounded_product(plan, result);
  }
  if (begin <= plan.add_ip && plan.add_ip < end) {
    result.sum = accumulator + result.product;
  }
}

void assign_prefix_float_identities(const Plan& plan, Trip& trip, size_t end) {
  for (size_t i = 0; i < plan.read_count && plan.reads[i].ip < end; ++i) {
    if ((plan.integer_reads & (1u << i)) == 0)
      trip.double_identities[i] = next_float_identity();
  }
  if (plan.multiply_ip < end) trip.product_identity = next_float_identity();
  if (plan.add_ip < end) trip.sum_identity = next_float_identity();
}

void publish_number(Value& out, double number, uint32_t identity) {
  value_release_if_object(out);
  out.tag = ValueTag::Double;
  out.flags = identity;
  out.as.f64 = number;
}

void commit(XlangVMFrame& frame, const Plan& plan, size_t head, int64_t index,
            const Trip& result, double previous_accumulator,
            uint32_t previous_identity, bool prior_trip, size_t end) {
  const auto& entry = frame.fn->code[head];
  auto& regs = frame.regs;
  auto& locals = frame.locals;
  if (prior_trip) publish_number(locals[plan.accumulator], previous_accumulator, previous_identity);
  value_set_int64(regs[entry.c], index);
  value_move_assign_fast(locals[entry.dst], regs[entry.c]);
  size_t read_index = 0;
  for (size_t ip = head + 1; ip < end; ++ip) {
    const auto& in = frame.fn->code[ip];
    switch (in.op) {
      case Op::LoadLocal:
        value_borrow_assign_fast(regs[in.dst], locals[in.a]);
        break;
      case Op::LoadLocalPair:
        value_borrow_assign_fast(regs[in.dst], locals[in.a]);
        value_borrow_assign_fast(regs[in.b], locals[in.c]);
        break;
      case Op::GetItem:
        if ((plan.integer_reads & (1u << read_index)) != 0) {
          value_set_int64(regs[in.dst], result.integers[read_index]);
        } else {
          publish_number(regs[in.dst], result.doubles[read_index], result.double_identities[read_index]);
        }
        ++read_index;
        break;
      case Op::Mul:
        publish_number(regs[in.dst], result.product, result.product_identity);
        break;
      case Op::InplaceAdd:
        publish_number(regs[in.dst], result.sum, result.sum_identity);
        break;
      case Op::StoreLocal:
        xlang_vm::ops::store_local(in, regs, locals, frame.execution_metadata->register_last_use, ip);
        break;
      case Op::GuardedLocalListGetItem:
      default:
        break;
    }
  }
}

bool hook_active(const Value& hook) {
  return hook.tag != ValueTag::Invalid && hook.tag != ValueTag::None;
}

XLANG3_NOINLINE bool try_execute(
    Runtime& runtime, XlangVMFrame& frame, uint32_t& ticks,
    size_t& last_dispatch_ip, uint32_t& forwarded_events) {
  const auto& code = frame.fn->code;
  const size_t backedge = frame.ip;
  if (backedge >= code.size()) return false;
  const auto& jump = code[backedge];
  const size_t head = jump.dst;
  if (jump.op != Op::Jump || jump.c != kBackedgeHint ||
      jump.a != 0 || jump.b != 0 || head >= backedge) return false;
  const auto& entry = code[head];
  if (entry.op != Op::IterNextLocal || entry.b != backedge + 1) return false;
  // Reject the common unsuitable iterator shapes before touching observer
  // state or building the dataflow plan.
  if (entry.a >= frame.regs.size()) return false;
  auto* range = value_as_range_iterator(frame.regs[entry.a]);
  if (range == nullptr || !range->int64_backed || range->step != 1 ||
      range->current >= range->stop || entry.b <= head + 3 ||
      entry.b >= code.size() || entry.b - head > 24) return false;
  if (code[entry.b - 1].op != Op::Jump || code[entry.b - 1].dst != head ||
      code[entry.b - 2].op != Op::StoreLocal || code[entry.b - 3].op != Op::InplaceAdd)
    return false;
  if (!frame.memoryview_registers.empty() || xlang_perf_enabled() ||
      (runtime.trace_event_may_dispatch() && hook_active(runtime.trace_function())) ||
      (runtime.profile_event_may_dispatch() && hook_active(runtime.profile_function())) ||
      sys_monitoring_event_may_dispatch(kSysMonitoringEventAll)) return false;

  Witness* counts = witness();
  Plan plan;
  if (!analyze(*frame.fn, head, plan) || !can_commit(frame, plan, head)) return false;
  double accumulator = frame.locals[plan.accumulator].as.f64;
  if (!floating_point_environment_supported() || !finite_binary64(accumulator)) return false;
  std::array<ReadLease, 4> leases{};
  for (size_t i = 0; i < plan.read_count; ++i) {
    const auto& read = plan.reads[i];
    if (read.receiver == plan.accumulator || read.receiver >= frame.locals.size()) return false;
    const auto& value = frame.locals[read.receiver];
    const auto* instance = value_as_instance(value);
    const auto* klass = instance == nullptr ? nullptr : value_as_class(instance->klass);
    const auto& site = frame.instr_cache[read.ip];
    if (site.domain != XlangVMCacheDomain::GetItem || site.state != XlangVMCacheState::Adaptive) return false;
    const auto& cache = site.call;
    const char dtype = (plan.integer_reads & (1u << i)) != 0 ? 'i' : 'd';
    if (klass == nullptr || cache.kind != CallSiteKind::GetItemNativeFunction ||
        cache.callee_object != &klass->header || cache.class_version != klass->version ||
        !array_try_readonly_numeric_storage(value, cache.native, dtype, leases[i].bytes, leases[i].count))
      return false;
  }
  if (counts != nullptr) ++counts->owned_lease_sets;

  // Jump includes IterNextLocal on the stock quiet path. The first Jump
  // already paid for its ordinary poll and scheduler check.
  const size_t first_body_ip = head + 1;
  const auto body_dispatches = static_cast<uint32_t>(plan.backedge - first_body_ip);
  auto cursor = range->current;
  unsigned completed = 0;
  Trip last;
  double previous_accumulator = accumulator;
  uint32_t previous_identity = frame.locals[plan.accumulator].flags;
  uint32_t quiet_budget = interpreter_quiet_dispatch_budget();
  uint32_t quiet_debit = 0;
  const auto settle_quiet_polls = [&] {
    // All code since the budget query is callback-free, so this thread's
    // hint/countdown can only change through our own exact poll or debit.
    if (quiet_debit != 0 && !interpreter_try_consume_quiet_dispatches(quiet_debit))
      std::terminate();
    quiet_debit = 0;
  };
  const auto publish_complete = [&] {
    if (completed == 0) return;
    assign_float_identities(plan, completed, last, previous_identity);
    commit(frame, plan, head, cursor - 1, last, previous_accumulator,
           previous_identity, completed > 1, plan.backedge);
  };
  const auto record_hits = [&](size_t prefix_end) {
    for (size_t i = 0; i < plan.read_count; ++i) {
      auto& cache = frame.instr_cache[plan.reads[i].ip];
      const unsigned retired = completed + (plan.reads[i].ip < prefix_end ? 1u : 0u);
      cache.hit_count = static_cast<uint16_t>(
          std::min<unsigned>(UINT16_MAX, cache.hit_count + retired));
    }
  };
  const auto record_chunk = [&] {
    if (counts != nullptr) {
      ++counts->chunks;
      counts->completed_trips += completed;
    }
  };

  while (cursor < range->stop && completed < 64) {
    const uint32_t virtual_jump = completed == 0 ? 0u : 1u;
    const uint32_t dispatches = body_dispatches + virtual_jump;
    // Stock polls before its scheduler check. Leave both to stock when this
    // trip would reach that checkpoint, with no polls charged for the trip.
    if ((ticks & 0xfffu) + dispatches >= 0x1000u) {
      if (counts != nullptr) ++counts->scheduler_side_exits;
      break;
    }
    if (runtime.debug_poll_needed() || sys_monitoring_event_may_dispatch(kSysMonitoringEventAll)) {
      if (counts != nullptr) ++counts->pending_side_exits;
      break;
    }
    Trip current;
    // This preflight reads raw bytes and validates bounds without changing
    // the frame, arithmetic status, the identity counter, or the TLS poll.
    if (!read_operands(plan, leases, cursor, current)) {
      if (counts != nullptr) ++counts->bounds_side_exits;
      break;
    }

    if (dispatches <= quiet_budget) {
      // The validated whole trip includes multiply then add, with no poll
      // between them. Only poll-spanning prefixes need operation-IP tests.
      current.product = rounded_product(plan, current);
      current.sum = accumulator + current.product;
      quiet_budget -= dispatches;
      quiet_debit += dispatches;
    } else {
      const auto body_ip = [&](uint32_t retired) {
        return first_body_ip + (retired > virtual_jump ? retired - virtual_jump : 0u);
      };
      uint32_t retired = 0;
      while (retired < dispatches) {
        const uint32_t take = std::min(quiet_budget, dispatches - retired);
        const uint32_t after = retired + take;
        retire_arithmetic(plan, current, accumulator, body_ip(retired), body_ip(after));
        retired = after;
        quiet_budget -= take;
        quiet_debit += take;
        if (retired == dispatches) break;

        settle_quiet_polls();
        if (const uint32_t events = interpreter_poll_pending_events()) {
          // A later virtual Jump still owing its poll has no entry state
          // to publish. The already-dispatched initial Jump always does.
          const bool jumped = virtual_jump == 0 || retired != 0;
          const size_t next = jumped ? body_ip(retired) : plan.backedge;
          // Stock runtime_call_callable switches the finalization context
          // at GetItem, never at the preceding numeric/local operations.
          if (completed != 0 || (jumped && plan.reads[0].ip < next))
            runtime_set_object_finalization_context(&runtime);
          publish_complete();
          if (jumped) {
            assign_prefix_float_identities(plan, current, next);
            commit(frame, plan, head, cursor, current, 0.0, 0, false, next);
            record_hits(next);
            range->current = cursor + 1;
            frame.ip = next;
            last_dispatch_ip = next == first_body_ip ? plan.backedge : next - 1;
          } else {
            record_hits(0);
            range->current = cursor;
            frame.ip = plan.backedge;
            last_dispatch_ip = plan.backedge - 1;
          }
          ticks += retired;
          forwarded_events = events;
          if (counts != nullptr) ++counts->pending_side_exits;
          record_chunk();
          return true;
        }

        // The clear poll belongs to exactly this opcode. Retire it and
        // check the current TLS state before covering another quiet span.
        retire_arithmetic(plan, current, accumulator, body_ip(retired), body_ip(retired + 1));
        ++retired;
        quiet_budget = interpreter_quiet_dispatch_budget();
      }
    }

    previous_accumulator = accumulator;
    accumulator = current.sum;
    last = current;
    ++cursor;
    ++completed;
    ticks += dispatches;
    if (!finite_binary64(accumulator)) break;
  }
  settle_quiet_polls();
  if (completed == 0) return false;
  runtime_set_object_finalization_context(&runtime);
  publish_complete();
  record_hits(0);
  range->current = cursor;
  frame.ip = plan.backedge;
  last_dispatch_ip = plan.backedge - 1;
  record_chunk();
  return true;

}

}  // namespace indexed_reduction
}  // namespace
}  // namespace xlang3
#endif
