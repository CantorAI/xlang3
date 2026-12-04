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
#include "xlang3/object_model.h"
#include "runtime/memory/object_cache_lifetime.h"

#include "xlang3/attribute.h"
#include "xlang3/builtin_methods.h"
#include "xlang3/builtins.h"
#include "xlang3/exceptions.h"
#include "xlang3/functional_iterators.h"
#include "xlang3/ir.h"
#include "xlang3/mapping.h"
#include "xlang3/module_object.h"
#include "xlang3/perf_counters.h"
#include "xlang3/runtime.h"
#include "xlang3/sequence.h"
#include "xlang3/set_object.h"
#include "xlang3/value.h"
#include "xlang3/value_hash.h"
#include "runtime_lock.h"
#include "../executor/xlang_vm/xlang_vm_inline_call.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_set>

namespace xlang3 {

uint64_t next_class_version_tag() noexcept {
  static std::atomic_uint64_t next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

namespace {

void function_clear_indexed_keyword_defaults(FunctionObject& function) {
  if (function.module == nullptr || function.function_id >= function.module->functions.size()) return;
  const auto& fn = function.module->functions[function.function_id];
  const bool dynamic_defaults = function.defaults.size() == fn.signature.size() + 1 &&
      !function.defaults.empty() && function.defaults.back().tag == ValueTag::Invalid;
  for (size_t i = 0; i < fn.signature.size(); ++i) {
    if (fn.signature[i].kind != ir::ParamKind::KeywordOnly) continue;
    const size_t index = dynamic_defaults ? i : fn.signature[i].default_reg;
    if (index < function.defaults.size()) value_set_invalid(function.defaults[index]);
  }
  // After materialization, only the live dict owns these defaults. Keeping
  // stale copies would retain values removed by del/clear and break lifetime
  // semantics even though the argument binder already ignores those slots.
  function.kwdefaults.clear();
}

std::vector<Value> function_positional_defaults_for_introspection(
    const FunctionObject& function) {
  if (function.module == nullptr || function.function_id >= function.module->functions.size()) {
    return function.defaults;
  }

  const auto& fn = function.module->functions[function.function_id];
  const bool dynamic_defaults = function.defaults.size() == fn.signature.size() + 1 &&
      !function.defaults.empty() && function.defaults.back().tag == ValueTag::Invalid;
  std::vector<Value> defaults;
  if (dynamic_defaults) {
    std::vector<size_t> positional_params;
    positional_params.reserve(fn.signature.size());
    for (size_t index = 0; index < fn.signature.size(); ++index) {
      const auto kind = fn.signature[index].kind;
      if (kind == ir::ParamKind::PosOnly || kind == ir::ParamKind::PosOrKeyword) {
        positional_params.push_back(index);
      }
    }
    // __defaults__ assignment aligns values to the trailing positional
    // parameters; an invalid slot ends the assigned suffix.
    size_t first = positional_params.size();
    while (first > 0) {
      const size_t param = positional_params[first - 1];
      if (param >= function.defaults.size() || function.defaults[param].tag == ValueTag::Invalid) {
        break;
      }
      --first;
    }
    defaults.reserve(positional_params.size() - first);
    for (size_t index = first; index < positional_params.size(); ++index) {
      defaults.push_back(function.defaults[positional_params[index]]);
    }
    return defaults;
  }

  defaults.reserve(fn.signature.size());
  for (const auto& param : fn.signature) {
    if ((param.kind == ir::ParamKind::PosOnly || param.kind == ir::ParamKind::PosOrKeyword) &&
        param.default_reg != UINT32_MAX && param.default_reg < function.defaults.size()) {
      defaults.push_back(function.defaults[param.default_reg]);
    }
  }
  return defaults;
}

void function_rebuild_indexed_defaults(FunctionObject& function) {
  if (function.module == nullptr || function.function_id >= function.module->functions.size()) return;
  const auto& fn = function.module->functions[function.function_id];
  // The trailing invalid entry marks a defaults vector indexed by parameter.
  // Rebuild only after defaults/code mutation; ordinary calls reuse this layout.
  function.defaults.assign(fn.signature.size() + 1, Value::invalid());
  std::vector<size_t> positional_params;
  for (size_t i = 0; i < fn.signature.size(); ++i) {
    if (fn.signature[i].kind == ir::ParamKind::PosOnly ||
        fn.signature[i].kind == ir::ParamKind::PosOrKeyword) {
      positional_params.push_back(i);
    }
  }
  const size_t copy_count = std::min(positional_params.size(), function.positional_defaults.size());
  const size_t param_start = positional_params.size() - copy_count;
  const size_t value_start = function.positional_defaults.size() - copy_count;
  for (size_t i = 0; i < copy_count; ++i) {
    value_assign_fast(function.defaults[positional_params[param_start + i]],
                      function.positional_defaults[value_start + i]);
  }
  for (size_t i = 0; i < fn.signature.size(); ++i) {
    if (fn.signature[i].kind != ir::ParamKind::KeywordOnly) continue;
    for (const auto& item : function.kwdefaults) {
      if (item.first == fn.signature[i].name) {
        value_assign_fast(function.defaults[i], item.second);
        break;
      }
    }
  }
}

std::unordered_set<Object*>& native_gc_instances() {
  static auto* instances = new std::unordered_set<Object*>();
  return *instances;
}

std::mutex& live_classes_mutex() {
  static auto* mutex = new std::mutex();
  return *mutex;
}

std::unordered_set<const ClassObject*>& live_classes() {
  static auto* classes = new std::unordered_set<const ClassObject*>();
  return *classes;
}

bool exception_internal_attribute_name(std::string_view name) {
  // CPython stores these fields in BaseException's native payload rather than
  // in the instance dictionary.  XLang3 currently keeps the payload in the
  // compact attribute vector, so exclude the same fields when materializing
  // or synchronizing __dict__.
  static constexpr std::string_view names[] = {
      "message", "args", "__traceback__", "__cause__", "__context__",
      "__suppress_context__", "errno", "strerror", "filename", "filename2",
      "winerror", "name", "path", "msg", "lineno", "offset", "end_lineno",
      "end_offset", "text", "print_file_and_line", "encoding", "object",
      "start", "end", "reason", "value", "code", "exceptions"};
  return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

bool exception_instance_internal_attribute(
    ClassObject* klass, std::string_view name) {
  return klass != nullptr &&
      (is_exception_class_name(klass->name) ||
       class_has_builtin_base_name(klass, "BaseException")) &&
      exception_internal_attribute_name(name);
}

bool generic_alias_mro_entries_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "__mro_entries__ expected one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* alias = value_as_generic_alias(args[0]);
  if (alias == nullptr || value_as_class(alias->origin) == nullptr) {
    error = "GenericAlias object has invalid origin";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::tuple({alias->origin});
  return true;
}

bool generic_alias_reduce_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1 || argc > 2) {
    error = "GenericAlias.__reduce__ expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* alias = value_as_generic_alias(args[0]);
  const Value* generic_alias_class = runtime.find_builtin("GenericAlias");
  if (alias == nullptr || generic_alias_class == nullptr ||
      value_as_class(*generic_alias_class) == nullptr) {
    error = "GenericAlias object is invalid";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::tuple(
      {*generic_alias_class, Value::tuple({alias->origin, alias->args})});
  return true;
}

bool generic_alias_union_impl(
    Runtime& runtime,
    const Value& left,
    const Value& right,
    Value& out,
    std::string& error) {
  Value normalized_left;
  Value normalized_right;
  value_assign_fast(normalized_left, left);
  value_assign_fast(normalized_right, right);
  if (const Value* none_type = runtime.find_builtin("NoneType")) {
    if (normalized_left.tag == ValueTag::None)
      value_assign_fast(normalized_left, *none_type);
    if (normalized_right.tag == ValueTag::None)
      value_assign_fast(normalized_right, *none_type);
  }
  if (value_bit_or(normalized_left, normalized_right, out, error)) return true;
  if (const Value* not_implemented = runtime.find_builtin("NotImplemented")) {
    value_assign_fast(out, *not_implemented);
    error.clear();
    return true;
  }
  runtime.raise_class_error("TypeError", error);
  return false;
}

bool generic_alias_or_method(
    Runtime& runtime, const Value* args, uint32_t argc, Value& out,
    std::string& error, void*) {
  if (argc != 2) {
    error = "types.GenericAlias.__or__ expected one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return generic_alias_union_impl(runtime, args[0], args[1], out, error);
}

bool generic_alias_ror_method(
    Runtime& runtime, const Value* args, uint32_t argc, Value& out,
    std::string& error, void*) {
  if (argc != 2) {
    error = "types.GenericAlias.__ror__ expected one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return generic_alias_union_impl(runtime, args[1], args[0], out, error);
}

std::vector<std::string> code_object_names(const ir::Module& module, const ir::Function& function) {
  std::vector<std::string> names = function.names;
  for (const auto& instruction : function.code) {
    if (instruction.op != ir::Op::LoadModuleSlot && instruction.op != ir::Op::StoreModuleSlot &&
        instruction.op != ir::Op::DeleteModuleSlot) {
      continue;
    }
    if (instruction.a >= module.global_slots.size()) {
      continue;
    }
    const auto& name = module.global_slots[instruction.a];
    if (std::find(names.begin(), names.end(), name) == names.end()) {
      names.push_back(name);
    }
  }
  return names;
}

std::string code_object_compat_bytecode(const ir::Module& module, const ir::Function& function) {
  const auto names = code_object_names(module, function);
  std::unordered_set<uint32_t> called_registers;
  for (const auto& instruction : function.code) {
    if (instruction.op == ir::Op::Call || instruction.op == ir::Op::CallEx) {
      called_registers.insert(instruction.a);
    }
  }
  std::string bytes;
  auto emit = [&](uint8_t opcode, size_t argument, size_t cache_entries) {
    if (argument > 255) {
      return;
    }
    bytes.push_back(static_cast<char>(opcode));
    bytes.push_back(static_cast<char>(argument));
    bytes.append(cache_entries * 2, '\0');
  };
  emit(128, 0, 0);  // RESUME in CPython 3.14.
  for (const auto& instruction : function.code) {
    if (instruction.op == ir::Op::LoadGlobal && instruction.a < function.names.size()) {
      const size_t push_null = called_registers.count(instruction.dst) != 0 ? 1u : 0u;
      emit(92, (static_cast<size_t>(instruction.a) << 1u) | push_null, 4);  // LOAD_GLOBAL.
      continue;
    }
    if ((instruction.op == ir::Op::LoadAttr || instruction.op == ir::Op::CallMethod || instruction.op == ir::Op::CallMethodEx) &&
        instruction.b < function.names.size()) {
      const auto& name = function.names[instruction.b];
      // Exception traceback loads emitted for context-manager unwinding are an
      // XLang IR implementation detail and have no CPython bytecode analogue.
      if (name == "__traceback__") {
        continue;
      }
      if (name == "__enter__" || name == "__exit__") {
        emit(95, name == "__exit__" ? 1u : 0u, 0);  // LOAD_SPECIAL.
      } else {
        const size_t method_flag = (instruction.op == ir::Op::CallMethod || instruction.op == ir::Op::CallMethodEx) ? 1u : 0u;
        emit(80, (static_cast<size_t>(instruction.b) << 1u) | method_flag, 9);  // LOAD_ATTR.
      }
      continue;
    }
    if (instruction.op == ir::Op::LoadModuleSlot && instruction.a < module.global_slots.size()) {
      const auto& name = module.global_slots[instruction.a];
      const auto found = std::find(names.begin(), names.end(), name);
      if (found != names.end()) {
        emit(92, static_cast<size_t>(std::distance(names.begin(), found)) << 1u, 4);
      }
    }
  }
  emit(35, 0, 0);  // RETURN_VALUE in CPython 3.14.
  return bytes;
}

template <typename T>
T* allocate_object_model(ObjectKind kind) {
  auto* obj = new T();
  obj->header.kind = kind;
  obj->header.refcnt = 1;
  xlang_perf_count_object_alloc(kind);
  gc_track_object(&obj->header);
  return obj;
}

struct InstanceFreeList {
  ~InstanceFreeList() {
    memory::object_caches_alive = false;
    for (auto* instance : items) {
      gc_untrack_object(&instance->header);
      delete instance;
    }
    for (auto* method : bound_methods) {
      delete method;
    }
  }

  std::vector<InstanceObject*> items;
  std::vector<BoundMethodObject*> bound_methods;
};

thread_local InstanceFreeList instance_free_list;

InstanceObject* allocate_instance_object() {
  if (memory::object_caches_alive && !instance_free_list.items.empty()) {
    auto* obj = instance_free_list.items.back();
    instance_free_list.items.pop_back();
    obj->header.kind = ObjectKind::Instance;
    obj->header.refcnt = 1;
    xlang_perf_count_object_alloc(ObjectKind::Instance);
    gc_track_object(&obj->header);
    return obj;
  }
  auto* obj = allocate_object_model<InstanceObject>(ObjectKind::Instance);
  return obj;
}

BoundMethodObject* allocate_bound_method_object() {
  if (memory::object_caches_alive && !instance_free_list.bound_methods.empty()) {
    auto* obj = instance_free_list.bound_methods.back();
    instance_free_list.bound_methods.pop_back();
    obj->header.kind = ObjectKind::BoundMethod;
    obj->header.refcnt = 1;
    xlang_perf_count_object_alloc(ObjectKind::BoundMethod);
    gc_track_object(&obj->header);
    return obj;
  }
  return allocate_object_model<BoundMethodObject>(ObjectKind::BoundMethod);
}

bool function_descriptor_get_method(Runtime&, const Value* args, uint32_t argc, Value& out, std::string& error, void*) {
  if (argc < 2 || argc > 3) {
    error = "function.__get__ expected 1 or 2 arguments";
    return false;
  }
  if (value_as_function(args[0]) == nullptr) {
    error = "descriptor '__get__' requires a function object";
    return false;
  }
  if (args[1].tag == ValueTag::None) {
    value_assign_fast(out, args[0]);
  } else {
    out = Value::bound_method(args[1], args[0]);
  }
  return true;
}

bool function_annotate_method(Runtime&, const Value*, uint32_t argc, Value& out, std::string& error, void* user_data) {
  if (argc > 1) {
    error = "function.__annotate__ expected at most 1 argument";
    return false;
  }

  auto* function_value = static_cast<Value*>(user_data);
  auto* function = function_value != nullptr ? value_as_function(*function_value) : nullptr;
  if (function == nullptr || function->annotations.tag == ValueTag::Invalid) {
    out = Value::dict({});
    return true;
  }

  value_assign_fast(out, function->annotations);
  return true;
}

void function_annotate_cleanup(void* user_data) {
  delete static_cast<Value*>(user_data);
}


void recycle_instance_object(InstanceObject* instance) {
  // Ordinary Python instances never enter the native-edge registry; avoid a
  // process-wide hash probe for them on every final release.
  if (instance->native_gc_registered) {
    native_gc_instances().erase(&instance->header);
    instance->native_gc_registered = false;
  }
  if (instance->native_data_cleanup != nullptr && instance->native_data != nullptr) {
    instance->native_data_cleanup(instance->native_owner);
  }
  instance->klass = Value::invalid();
  instance->mapping_storage = Value::invalid();
  instance->sequence_storage = Value::invalid();
  instance->native_type.clear();
  instance->native_data = nullptr;
  instance->native_data_cast = nullptr;
  instance->native_owner = nullptr;
  instance->native_data_cleanup = nullptr;
  instance->native_gc_references.clear();
  instance->native_gc_traverse = nullptr;
  instance->native_data_clear = nullptr;
  instance->native_data_truthy = nullptr;
  instance->native_get_attr = nullptr;
  instance->native_set_attr = nullptr;
  instance->native_delete_attr = nullptr;
  instance->native_trace_hook = nullptr;
  instance->finalizer_started = false;
  for (uint32_t i = 0; i < instance->slot_count && i < 8; ++i) {
    value_set_invalid(instance->inline_slots[i]);
  }
  instance->overflow_slots.clear();
  instance->attrs.clear();
  instance->has_separate_attribute_storage = false;
  instance->slot_count = 0;
  if (memory::object_caches_alive && instance_free_list.items.size() < 1024) {
    // Keep the GC index on cached zero-ref instances. Snapshotting ignores
    // them, and a later allocation can reuse the entry without a lock/unlock.
    instance_free_list.items.push_back(instance);
    return;
  }
  gc_untrack_object(&instance->header);
  delete instance;
}

void recycle_bound_method_object(BoundMethodObject* method) {
  value_set_invalid(method->self);
  value_set_invalid(method->function);
  if (memory::object_caches_alive && instance_free_list.bound_methods.size() < 1024) {
    instance_free_list.bound_methods.push_back(method);
    return;
  }
  delete method;
}

Value class_value(const ClassObject* klass) {
  Value value;
  value.tag = ValueTag::Object;
  value.as.obj = const_cast<Object*>(&klass->header);
  retain(value);
  return value;
}

bool staticmethod_descriptor_get_method(
    Runtime&,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  auto* method = argc >= 1 ? value_as_static_method(args[0]) : nullptr;
  if (method == nullptr || argc < 2 || argc > 3) {
    error = "staticmethod.__get__ expected an instance and optional owner";
    return false;
  }
  value_assign_fast(out, method->function);
  return true;
}

bool classmethod_descriptor_get_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  auto* method = argc >= 1 ? value_as_class_method(args[0]) : nullptr;
  if (method == nullptr || argc < 2 || argc > 3) {
    error = "classmethod.__get__ expected an instance and optional owner";
    return false;
  }
  Value owner;
  if (argc == 3 && args[2].tag != ValueTag::None) {
    value_assign_fast(owner, args[2]);
  } else if (!runtime_type_of_value(runtime, args[1], owner)) {
    error = "classmethod.__get__ could not resolve owner";
    return false;
  }
  out = Value::bound_method(std::move(owner), method->function);
  return true;
}

void class_register_subclass(ClassObject* base, ClassObject* subclass) {
  if (base == nullptr || subclass == nullptr ||
      std::find(base->subclasses.begin(), base->subclasses.end(), subclass) != base->subclasses.end()) {
    return;
  }
  base->subclasses.push_back(subclass);
}

void class_unregister_subclass(ClassObject* base, ClassObject* subclass) {
  if (base == nullptr || subclass == nullptr) {
    return;
  }
  base->subclasses.erase(
      std::remove(base->subclasses.begin(), base->subclasses.end(), subclass),
      base->subclasses.end());
}

void invalidate_class_lookup_caches(ClassObject* klass, std::unordered_set<ClassObject*>& visited) {
  if (klass == nullptr || !visited.insert(klass).second) {
    return;
  }
  klass->mro_cache.clear();
  klass->mro_cache_version = 0;
  klass->mro_values_view.clear();
  klass->version = next_class_version_tag();
  for (auto* subclass : klass->subclasses) {
    invalidate_class_lookup_caches(subclass, visited);
  }
}

void invalidate_class_lookup_caches(ClassObject* klass) {
  std::unordered_set<ClassObject*> visited;
  invalidate_class_lookup_caches(klass, visited);
}

void invalidate_public_mro_caches(ClassObject* klass) {
  if (klass == nullptr) return;
  // Pin the affected hierarchy first and move every old tuple aside before
  // releasing any owner. A tuple destructor can retire class values, so all
  // caches and hierarchy links must already describe the new MRO then.
  std::vector<ClassObject*> pending{klass};
  std::unordered_set<ClassObject*> visited;
  std::vector<Value> owners;
  while (!pending.empty()) {
    auto* current = pending.back();
    pending.pop_back();
    if (current == nullptr || !visited.insert(current).second) continue;
    current->mro_values_view.clear();
    owners.push_back(class_value(current));
    pending.insert(pending.end(), current->subclasses.begin(), current->subclasses.end());
  }
  std::vector<Value> retired;
  retired.reserve(owners.size());
  for (const auto& owner : owners) {
    auto* current = value_as_class(owner);
    if (current != nullptr && current->public_mro_cache.tag != ValueTag::Invalid) {
      retired.push_back(std::move(current->public_mro_cache));
    }
  }
}

void invalidate_descriptor_client_caches(ClassObject* descriptor_class, const std::string& name) {
  if (name != "__get__" && name != "__set__" && name != "__delete__") return;
  // Descriptor-type mutation changes read precedence in unrelated owner
  // classes. Invalidate those owners on this cold write path, rather than
  // adding a global generation check to every cached instance-attribute read.
  // Hold owning Values outside the registry lock while refreshing MRO caches.
  std::vector<Value> owners;
  {
    std::lock_guard lock(live_classes_mutex());
    owners.reserve(live_classes().size());
    for (const auto* owner : live_classes()) owners.push_back(class_value(owner));
  }
  std::unordered_set<ClassObject*> visited;
  for (const auto& owner_value : owners) {
    auto* owner = value_as_class(owner_value);
    bool dependent = false;
    for (const auto& attr : owner->attrs) {
      const auto* descriptor = value_as_instance(attr.second);
      const auto* type = descriptor == nullptr ? nullptr : value_as_class(descriptor->klass);
      if (type != nullptr && class_is_subclass(type, descriptor_class)) {
        dependent = true;
        break;
      }
    }
    if (!dependent) continue;
    std::vector<ClassObject*> descendants{owner};
    for (size_t i = 0; i < descendants.size(); ++i) {
      auto* current = descendants[i];
      if (current == nullptr || !visited.insert(current).second) continue;
      // Conservative after deletion: the ordinary lookup decides whether a
      // getter still exists. A false flag would skip a newly added descriptor.
      current->has_descriptors = true;
      current->mro_cache.clear();
      current->mro_cache_version = 0;
      current->mro_values_view.clear();
      current->version = next_class_version_tag();
      descendants.insert(descendants.end(), current->subclasses.begin(), current->subclasses.end());
    }
  }
}

std::string class_display_name(const ClassObject& klass) {
  std::string name = klass.name;
  auto qualname_it = klass.attrs.find("__qualname__");
  if (qualname_it != klass.attrs.end()) {
    if (auto* qualname = value_as_string(qualname_it->second)) {
      name = string_object_to_string(*qualname);
    }
  }

  auto module_it = klass.attrs.find("__module__");
  if (module_it == klass.attrs.end()) {
    return name;
  }
  auto* module = value_as_string(module_it->second);
  if (module == nullptr) {
    return name;
  }
  std::string module_name = string_object_to_string(*module);
  if (module_name.empty() || module_name == "builtins") {
    return name;
  }
  return module_name + "." + name;
}

bool contains_class(const std::vector<const ClassObject*>& classes, const ClassObject* klass) {
  return std::find(classes.begin(), classes.end(), klass) != classes.end();
}

bool build_class_mro_classes(const ClassObject* klass, std::vector<const ClassObject*>& out, std::string& error);

bool class_mro_values(ClassObject* klass, const ClassMroValues*& out, std::string& error);
bool class_lookup_attr(ClassObject* klass, const std::string& name, Value& out, std::string& error);

bool attr_truthy_marker(ClassObject* klass, const std::string& name) {
  Value marker;
  std::string error;
  return class_lookup_attr(klass, name, marker, error) && value_truthy(marker);
}

bool value_is_enum_auto_sentinel(const Value& value) {
  auto* instance = value_as_instance(value);
  if (instance == nullptr) {
    return false;
  }
  if (auto* klass = value_as_class(instance->klass);
      klass != nullptr && (klass->name == "auto" || class_display_name(*klass) == "enum.auto")) {
    return true;
  }
  for (const auto& attr : instance->attrs) {
    if (attr.first == "__xlang3_enum_auto__" && value_truthy(attr.second)) {
      return true;
    }
  }
  return false;
}

bool enum_value_equal(const Value& left, const Value& right) {
  return value_key_equal(left, right);
}

bool enum_member_candidate(const std::string& name, const Value& value) {
  if (name.empty() || name[0] == '_' || name == "name" || name == "value") {
    return false;
  }
  if (value_as_function(value) != nullptr || value_as_native_function(value) != nullptr ||
      value_as_class(value) != nullptr || value_as_static_method(value) != nullptr ||
      value_as_class_method(value) != nullptr || value_as_property(value) != nullptr) {
    return false;
  }
  return true;
}

bool enum_value_map_lookup(const std::vector<std::pair<Value, Value>>& map, const Value& value, Value& out) {
  for (const auto& entry : map) {
    if (enum_value_equal(entry.first, value)) {
      value_assign_fast(out, entry.second);
      return true;
    }
  }
  return false;
}

bool enum_class_has_base_name(const ClassObject& klass, std::string_view name) {
  if (klass.name == name) {
    return true;
  }
  for (const auto& base : klass.bases) {
    auto* base_class = value_as_class(base);
    if (base_class != nullptr && enum_class_has_base_name(*base_class, name)) {
      return true;
    }
  }
  return false;
}

std::string enum_auto_generated_name_value(const std::string& name) {
  std::string value = name;
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value;
}

bool finalize_enum_class(ClassObject& klass) {
  if (klass.attrs.find("__xlang3_enum_finalized__") != klass.attrs.end()) {
    return true;
  }
  if (klass.attrs.find("__xlang3_enum_marker__") != klass.attrs.end()) {
    return true;
  }
  if (!attr_truthy_marker(&klass, "__xlang3_enum_marker__")) {
    return true;
  }
  if (klass.attrs.find("_member_names_") != klass.attrs.end() ||
      klass.attrs.find("_member_map_") != klass.attrs.end() ||
      klass.attrs.find("_value2member_map_") != klass.attrs.end()) {
    return true;
  }

  Value klass_value = class_value(&klass);
  std::vector<std::pair<Value, Value>> members;
  std::vector<std::pair<Value, Value>> value_members;
  std::vector<Value> member_names;
  std::vector<Value> member_values;
  int64_t next_auto_value = 1;

  std::vector<std::pair<std::string, Value>> candidates;
  candidates.reserve(klass.attrs.size());
  for (const auto& name : klass.definition_attr_order) {
    auto attr_it = klass.attrs.find(name);
    if (attr_it != klass.attrs.end() && enum_member_candidate(attr_it->first, attr_it->second)) {
      candidates.push_back(*attr_it);
    }
  }
  if (candidates.empty()) {
    for (const auto& attr : klass.attrs) {
      if (enum_member_candidate(attr.first, attr.second)) {
        candidates.push_back(attr);
      }
    }
    std::sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
      return left.first < right.first;
    });
  }

  for (auto& candidate : candidates) {
    Value raw_value = candidate.second;
    if (value_is_enum_auto_sentinel(raw_value)) {
      if (enum_class_has_base_name(klass, "str")) {
        raw_value = Value::string(enum_auto_generated_name_value(candidate.first));
      } else {
        raw_value = Value::int64(next_auto_value);
      }
    }
    if (raw_value.tag == ValueTag::Int64 && raw_value.as.i64 >= next_auto_value) {
      next_auto_value = raw_value.as.i64 + 1;
    }

    Value existing;
    if (enum_value_map_lookup(value_members, raw_value, existing)) {
      klass.attrs[candidate.first] = existing;
      members.push_back({Value::string(candidate.first), existing});
      continue;
    }

    Value member = Value::instance(klass_value);
    auto* instance = value_as_instance(member);
    if (instance == nullptr) {
      return false;
    }
    instance->attrs.push_back({"name", Value::string(candidate.first)});
    instance->attrs.push_back({"value", raw_value});
    instance->attrs.push_back({"_name_", Value::string(candidate.first)});
    instance->attrs.push_back({"_value_", raw_value});
    if (enum_class_has_base_name(klass, "str")) {
      instance->attrs.push_back({"__xlang3_string_value__", raw_value});
    } else if (enum_class_has_base_name(klass, "bytes")) {
      instance->attrs.push_back({"__xlang3_bytes_value__", raw_value});
    } else {
      instance->attrs.push_back({"__xlang3_string_value__", Value::string(klass.name + "." + candidate.first)});
    }
    klass.attrs[candidate.first] = member;
    members.push_back({Value::string(candidate.first), member});
    value_members.push_back({raw_value, member});
    member_names.push_back(Value::string(candidate.first));
    member_values.push_back(member);
  }

  klass.attrs["_member_map_"] = Value::dict(members);
  klass.attrs["__members__"] = klass.attrs["_member_map_"];
  klass.attrs["_value2member_map_"] = Value::dict(value_members);
  klass.attrs["_member_names_"] = Value::list(member_names);
  klass.attrs["_member_list_"] = Value::list(member_values);
  klass.attrs["__xlang3_enum_finalized__"] = Value::boolean(true);
  klass.version = next_class_version_tag();
  return true;
}

bool class_mro_classes(ClassObject* klass, std::vector<const ClassObject*>& out, std::string& error) {
  const ClassMroValues* values = nullptr;
  if (!class_mro_values(klass, values, error)) {
    return false;
  }
  for (const auto& value : *values) {
    auto* item = value_as_class(value);
    if (item == nullptr) {
      error = "invalid class in method resolution order";
      return false;
    }
    out.push_back(item);
  }
  return true;
}

bool build_class_mro_classes(const ClassObject* klass, std::vector<const ClassObject*>& out, std::string& error) {
  std::vector<std::vector<const ClassObject*>> sequences;
  sequences.reserve(klass->bases.size() + 1);

  std::vector<const ClassObject*> direct_bases;
  direct_bases.reserve(klass->bases.size());
  for (const auto& base : klass->bases) {
    auto* base_class = value_as_class(base);
    if (base_class == nullptr) {
      error = "base object is not a class";
      return false;
    }
    std::vector<const ClassObject*> base_mro;
    if (!class_mro_classes(base_class, base_mro, error)) {
      return false;
    }
    sequences.push_back(std::move(base_mro));
    direct_bases.push_back(base_class);
  }
  if (!direct_bases.empty()) {
    sequences.push_back(std::move(direct_bases));
  }

  out.push_back(klass);
  while (!sequences.empty()) {
    const ClassObject* candidate = nullptr;
    for (const auto& sequence : sequences) {
      if (sequence.empty()) {
        continue;
      }
      const ClassObject* head = sequence.front();
      bool in_tail = false;
      for (const auto& other : sequences) {
        for (size_t i = 1; i < other.size(); ++i) {
          if (other[i] == head) {
            in_tail = true;
            break;
          }
        }
        if (in_tail) break;
      }
      if (!in_tail) {
        candidate = head;
        break;
      }
    }
    if (candidate == nullptr) {
      error = "cannot create a consistent method resolution order";
      return false;
    }
    if (!contains_class(out, candidate)) {
      out.push_back(candidate);
    }
    for (auto& sequence : sequences) {
      if (!sequence.empty() && sequence.front() == candidate) {
        sequence.erase(sequence.begin());
      }
    }
    sequences.erase(
        std::remove_if(sequences.begin(), sequences.end(), [](const auto& sequence) { return sequence.empty(); }),
        sequences.end());
  }
  return true;
}

bool class_mro_values(ClassObject* klass, const ClassMroValues*& out, std::string& error) {
  if (auto* public_mro = value_as_tuple(klass->public_mro_cache)) {
    klass->mro_values_view.bind(&public_mro->items);
    out = &klass->mro_values_view;
    return true;
  }
  if (klass->mro_cache_version == klass->version && !klass->mro_cache.empty()) {
    klass->mro_values_view.bind(&klass->mro_cache);
    out = &klass->mro_values_view;
    return true;
  }

  std::vector<const ClassObject*> classes;
  if (!build_class_mro_classes(klass, classes, error)) {
    return false;
  }
  std::vector<Value> values;
  values.reserve(classes.size());
  for (auto* item : classes) {
    if (item == klass) {
      Value self;
      self.tag = ValueTag::Object;
      self.flags = kXlangValueBorrowedRefFlag;
      self.as.obj = &klass->header;
      values.push_back(std::move(self));
    } else {
      values.push_back(class_value(item));
    }
  }
  klass->mro_cache = std::move(values);
  klass->mro_cache_version = klass->version;
  klass->mro_values_view.bind(&klass->mro_cache);
  out = &klass->mro_values_view;
  return true;
}

} // namespace

bool choose_compatible_metaclass(Value& current, const Value& candidate, std::string& error) {
  auto* candidate_class = value_as_class(candidate);
  if (candidate_class == nullptr) {
    return true;
  }
  auto* current_class = value_as_class(current);
  if (current_class == nullptr || current_class->name == "type") {
    value_assign_fast(current, candidate);
    return true;
  }
  if (class_is_subclass(candidate_class, current_class)) {
    value_assign_fast(current, candidate);
    return true;
  }
  if (class_is_subclass(current_class, candidate_class)) {
    return true;
  }
  std::vector<const ClassObject*> current_mro;
  std::vector<const ClassObject*> candidate_mro;
  std::string ignored;
  if (class_mro_classes(current_class, current_mro, ignored) &&
      class_mro_classes(candidate_class, candidate_mro, ignored)) {
    for (const auto* current_base : current_mro) {
      if (current_base == nullptr || current_base->name == "type" || current_base->name == "object") {
        continue;
      }
      for (const auto* candidate_base : candidate_mro) {
        if (current_base == candidate_base) {
          current = class_value(current_base);
          return true;
        }
      }
    }
  }
  error = "metaclass conflict: the metaclass of a derived class must be a non-strict subclass of the metaclasses of all its bases";
  return false;
}

namespace {

bool class_has_builtin_base_name_impl(ClassObject* klass, std::string_view name) {
  // Instance creation asks this for several builtin container bases. Read the
  // cached Value MRO directly instead of materializing a temporary vector of
  // class pointers for each query (and each new instance).
  const ClassMroValues* mro = nullptr;
  std::string ignored;
  if (!class_mro_values(klass, mro, ignored)) {
    return false;
  }
  for (const auto& item : *mro) {
    const auto* item_class = value_as_class(item);
    if (item_class != nullptr && item_class->name == name) {
      return true;
    }
  }
  return false;
}

bool class_has_builtin_comparison_base(ClassObject* klass) {
  const ClassMroValues* mro = nullptr;
  std::string ignored;
  if (!class_mro_values(klass, mro, ignored)) return false;
  for (const auto& item : *mro) {
    const auto* base = value_as_class(item);
    if (base == nullptr) continue;
    // The payload fallback uses the live MRO names, including the class
    // itself. Test all four families in one pass over that same MRO.
    const auto& name = base->name;
    switch (name.size()) {
      case 3:
        if (name == "int") return true;
        break;
      case 4:
        if (name == "list" || name == "dict") return true;
        break;
      case 5:
        if (name == "float") return true;
        break;
    }
  }
  return false;
}

bool class_lookup_attr(ClassObject* klass, const std::string& name, Value& out, std::string& error) {
  const ClassMroValues* mro = nullptr;
  if (!class_mro_values(klass, mro, error)) {
    return false;
  }
  for (const auto& class_value : *mro) {
    auto* candidate = value_as_class(class_value);
    if (candidate == nullptr) {
      error = "invalid class in method resolution order";
      return false;
    }
    auto it = candidate->attrs.find(name);
    if (it != candidate->attrs.end()) {
      if (it->second.tag == ValueTag::Invalid) {
        continue;
      }
      value_assign_fast(out, it->second);
      return true;
    }
  }
  return false;
}

bool bind_metaclass_attr_for_class_access(const Value& class_value, Value attr, Value& out) {
  if (auto* method = value_as_static_method(attr)) {
    value_assign_fast(out, method->function);
    return true;
  }
  if (auto* method = value_as_class_method(attr)) {
    Value function;
    value_assign_fast(function, method->function);
    out = Value::bound_method(class_value, std::move(function));
    return true;
  }
  if (value_as_function(attr) != nullptr ||
      (value_as_native_function(attr) != nullptr && value_as_native_function(attr)->bind_as_descriptor)) {
    if (auto* klass = value_as_class(class_value);
        klass != nullptr && value_is(klass->metaclass, class_value)) {
      value_assign_fast(out, attr);
      return true;
    }
    out = Value::bound_method(class_value, std::move(attr));
    return true;
  }
  value_assign_fast(out, attr);
  return true;
}

bool descriptor_instance_payload(const Value& value, std::string_view builtin_base_name, Value& out) {
  auto* instance = value_as_instance(value);
  if (instance == nullptr) {
    return false;
  }
  auto* klass = value_as_class(instance->klass);
  if (klass == nullptr || !class_has_builtin_base_name_impl(klass, builtin_base_name)) {
    return false;
  }
  for (const auto& attr : instance->attrs) {
    if (attr.first == "__func__") {
      value_assign_fast(out, attr.second);
      return true;
    }
  }
  return false;
}

bool instance_subclass_field(const Value& value, std::string_view builtin_base_name, std::string_view name, Value& out) {
  auto* instance = value_as_instance(value);
  if (instance == nullptr) {
    return false;
  }
  auto* klass = value_as_class(instance->klass);
  if (klass == nullptr || !class_has_builtin_base_name_impl(klass, builtin_base_name)) {
    return false;
  }
  for (const auto& attr : instance->attrs) {
    if (attr.first == name) {
      value_assign_fast(out, attr.second);
      return true;
    }
  }
  return false;
}

bool class_or_bases_have_descriptors(const ClassObject* klass) {
  if (klass->has_descriptors) {
    return true;
  }
  for (const auto& base : klass->bases) {
    auto* base_class = value_as_class(base);
    if (base_class != nullptr && class_or_bases_have_descriptors(base_class)) {
      return true;
    }
  }
  return false;
}

bool object_model_value_has_abstract_marker(const Value& value) {
  Value marker;
  std::string ignored;
  return attribute_get(value, "__isabstractmethod__", marker, ignored) && value_truthy(marker);
}

void object_model_add_abstract_name(std::vector<Value>& names, const std::string& name) {
  for (const auto& item : names) {
    auto* string = value_as_string(item);
    if (string != nullptr && string_object_to_string(*string) == name) {
      return;
    }
  }
  names.push_back(Value::string(name));
}

void object_model_collect_abstract_names(const Value& value, std::vector<std::string>& names) {
  auto add_name = [&names](const Value& item) {
    auto* string = value_as_string(item);
    if (string == nullptr) {
      return;
    }
    const auto name = string_object_to_string(*string);
    if (std::find(names.begin(), names.end(), name) == names.end()) {
      names.push_back(name);
    }
  };
  if (auto* set = value_as_set(value)) {
    for (const auto& item : set->items) {
      add_name(item);
    }
  } else if (auto* tuple = value_as_tuple(value)) {
    for (const auto& item : tuple->items) {
      add_name(item);
    }
  } else if (auto* list = value_as_list(value)) {
    for (const auto& item : list->items) {
      add_name(item);
    }
  }
}

bool object_model_inherited_concrete_attr(ClassObject& klass, const std::string& name) {
  for (const auto& base : klass.bases) {
    auto* base_class = value_as_class(base);
    if (base_class == nullptr) {
      continue;
    }
    const ClassMroValues* mro = nullptr;
    std::string ignored;
    if (!class_mro_values(base_class, mro, ignored)) {
      auto it = base_class->attrs.find(name);
      if (it != base_class->attrs.end()) {
        return !object_model_value_has_abstract_marker(it->second);
      }
      continue;
    }
    for (const auto& item : *mro) {
      auto* candidate = value_as_class(item);
      if (candidate == nullptr) {
        continue;
      }
      auto it = candidate->attrs.find(name);
      if (it != candidate->attrs.end()) {
        return !object_model_value_has_abstract_marker(it->second);
      }
    }
  }
  return false;
}

bool class_or_bases_use_abc_meta(ClassObject& klass) {
  auto* metaclass = value_as_class(klass.metaclass);
  if (metaclass != nullptr &&
      (metaclass->name == "ABCMeta" || class_has_builtin_base_name_impl(metaclass, "ABCMeta"))) {
    return true;
  }
  for (const auto& base : klass.bases) {
    Value ignored_value;
    std::string ignored_error;
    if (object_get_attr(base, "__abstractmethods__", ignored_value, ignored_error)) {
      return true;
    }
  }
  return false;
}

void update_abc_abstract_methods_for_class(ClassObject& klass) {
  if (!class_or_bases_use_abc_meta(klass)) {
    return;
  }
  std::vector<Value> abstracts;
  std::vector<std::string> inherited_names;
  for (const auto& base : klass.bases) {
    Value base_abstracts;
    std::string ignored;
    if (object_get_attr(base, "__abstractmethods__", base_abstracts, ignored)) {
      object_model_collect_abstract_names(base_abstracts, inherited_names);
    }
  }
  for (const auto& name : inherited_names) {
    auto override_it = klass.attrs.find(name);
    if (override_it == klass.attrs.end()) {
      if (!object_model_inherited_concrete_attr(klass, name)) {
        object_model_add_abstract_name(abstracts, name);
      }
    } else if (object_model_value_has_abstract_marker(override_it->second)) {
      object_model_add_abstract_name(abstracts, name);
    }
  }
  for (const auto& attr : klass.attrs) {
    if (object_model_value_has_abstract_marker(attr.second)) {
      object_model_add_abstract_name(abstracts, attr.first);
    }
  }
  klass.attrs["__abstractmethods__"] = Value::frozenset(std::move(abstracts));
}

void add_unique_slot_name(std::vector<std::string>& slots, const std::string& name) {
  if (name == "__weakref__") {
    return;
  }
  if (std::find(slots.begin(), slots.end(), name) == slots.end()) {
    slots.push_back(name);
  }
}

std::string mangle_instance_slot_name(std::string_view class_name, const std::string& slot_name) {
  if (slot_name.size() < 3 || slot_name[0] != '_' || slot_name[1] != '_' ||
      slot_name.find_first_not_of('_') == std::string::npos ||
      (slot_name.size() >= 4 && slot_name[slot_name.size() - 1] == '_' &&
       slot_name[slot_name.size() - 2] == '_')) {
    return slot_name;
  }
  size_t class_start = 0;
  while (class_start < class_name.size() && class_name[class_start] == '_') {
    ++class_start;
  }
  if (class_start == class_name.size()) {
    return slot_name;
  }
  return "_" + std::string(class_name.substr(class_start)) + slot_name;
}

bool collect_slot_names_from_value(
    const Value& value,
    std::vector<std::string>& slots,
    bool& allow_instance_dict,
    bool& allow_weakref,
    std::string_view private_class_name = {},
    std::vector<std::string>* own_declarations = nullptr) {
  if (auto* string = value_as_string(value)) {
    const auto name = string_object_to_string(*string);
    if (name == "__dict__") {
      allow_instance_dict = true;
    } else if (name == "__weakref__") {
      allow_weakref = true;
    } else {
      const auto normalized = private_class_name.empty()
          ? name : mangle_instance_slot_name(private_class_name, name);
      if (own_declarations != nullptr) own_declarations->push_back(normalized);
      add_unique_slot_name(slots, normalized);
    }
    return true;
  }
  if (auto* tuple = value_as_tuple(value)) {
    for (const auto& item : tuple->items) {
      if (!collect_slot_names_from_value(item, slots, allow_instance_dict, allow_weakref, private_class_name, own_declarations)) {
        return false;
      }
    }
    return true;
  }
  if (auto* list = value_as_list(value)) {
    for (const auto& item : list->items) {
      if (!collect_slot_names_from_value(item, slots, allow_instance_dict, allow_weakref, private_class_name, own_declarations)) {
        return false;
      }
    }
    return true;
  }
  if (auto* set = value_as_set(value)) {
    for (const auto& item : set->items) {
      if (!collect_slot_names_from_value(item, slots, allow_instance_dict, allow_weakref, private_class_name, own_declarations)) {
        return false;
      }
    }
    return true;
  }
  if (auto* dict = value_as_dict(value)) {
    for (const auto& entry : dict->entries) {
      if (!collect_slot_names_from_value(entry.first, slots, allow_instance_dict, allow_weakref, private_class_name, own_declarations)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

void inherit_special_attr_flags(ClassObject& klass, const ClassObject& base) {
  klass.has_getattribute_hook = klass.has_getattribute_hook || base.has_getattribute_hook;
  klass.has_getattr_hook = klass.has_getattr_hook || base.has_getattr_hook;
  klass.has_setattr_hook = klass.has_setattr_hook || base.has_setattr_hook;
  klass.has_delattr_hook = klass.has_delattr_hook || base.has_delattr_hook;
}

void update_special_attr_flags(ClassObject& klass, const std::string& attr_name) {
  if (klass.name == "object") {
    return;
  }
  if (attr_name == "__getattribute__") {
    klass.has_getattribute_hook = true;
  } else if (attr_name == "__getattr__") {
    klass.has_getattr_hook = true;
  } else if (attr_name == "__setattr__") {
    klass.has_setattr_hook = true;
  } else if (attr_name == "__delattr__") {
    klass.has_delattr_hook = true;
  }
}

bool descriptor_lookup_method(const Value& value, const std::string& name) {
  if (value_as_static_method(value) != nullptr || value_as_class_method(value) != nullptr) {
    return name == "__get__";
  }
  if (value_as_property(value) != nullptr) {
    return name == "__get__" || name == "__set__" || name == "__delete__";
  }
  auto* instance = value_as_instance(value);
  if (instance == nullptr) {
    return false;
  }
  auto* klass = value_as_class(instance->klass);
  if (klass == nullptr) {
    return false;
  }
  Value ignored;
  std::string error;
  return class_lookup_attr(klass, name, ignored, error);
}

Value module_globals_snapshot(const Value& module_value) {
  auto* module = value_as_module(module_value);
  if (module == nullptr) {
    return Value::dict({});
  }
  std::vector<std::pair<Value, Value>> entries;
  entries.reserve(module->name_to_slot.size() + 1);
  entries.push_back({Value::string("__name__"), Value::string(module->name)});
  for (const auto& item : module->name_to_slot) {
    if (item.first.empty() || item.first[0] == '#') {
      continue;
    }
    if (item.first == "__name__") {
      continue;
    }
    if (item.second >= module->slots.size()) {
      continue;
    }
    entries.push_back({Value::string(item.first), module->slots[item.second]});
  }
  return Value::dict(std::move(entries));
}

int64_t frame_source_line(const FrameObject& frame) {
  if (frame.module == nullptr || frame.function_id >= frame.module->functions.size()) {
    return static_cast<int64_t>(frame.instruction_index);
  }
  const auto& fn = frame.module->functions[frame.function_id];
  if (frame.source_line_is_current && frame.instruction_index < fn.source_lines.size() &&
      fn.source_lines[frame.instruction_index] != 0) {
    return static_cast<int64_t>(fn.source_lines[frame.instruction_index]);
  }
  // Live call frames retain the next instruction while the callee executes.
  // f_lineno names the call instruction that suspended this frame.
  if (frame.instruction_index > 0 &&
      frame.instruction_index - 1 < fn.source_lines.size() &&
      fn.source_lines[frame.instruction_index - 1] != 0) {
    return static_cast<int64_t>(fn.source_lines[frame.instruction_index - 1]);
  }
  if (frame.instruction_index < fn.source_lines.size() && fn.source_lines[frame.instruction_index] != 0) {
    return static_cast<int64_t>(fn.source_lines[frame.instruction_index]);
  }
  // A logical class frame uses instructions from its enclosing physical
  // function. Its own code object carries metadata, not a duplicate line map.
  if (auto* physical = value_as_frame(frame.back);
      physical != nullptr && physical->module.get() == frame.module.get() &&
      physical->instruction_index == frame.instruction_index) {
    return frame_source_line(*physical);
  }
  return fn.first_line == 0 ? 1 : static_cast<int64_t>(fn.first_line);
}

std::string slot_descriptor_receiver_type_name(const Value& value) {
  if (value.tag == ValueTag::None) {
    return "NoneType";
  }
  if (value.tag == ValueTag::Bool) {
    return "bool";
  }
  if (value.tag == ValueTag::Int64) {
    return "int";
  }
  if (value.tag == ValueTag::Double) {
    return "float";
  }
  if (value_as_string(value) != nullptr) {
    return "str";
  }
  if (value_as_tuple(value) != nullptr) {
    return "tuple";
  }
  if (value_as_list(value) != nullptr) {
    return "list";
  }
  if (value_as_dict(value) != nullptr) {
    return "dict";
  }
  if (auto* klass = value_as_class(value)) {
    return klass->name;
  }
  if (auto* instance = value_as_instance(value)) {
    if (auto* klass = value_as_class(instance->klass)) {
      return klass->name;
    }
  }
  return value_to_string(value);
}

std::string slot_descriptor_wrong_receiver_error(const SlotDescriptorObject& slot, const Value& receiver) {
  return "descriptor '" + slot.name + "' for '" + slot.owner_name +
         "' objects doesn't apply to a '" + slot_descriptor_receiver_type_name(receiver) + "' object";
}

bool slot_descriptor_applies_to_tuple_backed_object(const SlotDescriptorObject& slot, const Value& receiver) {
  Value tuple_value;
  std::string ignored;
  if (!object_get_attr(receiver, "__xlang3_tuple_value__", tuple_value, ignored)) {
    return false;
  }
  auto* tuple = value_as_tuple(tuple_value);
  return tuple != nullptr && slot.index < tuple->items.size();
}

bool slot_descriptor_get_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 2) {
    error = "__get__ expected at least 1 argument, got " + std::to_string(argc > 0 ? argc - 1 : 0);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (argc > 3) {
    error = "__get__ expected at most 2 arguments, got " + std::to_string(argc - 1);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* slot = value_as_slot_descriptor(args[0]);
  if (slot == nullptr) {
    error = "member_descriptor.__get__ expected descriptor self";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (args[1].tag == ValueTag::None) {
    if (argc < 3 || args[2].tag == ValueTag::None) {
      error = "__get__(None, None) is invalid";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    value_assign_fast(out, args[0]);
    return true;
  }
  if (value_as_class(args[1]) != nullptr &&
      slot->owner_name == "type" &&
      (slot->name == "__dict__" || slot->name == "__mro__" || slot->name == "__annotations__")) {
    if (slot->name == "__annotations__") {
      auto* klass = value_as_class(args[1]);
      auto annotations = klass->attrs.find("__annotations__");
      if (annotations != klass->attrs.end() && value_as_dict(annotations->second) != nullptr) {
        value_assign_fast(out, annotations->second);
        return true;
      }
      auto annotate = klass->attrs.find("__annotate__");
      if (annotate != klass->attrs.end() && annotate->second.tag != ValueTag::None) {
        const Value format = Value::int64(1);
        if (!runtime_call_callable(runtime, annotate->second, &format, 1, out, error)) {
          return false;
        }
        if (value_as_dict(out) == nullptr) {
          error = "__annotate__ returned a non-dict";
          runtime.raise_class_error("TypeError", error);
          return false;
        }
        value_assign_fast(klass->attrs["__annotations__"], out);
        invalidate_class_lookup_caches(klass);
        return true;
      }
    }
    return object_get_attr(args[1], slot->name, out, error);
  }
  auto* instance = value_as_instance(args[1]);
  if (!slot_descriptor_validate_receiver_owner(*slot, args[1], error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (instance == nullptr || slot->index >= instance_slot_count(instance)) {
    if (instance != nullptr) {
      for (const auto& attr : instance->attrs) {
        if (attr.first == slot->name) {
          value_assign_fast(out, attr.second);
          return true;
        }
      }
    }
    Value tuple_value;
    std::string tuple_error;
    if (object_get_attr(args[1], "__xlang3_tuple_value__", tuple_value, tuple_error)) {
      if (auto* tuple = value_as_tuple(tuple_value); tuple != nullptr && slot->index < tuple->items.size()) {
        value_assign_fast(out, tuple->items[slot->index]);
        return true;
      }
    }
    error = slot_descriptor_wrong_receiver_error(*slot, args[1]);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const auto& slot_value = instance_slot_at(instance, slot->index);
  if (slot_value.tag == ValueTag::Invalid) {
    Value tuple_value;
    std::string tuple_error;
    if (object_get_attr(args[1], "__xlang3_tuple_value__", tuple_value, tuple_error)) {
      if (auto* tuple = value_as_tuple(tuple_value); tuple != nullptr && slot->index < tuple->items.size()) {
        value_assign_fast(out, tuple->items[slot->index]);
        return true;
      }
    }
    error = "object has no attribute '" + slot->name + "'";
    runtime.raise_class_error("AttributeError", error);
    return false;
  }
  value_assign_fast(out, slot_value);
  return true;
}

bool slot_descriptor_set_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 3) {
    error = "__set__ expected 2 arguments, got " + std::to_string(argc > 0 ? argc - 1 : 0);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* slot = value_as_slot_descriptor(args[0]);
  auto* instance = value_as_instance(args[1]);
  if (slot == nullptr) {
    error = "member_descriptor.__set__ expected descriptor self";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (!slot_descriptor_validate_receiver_owner(*slot, args[1], error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (instance == nullptr || slot->index >= instance_slot_count(instance)) {
    if (slot_descriptor_applies_to_tuple_backed_object(*slot, args[1])) {
      error = "readonly attribute";
      runtime.raise_class_error("AttributeError", error);
      return false;
    }
    error = slot_descriptor_wrong_receiver_error(*slot, args[1]);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  value_assign_fast(instance_slot_at(instance, slot->index), args[2]);
  value_set_none(out);
  return true;
}

bool slot_descriptor_delete_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "expected 1 argument, got " + std::to_string(argc > 0 ? argc - 1 : 0);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* slot = value_as_slot_descriptor(args[0]);
  auto* instance = value_as_instance(args[1]);
  if (slot == nullptr) {
    error = "member_descriptor.__delete__ expected descriptor self";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (!slot_descriptor_validate_receiver_owner(*slot, args[1], error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (instance == nullptr || slot->index >= instance_slot_count(instance)) {
    if (slot_descriptor_applies_to_tuple_backed_object(*slot, args[1])) {
      error = "readonly attribute";
      runtime.raise_class_error("AttributeError", error);
      return false;
    }
    error = slot_descriptor_wrong_receiver_error(*slot, args[1]);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  value_set_invalid(instance_slot_at(instance, slot->index));
  value_set_none(out);
  return true;
}

bool slot_descriptor_no_keyword_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void* user_data) {
  (void)args;
  (void)argc;
  (void)kwargs;
  (void)kwargc;
  (void)out;
  const char* method = static_cast<const char*>(user_data);
  error = std::string("wrapper ") + method + "() takes no keyword arguments";
  runtime.raise_class_error("TypeError", error);
  return false;
}

bool code_lines_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "code.co_lines expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* code = value_as_code(args[0]);
  if (code == nullptr || code->module == nullptr || code->function_id >= code->module->functions.size()) {
    error = "invalid code object";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  const auto& fn = code->module->functions[code->function_id];
  std::vector<Value> ranges;
  ranges.reserve(fn.source_lines.size() / 2 + 1);
  size_t range_start = 0;
  while (range_start < fn.source_lines.size()) {
    const uint32_t source_line = fn.source_lines[range_start];
    size_t range_end = range_start + 1;
    while (range_end < fn.source_lines.size() && fn.source_lines[range_end] == source_line) {
      ++range_end;
    }
    const int64_t line = source_line == 0 ? -1 : static_cast<int64_t>(source_line);
    ranges.push_back(Value::tuple({
        Value::int64(static_cast<int64_t>(range_start * 2)),
        Value::int64(static_cast<int64_t>(range_end * 2)),
        line < 0 ? Value::none() : Value::int64(line),
    }));
    range_start = range_end;
  }
  out = Value::sequence_iterator(Value::tuple(std::move(ranges)), 0);
  return true;
}

bool code_positions_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "code.co_positions expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* code = value_as_code(args[0]);
  if (code == nullptr || code->module == nullptr || code->function_id >= code->module->functions.size()) {
    error = "invalid code object";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  const auto& fn = code->module->functions[code->function_id];
  std::vector<Value> positions;
  const size_t count = std::max(
      std::max(fn.source_lines.size(), fn.source_positions.size()) + 1,
      code_object_compat_bytecode(*code->module, fn).size() / 2);
  positions.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    ir::SourcePosition position;
    if (i == 0) {
      // co_code begins with RESUME, whose source position is the function's
      // definition line.  XLang IR instructions follow it one entry later.
      position.line = fn.first_line;
      position.end_line = fn.first_line;
      position.column = 1;
      position.end_column = 1;
    } else if (i - 1 < fn.source_positions.size()) {
      position = fn.source_positions[i - 1];
    } else if (i - 1 < fn.source_lines.size()) {
      position.line = fn.source_lines[i - 1];
      position.end_line = fn.source_lines[i - 1];
    }
    Value line = position.line == 0 ? Value::none() : Value::int64(static_cast<int64_t>(position.line));
    Value end_line = position.end_line == 0 ? line : Value::int64(static_cast<int64_t>(position.end_line));
    Value column = runtime.no_debug_ranges() || position.column == 0
        ? Value::none()
        : Value::int64(static_cast<int64_t>(position.column - 1));
    Value end_column = runtime.no_debug_ranges() || position.end_column == 0
        ? Value::none()
        : Value::int64(static_cast<int64_t>(position.end_column - 1));
    positions.push_back(Value::tuple({line, end_line, column, end_column}));
  }
  out = Value::sequence_iterator(Value::tuple(std::move(positions)), 0);
  return true;
}

bool code_branches_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "code.co_branches expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_as_code(args[0]) == nullptr) {
    error = "invalid code object";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  // XLang IR has no CPython bytecode branch offsets. Preserve the Python 3.14
  // inspection protocol without exposing invented instruction locations.
  out = Value::sequence_iterator(Value::tuple({}), 0);
  return true;
}

bool code_varname_from_oparg_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2 || args[1].tag != ValueTag::Int64) {
    error = "code._varname_from_oparg expected integer oparg";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* code = value_as_code(args[0]);
  if (code == nullptr || code->module == nullptr || code->function_id >= code->module->functions.size()) {
    error = "invalid code object";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  const auto& fn = code->module->functions[code->function_id];
  const auto index = args[1].as.i64;
  if (index < 0 || static_cast<size_t>(index) >= fn.locals.size()) {
    error = "tuple index out of range";
    runtime.raise_class_error("IndexError", error);
    return false;
  }
  out = Value::string(fn.locals[static_cast<size_t>(index)]);
  return true;
}

bool code_replace_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "code.replace expected keyword-only arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* code = value_as_code(args[0]);
  if (code == nullptr) {
    error = "code.replace expected code object";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::code(code->module, code->function_id, code->mode);
  auto* replaced = value_as_code(out);
  if (replaced != nullptr) {
    replaced->filename_override = code->filename_override;
    replaced->name_override = code->name_override;
    replaced->qualname_override = code->qualname_override;
    replaced->first_line_override = code->first_line_override;
    replaced->flags_override = code->flags_override;
  }
  return true;
}

bool frame_clear_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "frame.clear() expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* frame = value_as_frame(args[0]);
  if (frame == nullptr) {
    error = "frame.clear() requires a frame object";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (frame->live) {
    error = "cannot clear an executing frame";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  frame->locals = Value::dict({});
  frame->local_snapshot.clear();
  frame->has_lazy_locals = false;
  value_set_none(out);
  return true;
}

bool code_replace_method_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void*) {
  if (!code_replace_method(runtime, args, argc, out, error, nullptr)) {
    return false;
  }
  auto* replaced = value_as_code(out);
  if (replaced == nullptr) {
    error = "code.replace failed";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  for (uint32_t i = 0; i < kwargc; ++i) {
    const std::string name = kwargs[i].name == nullptr ? "" : kwargs[i].name;
    const Value& value = *kwargs[i].value;
    if (name == "co_filename") {
      auto* filename = value_as_string(value);
      if (filename == nullptr) {
        error = "co_filename must be str";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      replaced->filename_override = string_object_to_string(*filename);
    } else if (name == "co_name" || name == "co_qualname") {
      auto* text = value_as_string(value);
      if (text == nullptr) {
        error = name + " must be str";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      if (name == "co_name") {
        replaced->name_override = string_object_to_string(*text);
      } else {
        replaced->qualname_override = string_object_to_string(*text);
      }
    } else if (name == "co_firstlineno") {
      if (value.tag != ValueTag::Int64) {
        error = "co_firstlineno must be int";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      replaced->first_line_override = value.as.i64;
    } else if (name == "co_flags") {
      if (value.tag != ValueTag::Int64) {
        error = "co_flags must be int";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      replaced->flags_override = value.as.i64;
    } else if (name == "co_consts") {
      auto* constants = value_as_tuple(value);
      if (constants == nullptr) {
        error = "co_consts must be tuple";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      if (replaced->module == nullptr || replaced->function_id >= replaced->module->functions.size()) {
        error = "invalid code object";
        runtime.raise_class_error("ValueError", error);
        return false;
      }
      auto mutable_module = std::make_shared<ir::Module>(*replaced->module);
      auto& destination = mutable_module->functions[replaced->function_id].constants;
      destination.clear();
      destination.reserve(constants->items.size());
      for (const auto& constant : constants->items) destination.push_back(constant);
      replaced->module = std::move(mutable_module);
    } else if (
        name == "co_argcount" || name == "co_posonlyargcount" || name == "co_kwonlyargcount" ||
        name == "co_nlocals" || name == "co_stacksize" ||
        name == "co_code" || name == "co_names" ||
        name == "co_varnames" || name == "co_freevars" || name == "co_cellvars" ||
        name == "co_linetable" ||
        name == "co_exceptiontable") {
      continue;
    } else {
      error = "code.replace got an unexpected keyword argument '" + name + "'";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  return true;
}

bool callable_metadata_attr(const Value& callable, const std::string& name, Value& out) {
  std::string ignored;
  if (object_get_attr(callable, name, out, ignored)) {
    return true;
  }
  if (name == "__annotations__") {
    out = Value::dict({});
    return true;
  }
  if (name == "__module__") {
    if (auto* native = value_as_native_function(callable)) {
      const size_t separator = native->name.find('.');
      out = Value::string(
          separator == std::string::npos ? "builtins" : native->name.substr(0, separator));
      return true;
    }
    value_set_none(out);
    return true;
  }
  if (name == "__doc__") {
    value_set_none(out);
    return true;
  }
  return false;
}

bool callable_name_attr(const Value& callable, Value& out) {
  if (callable_metadata_attr(callable, "__name__", out)) {
    return true;
  }
  out = Value::string(value_to_string(callable));
  return true;
}

bool callable_qualname_attr(const Value& callable, Value& out) {
  if (callable_metadata_attr(callable, "__qualname__", out)) {
    return true;
  }
  return callable_name_attr(callable, out);
}

} // namespace

bool class_has_builtin_base_name(ClassObject* klass, std::string_view name) {
  return class_has_builtin_base_name_impl(klass, name);
}

namespace {

constexpr uint8_t kInstanceHasDictBase = 1u << 0;
constexpr uint8_t kInstanceHasOrderedDictBase = 1u << 1;
constexpr uint8_t kInstanceHasDefaultDictBase = 1u << 2;
constexpr uint8_t kInstanceHasListBase = 1u << 3;
constexpr uint8_t kInstanceHasSetBase = 1u << 4;
constexpr uint8_t kInstanceHasFrozenSetBase = 1u << 5;

uint8_t class_instance_container_traits(ClassObject* klass) {
  if (klass->instance_container_traits_version == klass->version) {
    return klass->instance_container_traits;
  }
  uint8_t traits = 0;
  const ClassMroValues* mro = nullptr;
  std::string ignored;
  if (class_mro_values(klass, mro, ignored)) {
    for (const auto& value : *mro) {
      auto* base = value_as_class(value);
      if (base == nullptr) continue;
      if (base->name == "dict") traits |= kInstanceHasDictBase;
      else if (base->name == "OrderedDict") traits |= kInstanceHasOrderedDictBase;
      else if (base->name == "defaultdict") traits |= kInstanceHasDefaultDictBase;
      else if (base->name == "list") traits |= kInstanceHasListBase;
      else if (base->name == "set") traits |= kInstanceHasSetBase;
      else if (base->name == "frozenset") traits |= kInstanceHasFrozenSetBase;
    }
  }
  // Class/base mutation bumps the class version, so cached traits are reused
  // by every instance allocation until the MRO can actually change.
  klass->instance_container_traits = traits;
  klass->instance_container_traits_version = klass->version;
  return traits;
}

} // namespace

bool class_try_enum_value_lookup(const Value& klass, const Value& value, Value& out) {
  auto* klass_obj = value_as_class(klass);
  if (klass_obj == nullptr || !attr_truthy_marker(klass_obj, "__xlang3_enum_marker__")) {
    return false;
  }
  auto it = klass_obj->attrs.find("_value2member_map_");
  if (it == klass_obj->attrs.end()) {
    return false;
  }
  auto* dict = value_as_dict(it->second);
  if (dict == nullptr) {
    return false;
  }
  for (const auto& entry : dict->entries) {
    if (enum_value_equal(entry.first, value)) {
      value_assign_fast(out, entry.second);
      return true;
    }
  }
  return false;
}

Value Value::class_object(
    std::string name,
    std::vector<std::pair<std::string, Value>> attrs,
    Value base,
    std::vector<std::string> instance_slots,
    Value metaclass,
    Value globals_module) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_object_model<ClassObject>(ObjectKind::Class);
  {
    std::lock_guard lock(live_classes_mutex());
    live_classes().insert(obj);
  }
  obj->name = std::move(name);
  obj->attrs.reserve(attrs.size() + instance_slots.size() + 1);
  obj->definition_attr_order.reserve(attrs.size());
  obj->base = std::move(base);
  obj->has_explicit_bases = obj->base.tag != ValueTag::Invalid;
  obj->metaclass = std::move(metaclass);
  obj->globals_module = std::move(globals_module);
  if (obj->base.tag != ValueTag::Invalid) {
    obj->bases.push_back(obj->base);
    if (auto* base_class = value_as_class(obj->base)) {
      std::string ignored;
      (void)choose_compatible_metaclass(obj->metaclass, base_class->metaclass, ignored);
      obj->has_descriptors = obj->has_descriptors || class_or_bases_have_descriptors(base_class);
      inherit_special_attr_flags(*obj, *base_class);
      obj->instance_slot_names = base_class->instance_slot_names;
      obj->allow_instance_dict = base_class->allow_instance_dict;
      obj->allow_weakref = base_class->allow_weakref;
    }
  }
  const size_t inherited_slot_count = obj->instance_slot_names.size();
  const bool inherited_instance_dict = obj->allow_instance_dict;
  const bool inherited_weakref = obj->allow_weakref;
  obj->own_instance_slot_declarations_known = true;
  bool has_explicit_slots = false;
  bool inferred_storage_mutation = false;
  for (auto& attr : attrs) {
    if (attr.first == "__new__" &&
        (value_as_function(attr.second) != nullptr || value_as_native_function(attr.second) != nullptr)) {
      attr.second = Value::static_method(attr.second);
    }
    if (object_value_is_descriptor(attr.second)) {
      obj->has_descriptors = true;
    }
    if (attr.first == "__slots__") {
      has_explicit_slots = true;
      obj->own_explicit_instance_slots = true;
      obj->restrict_instance_attrs = true;
      obj->allow_instance_dict = false;
      obj->allow_weakref = false;
      if (!collect_slot_names_from_value(
              attr.second, obj->instance_slot_names, obj->allow_instance_dict,
              obj->allow_weakref, obj->name, &obj->own_instance_slot_declarations)) {
        obj->own_instance_slot_declarations_known = false;
      }
    }
    if (attr.first == "__static_attributes__") {
      std::vector<std::string> static_attributes;
      bool ignored_dict = false;
      bool ignored_weakref = false;
      collect_slot_names_from_value(attr.second, static_attributes, ignored_dict, ignored_weakref);
      inferred_storage_mutation = ignored_dict || ignored_weakref;
    }
    update_special_attr_flags(*obj, attr.first);
    std::string attr_name = std::move(attr.first);
    auto [position, inserted] = obj->attrs.try_emplace(attr_name, std::move(attr.second));
    if (inserted) {
      obj->definition_attr_order.push_back(std::move(attr_name));
    } else {
      position->second = std::move(attr.second);
    }
  }
  if (obj->attrs.find("__qualname__") == obj->attrs.end()) {
    obj->attrs.emplace("__qualname__", Value::string(obj->name));
  }
  if (!has_explicit_slots) {
    obj->allow_instance_dict = true;
    obj->allow_weakref = true;
  } else {
    obj->allow_instance_dict = obj->allow_instance_dict || inherited_instance_dict;
    obj->allow_weakref = obj->allow_weakref || inherited_weakref;
  }
  if (obj->name == "object") {
    obj->allow_instance_dict = false;
    obj->allow_weakref = false;
  }
  if (!has_explicit_slots &&
      (inferred_storage_mutation ||
       std::find(instance_slots.begin(), instance_slots.end(), "__dict__") != instance_slots.end() ||
       std::find(instance_slots.begin(), instance_slots.end(), "__weakref__") != instance_slots.end())) {
    instance_slots.clear();
  }
  for (auto& slot : instance_slots) {
    if (!obj->restrict_instance_attrs ||
        std::find(obj->instance_slot_names.begin(), obj->instance_slot_names.end(), slot) !=
            obj->instance_slot_names.end()) {
      // Explicit __slots__ has already recorded these compiler-provided names.
      // Native/compiler own layouts without __slots__ retain every occurrence.
      if (!has_explicit_slots && slot != "__dict__" && slot != "__weakref__")
        obj->own_instance_slot_declarations.push_back(slot);
      add_unique_slot_name(obj->instance_slot_names, slot);
    }
  }
  for (size_t i = 0; i < obj->instance_slot_names.size(); ++i) {
    obj->instance_slot_indices[obj->instance_slot_names[i]] = static_cast<uint32_t>(i);
  }
  for (size_t i = inherited_slot_count; i < obj->instance_slot_names.size(); ++i) {
    const auto& slot_name = obj->instance_slot_names[i];
    if (slot_name == "__dict__" || slot_name == "__weakref__" || obj->attrs.find(slot_name) != obj->attrs.end()) {
      continue;
    }
    obj->attrs.emplace(slot_name, slot_descriptor(obj->name, slot_name, static_cast<uint32_t>(i)));
    obj->has_descriptors = true;
  }
  v.as.obj = &obj->header;
  for (auto& attr : obj->attrs) {
    slot_descriptor_set_owner_class(attr.second, v);
  }
  for (const auto& direct_base : obj->bases) {
    class_register_subclass(value_as_class(direct_base), obj);
  }
  return v;
}

// Dict subclasses keep their Python attribute dictionary separate from entries.
// This accessor sits on hot attribute and method paths, so ordinary instances
// use the flag to avoid a linear scan of attrs. Keep the flag synchronized in
// every writer that can create the reserved marker; graph restore derives it
// from the serialized attribute names. Keeping the marker in attrs also
// preserves the separate dictionary through the existing instance graph codec.
Value& instance_attribute_storage(InstanceObject& instance) {
  if (instance.has_separate_attribute_storage) {
    for (auto& attr : instance.attrs) {
      if (attr.first == "#__dict__") return attr.second;
    }
  }
  return instance.mapping_storage;
}

bool builtin_is_native_object_identity_compare(const NativeFunctionObject& native) noexcept;

namespace {

bool object_get_special_method_impl(
    Runtime& runtime, const Value& object, const std::string& name,
    Value& out, std::string& error, const NativeFunctionObject** native_identity);

} // namespace

bool runtime_value_compare(
    Runtime& runtime,
    const std::string& op,
    const Value& lhs,
    const Value& rhs,
    Value& out,
    std::string& error) {
  const char* left_method_name = nullptr;
  const char* right_method_name = nullptr;
  if (op == "==") left_method_name = right_method_name = "__eq__";
  else if (op == "!=") left_method_name = right_method_name = "__ne__";
  else if (op == "<") { left_method_name = "__lt__"; right_method_name = "__gt__"; }
  else if (op == "<=") { left_method_name = "__le__"; right_method_name = "__ge__"; }
  else if (op == ">") { left_method_name = "__gt__"; right_method_name = "__lt__"; }
  else if (op == ">=") { left_method_name = "__ge__"; right_method_name = "__le__"; }

  auto call_comparison_method = [&](const Value& target, const Value& argument,
                                    const char* method_name, bool& handled) -> bool {
    handled = false;
    if (auto* target_class = value_as_class(target); target_class != nullptr && method_name != nullptr) {
      auto* metaclass = value_as_class(target_class->metaclass);
      if (metaclass == nullptr) return true;
      bool invert_result = false;
      Value overridden_eq;
      Value overridden_ne;
      std::string lookup_error;
      const bool has_overridden_eq = object_lookup_class_attr_before_base(
          target_class->metaclass, "__eq__", "type", overridden_eq,
          lookup_error);
      lookup_error.clear();
      const bool has_overridden_ne = object_lookup_class_attr_before_base(
          target_class->metaclass, "__ne__", "type", overridden_ne,
          lookup_error);
      if (op == "!=" && !has_overridden_ne && has_overridden_eq) {
        method_name = "__eq__";
        invert_result = true;
      }
      Value method;
      std::string ignored;
      if (!object_get_attr(target_class->metaclass, method_name, method, ignored)) return true;
      Value call_args[2] = {target, argument};
      if (!runtime_call_callable(runtime, method, call_args, 2, out, error)) return false;
      const Value* not_implemented = runtime.find_builtin("NotImplemented");
      handled = not_implemented == nullptr || !value_is(out, *not_implemented);
      if (handled && invert_result) {
        bool truth = false;
        if (!runtime_truthy(runtime, out, truth, error)) return false;
        value_set_bool(out, !truth);
      }
      return true;
    }
    auto* instance = value_as_instance(target);
    if (instance == nullptr || method_name == nullptr) return true;
    auto* klass = value_as_class(instance->klass);
    bool invert_result = false;
    // Only != may fall back from __ne__ to __eq__. Ordering operations such as
    // __lt__ are common in native heap algorithms and must not walk the class
    // hierarchy for equality methods on every comparison.
    bool has_overridden_eq = false;
    bool has_overridden_ne = false;
    if (op == "!=" && klass != nullptr) {
      Value overridden_eq;
      Value overridden_ne;
      std::string lookup_error;
      has_overridden_eq = object_lookup_class_attr_before_base(
          instance->klass, "__eq__", "object", overridden_eq, lookup_error);
      lookup_error.clear();
      has_overridden_ne = object_lookup_class_attr_before_base(
          instance->klass, "__ne__", "object", overridden_ne, lookup_error);
    }
    if (op == "!=" && !has_overridden_ne && has_overridden_eq) {
      method_name = "__eq__";
      invert_result = true;
    }
    if (klass != nullptr && klass->attrs.find(method_name) == klass->attrs.end() &&
        class_has_builtin_comparison_base(klass)) {
      return true;
    }

    // Native algorithms such as _heapq enter rich comparison from C++ rather
    // than an IR CALL instruction, so per-callsite caches cannot help here.
    // For ordering, cache only raw Python __lt__/__gt__ functions on the live
    // receiver class and invoke them with the explicit receiver. This skips a
    // repeated MRO walk and temporary bound-method allocation while retaining
    // the ordinary Python frame, monitoring, exceptions, and NotImplemented
    // fallback. The class version is checked before touching the weak pointer;
    // descriptor and native-method cases stay on the generic path.
    if (op == "<" && method_name != nullptr) {
      auto* instance = value_as_instance(target);
      auto* receiver_class = instance == nullptr ? nullptr : value_as_class(instance->klass);
      ClassRichCompareFunctionCache* cache = nullptr;
      if (receiver_class != nullptr) {
        if (std::strcmp(method_name, "__lt__") == 0) {
          cache = &receiver_class->rich_compare_lt_cache;
        } else if (std::strcmp(method_name, "__gt__") == 0) {
          cache = &receiver_class->rich_compare_gt_cache;
        }
      }

      Value raw_function;
      if (cache != nullptr && cache->class_version == receiver_class->version &&
          cache->function != nullptr) {
        raw_function.tag = ValueTag::Object;
        raw_function.as.obj = &cache->function->header;
        retain(raw_function);
      } else if (receiver_class != nullptr && cache != nullptr) {
        Value resolved;
        std::string lookup_error;
        if (class_lookup_attr(receiver_class, method_name, resolved, lookup_error)) {
          if (auto* function = value_as_function(resolved)) {
            cache->function = function;
            cache->class_version = receiver_class->version;
            raw_function = std::move(resolved);
          }
        }
      }

      if (raw_function.tag != ValueTag::Invalid) {
        // The operands remain owned by the comparison caller through this
        // synchronous call. Borrowing avoids two refcount retain/release pairs
        // per native rich-comparison callback; a normal Python frame takes
        // ownership when it binds the arguments.
        if (cache != nullptr && cache->class_version == receiver_class->version &&
            cache->function != nullptr && cache->function->module != nullptr &&
            xlang_vm_try_cached_slot_double_compare(
                runtime, *cache->function->module, *cache->function,
                *receiver_class, target, argument, *cache, out)) {
          handled = true;
          return true;
        }
        Value call_args[2];
        value_borrow_assign_fast(call_args[0], target);
        value_borrow_assign_fast(call_args[1], argument);
        if (!runtime_call_callable(runtime, raw_function, call_args, 2, out, error)) return false;
        const Value* not_implemented = runtime.find_builtin("NotImplemented");
        handled = not_implemented == nullptr || !value_is(out, *not_implemented);
        return true;
      }
    }

    Value method;
    std::string ignored;
    const NativeFunctionObject* native_identity = nullptr;
    const bool equality = op == "==" || op == "!=";
    if (!object_get_special_method_impl(
            runtime, target, method_name, method, ignored, equality ? &native_identity : nullptr)) {
      return true;
    }

    const Value* not_implemented = nullptr;
    if (native_identity != nullptr) {
      not_implemented = runtime.find_builtin("NotImplemented");
    }
    // The live class lookup selected exactly object.__eq__ or object.__ne__.
    // Keep their normal callback and the caller's per-operand dispatch order.
    // An unlocked GC reader, a monitoring callback, or an old result's
    // finalizer can observe a tracked bound method during the ordinary call.
    constexpr int64_t native_monitoring = kSysMonitoringEventCall |
        kSysMonitoringEventCRaise | kSysMonitoringEventCReturn;
    if (native_identity != nullptr && not_implemented != nullptr &&
        xlang_runtime_execution_depth() != 0 &&
        (out.tag != ValueTag::Object || value_is(out, *not_implemented)) &&
        !sys_monitoring_event_may_dispatch(native_monitoring)) {
      Value arguments[2] = {target, argument};
      runtime_set_object_finalization_context(&runtime);
      if (!native_identity->callback(runtime, arguments, 2, out, error, native_identity->user_data)) {
        return false;
      }
    } else {
      if (native_identity != nullptr) method = Value::bound_method(target, method);
      if (!runtime_call_callable(runtime, method, &argument, 1, out, error)) return false;
      not_implemented = runtime.find_builtin("NotImplemented");
    }
    handled = not_implemented == nullptr || !value_is(out, *not_implemented);
    if (handled && invert_result) {
      bool truth = false;
      if (!runtime_truthy(runtime, out, truth, error)) return false;
      value_set_bool(out, !truth);
    }
    return true;
  };

  bool handled = false;
  if (!call_comparison_method(lhs, rhs, left_method_name, handled) || handled) return handled;
  if (!call_comparison_method(rhs, lhs, right_method_name, handled) || handled) return handled;

  if (auto* left_set = value_as_set(lhs)) {
    if (auto* right_set = value_as_set(rhs)) {
      const auto all_items_in = [&](const SetObject& source, const SetObject& target, bool& result) {
        for (const auto& source_item : source.items) {
          bool found = false;
          for (const auto& target_item : target.items) {
            if (value_is(source_item, target_item)) {
              found = true;
              break;
            }
            Value equal;
            if (!runtime_value_compare(runtime, "==", source_item, target_item, equal, error)) {
              return false;
            }
            bool is_equal = false;
            if (!runtime_truthy(runtime, equal, is_equal, error)) {
              return false;
            }
            if (is_equal) {
              found = true;
              break;
            }
          }
          if (!found) {
            result = false;
            return true;
          }
        }
        result = true;
        return true;
      };

      bool result = false;
      bool contains = false;
      if (op == "==" || op == "!=") {
        if (left_set->items.size() == right_set->items.size() &&
            !all_items_in(*left_set, *right_set, contains)) return false;
        const bool equal = left_set->items.size() == right_set->items.size() && contains;
        result = op == "==" ? equal : !equal;
      } else if (op == "<" || op == "<=") {
        const bool size_allows = op == "<"
            ? left_set->items.size() < right_set->items.size()
            : left_set->items.size() <= right_set->items.size();
        if (size_allows && !all_items_in(*left_set, *right_set, contains)) return false;
        result = size_allows && contains;
      } else if (op == ">" || op == ">=") {
        const bool size_allows = op == ">"
            ? right_set->items.size() < left_set->items.size()
            : right_set->items.size() <= left_set->items.size();
        if (size_allows && !all_items_in(*right_set, *left_set, contains)) return false;
        result = size_allows && contains;
      } else {
        error = "unknown comparison operator";
        return false;
      }
      value_set_bool(out, result);
      return true;
    }
  }

  if (op == "<" || op == "<=" || op == ">" || op == ">=") {
    const auto sequence_size = [](const Value& value, size_t& size) -> bool {
      if (auto* tuple = value_as_tuple(value)) {
        size = tuple->items.size();
        return true;
      }
      if (auto* list = value_as_list_storage(value)) {
        size = list->items.size();
        return true;
      }
      return false;
    };
    const auto sequence_item = [](const Value& value, size_t index) -> const Value& {
      if (auto* tuple = value_as_tuple(value)) return tuple->items[index];
      return value_as_list_storage(value)->items[index];
    };
    size_t left_size = 0;
    size_t right_size = 0;
    if (sequence_size(lhs, left_size) && sequence_size(rhs, right_size)) {
      const size_t common = std::min(left_size, right_size);
      // Exact scalar tuple keys are common in sorting workloads.  Their
      // comparisons cannot run user-defined rich-comparison methods, so keep
      // lexicographic comparison in this frame and avoid recursively building
      // temporary Values and truth-testing each element.  Any object or
      // subclass still takes the general runtime path below to preserve Python
      // comparison dispatch.
      const auto primitive_scalar = [](const Value& value) {
        return value.tag == ValueTag::Bool || value.tag == ValueTag::Int64 ||
            value.tag == ValueTag::Double || value_as_string(value) != nullptr;
      };
      for (size_t i = 0; i < common; ++i) {
        const auto& left_item = sequence_item(lhs, i);
        const auto& right_item = sequence_item(rhs, i);
        if (primitive_scalar(left_item) && primitive_scalar(right_item)) {
          // Equal same-tag scalars (especially integer tuple prefixes during
          // sort) need no comparator call; mixed numeric tags still go through
          // value_compare so bool/int/float equality stays Python-compatible.
          if (value_is(left_item, right_item)) continue;
          Value equal;
          if (!value_compare("==", left_item, right_item, equal, error)) return false;
          if (equal.tag == ValueTag::Bool && equal.as.b) continue;
          return value_compare(
              (op == "<" || op == "<=") ? "<" : ">",
              left_item, right_item, out, error);
        }
        Value equal;
        if (!runtime_value_compare(runtime, "==", left_item, right_item, equal, error)) {
          return false;
        }
        bool same = false;
        if (!runtime_truthy(runtime, equal, same, error)) return false;
        if (same) continue;
        return runtime_value_compare(
            runtime,
            (op == "<" || op == "<=") ? "<" : ">",
            left_item,
            right_item,
            out,
            error);
      }
      const bool result = op == "<" ? left_size < right_size
          : op == "<=" ? left_size <= right_size
          : op == ">" ? left_size > right_size
          : left_size >= right_size;
      value_set_bool(out, result);
      return true;
    }
  }

  if (op == "==" || op == "!=") {
    const bool equality = op == "==";
    auto binary_payload = [](const Value& value, std::string& payload) -> bool {
      if (auto* bytes = value_as_bytes(value)) {
        payload = bytes_object_to_string(*bytes);
        return true;
      }
      if (auto* bytes = value_as_bytearray(value)) {
        payload = bytes->value;
        return true;
      }
      if (value_as_instance(value) != nullptr) {
        Value stored;
        std::string ignored;
        if (object_get_attr(value, "__xlang3_bytes_value__", stored, ignored)) {
          if (auto* bytes = value_as_bytes(stored)) {
            payload = bytes_object_to_string(*bytes);
            return true;
          }
          if (auto* bytes = value_as_bytearray(stored)) {
            payload = bytes->value;
            return true;
          }
        }
      }
      return false;
    };
    std::string left_binary;
    std::string right_binary;
    if (binary_payload(lhs, left_binary) && binary_payload(rhs, right_binary)) {
      const bool same = left_binary == right_binary;
      value_set_bool(out, equality ? same : !same);
      return true;
    }
    if (auto* left_range = value_as_range(lhs)) {
      if (auto* right_range = value_as_range(rhs);
          right_range != nullptr && left_range->int64_backed && right_range->int64_backed) {
        const auto range_length = [](const RangeObject& range) -> uint64_t {
          if (range.step > 0) {
            if (range.start >= range.stop) return 0;
            return static_cast<uint64_t>((range.stop - range.start - 1) / range.step) + 1;
          }
          if (range.start <= range.stop) return 0;
          return static_cast<uint64_t>((range.start - range.stop - 1) / -range.step) + 1;
        };
        const uint64_t left_length = range_length(*left_range);
        const uint64_t right_length = range_length(*right_range);
        const bool ranges_equal = left_length == right_length &&
            (left_length == 0 ||
             (left_range->start == right_range->start &&
              (left_length == 1 || left_range->step == right_range->step)));
        value_set_bool(out, equality ? ranges_equal : !ranges_equal);
        return true;
      }
    }
    if (auto* left_slice = value_as_slice(lhs)) {
      if (auto* right_slice = value_as_slice(rhs)) {
        for (const auto& parts : {std::pair<const Value*, const Value*>(&left_slice->start, &right_slice->start),
                                  {&left_slice->stop, &right_slice->stop},
                                  {&left_slice->step, &right_slice->step}}) {
          Value equal;
          if (!runtime_value_compare(runtime, "==", *parts.first, *parts.second, equal, error)) return false;
          if (equal.tag != ValueTag::Bool || !equal.as.b) { value_set_bool(out, !equality); return true; }
        }
        value_set_bool(out, equality);
        return true;
      }
    }
    if (value_as_code(lhs) != nullptr && value_as_code(rhs) != nullptr) {
      static constexpr const char* attrs[] = {
          "co_argcount", "co_posonlyargcount", "co_kwonlyargcount", "co_nlocals",
          "co_flags", "co_firstlineno", "co_name", "co_qualname", "co_code",
          "co_consts", "co_names", "co_varnames", "co_freevars", "co_cellvars"};
      for (const char* name : attrs) {
        Value left_attr, right_attr, equal;
        if (!attribute_get(lhs, name, left_attr, error) || !attribute_get(rhs, name, right_attr, error) ||
            !runtime_value_compare(runtime, "==", left_attr, right_attr, equal, error)) return false;
        if (equal.tag != ValueTag::Bool || !equal.as.b) { value_set_bool(out, !equality); return true; }
      }
      value_set_bool(out, equality);
      return true;
    }
    if (auto* left_method = value_as_bound_method(lhs)) {
      if (auto* right_method = value_as_bound_method(rhs)) {
        Value selves_equal;
        if (!runtime_value_compare(runtime, "==", left_method->self, right_method->self, selves_equal, error)) {
          return false;
        }
        const bool methods_equal = selves_equal.tag == ValueTag::Bool && selves_equal.as.b &&
            value_is(left_method->function, right_method->function);
        value_set_bool(out, equality ? methods_equal : !methods_equal);
        return true;
      }
    }
    if (auto* left_alias = value_as_generic_alias(lhs)) {
      if (auto* right_alias = value_as_generic_alias(rhs)) {
        if (left_alias->is_union != right_alias->is_union) {
          value_set_bool(out, !equality);
          return true;
        }
        if (left_alias->is_union) {
          auto* left_args = value_as_tuple(left_alias->args);
          auto* right_args = value_as_tuple(right_alias->args);
          if (left_args == nullptr || right_args == nullptr ||
              left_args->items.size() != right_args->items.size()) {
            value_set_bool(out, !equality);
            return true;
          }
          std::vector<bool> matched(right_args->items.size(), false);
          for (const auto& left_item : left_args->items) {
            bool found = false;
            for (size_t i = 0; i < right_args->items.size(); ++i) {
              if (matched[i]) continue;
              Value item_equal;
              if (!runtime_value_compare(
                      runtime, "==", left_item, right_args->items[i], item_equal, error)) {
                return false;
              }
              if (item_equal.tag == ValueTag::Bool && item_equal.as.b) {
                matched[i] = true;
                found = true;
                break;
              }
            }
            if (!found) {
              value_set_bool(out, !equality);
              return true;
            }
          }
          value_set_bool(out, equality);
          return true;
        }
        Value origins_equal;
        if (!runtime_value_compare(runtime, "==", left_alias->origin, right_alias->origin, origins_equal, error)) {
          return false;
        }
        if (origins_equal.tag != ValueTag::Bool || !origins_equal.as.b) {
          value_set_bool(out, !equality);
          return true;
        }
        Value args_equal;
        if (!runtime_value_compare(runtime, "==", left_alias->args, right_alias->args, args_equal, error)) {
          return false;
        }
        const bool aliases_equal = args_equal.tag == ValueTag::Bool && args_equal.as.b;
        value_set_bool(out, equality ? aliases_equal : !aliases_equal);
        return true;
      }
    }
    auto mapping_storage = [](const Value& value) -> const DictObject* {
      if (auto* dict = value_as_dict(value)) return dict;
      if (auto* instance = value_as_instance(value)) {
        auto* klass = value_as_class(instance->klass);
        if (klass != nullptr && class_has_builtin_base_name(klass, "dict"))
          return value_as_dict(instance->mapping_storage);
      }
      return nullptr;
    };
    if (auto* left_dict = mapping_storage(lhs)) {
      if (auto* right_dict = mapping_storage(rhs)) {
        if (left_dict == right_dict) {
          value_set_bool(out, equality);
          return true;
        }
        if (left_dict->entries.size() != right_dict->entries.size()) {
          value_set_bool(out, !equality);
          return true;
        }
        bool same_order = true;
        for (size_t i = 0; i < left_dict->entries.size(); ++i) {
          const auto& left_entry = left_dict->entries[i];
          const auto& right_entry = right_dict->entries[i];
          Value keys_equal;
          if (!value_is(left_entry.first, right_entry.first) &&
              !runtime_value_compare(runtime, "==", left_entry.first, right_entry.first, keys_equal, error)) {
            return false;
          }
          if (!value_is(left_entry.first, right_entry.first) &&
              (keys_equal.tag != ValueTag::Bool || !keys_equal.as.b)) {
            same_order = false;
            break;
          }
          Value values_equal;
          if (!value_is(left_entry.second, right_entry.second) &&
              !runtime_value_compare(runtime, "==", left_entry.second, right_entry.second, values_equal, error)) {
            return false;
          }
          if (!value_is(left_entry.second, right_entry.second) &&
              (values_equal.tag != ValueTag::Bool || !values_equal.as.b)) {
            value_set_bool(out, !equality);
            return true;
          }
        }
        if (same_order) {
          value_set_bool(out, equality);
          return true;
        }
        for (const auto& left_entry : left_dict->entries) {
          const Value* matched_value = nullptr;
          for (const auto& right_entry : right_dict->entries) {
            Value keys_equal;
            if (!value_is(left_entry.first, right_entry.first) &&
                !runtime_value_compare(runtime, "==", left_entry.first, right_entry.first, keys_equal, error)) {
              return false;
            }
            if (value_is(left_entry.first, right_entry.first) ||
                (keys_equal.tag == ValueTag::Bool && keys_equal.as.b)) {
              matched_value = &right_entry.second;
              break;
            }
          }
          if (matched_value == nullptr) {
            value_set_bool(out, !equality);
            return true;
          }
          Value values_equal;
          if (!value_is(left_entry.second, *matched_value) &&
              !runtime_value_compare(runtime, "==", left_entry.second, *matched_value, values_equal, error)) {
            return false;
          }
          if (!value_is(left_entry.second, *matched_value) &&
              (values_equal.tag != ValueTag::Bool || !values_equal.as.b)) {
            value_set_bool(out, !equality);
            return true;
          }
        }
        value_set_bool(out, equality);
        return true;
      }
    }
    if (auto* left_list = value_as_list_storage(lhs)) {
      if (auto* right_list = value_as_list_storage(rhs)) {
        if (left_list == right_list) {
          value_set_bool(out, equality);
          return true;
        }
        if (left_list->items.size() != right_list->items.size()) {
          value_set_bool(out, !equality);
          return true;
        }
        for (size_t i = 0; i < left_list->items.size(); ++i) {
          if (value_is(left_list->items[i], right_list->items[i])) continue;
          Value items_equal;
          if (!runtime_value_compare(runtime, "==", left_list->items[i], right_list->items[i], items_equal, error)) {
            return false;
          }
          if (items_equal.tag != ValueTag::Bool || !items_equal.as.b) {
            value_set_bool(out, !equality);
            return true;
          }
        }
        value_set_bool(out, equality);
        return true;
      }
    }
    Value left_tuple_storage;
    Value right_tuple_storage;
    auto tuple_storage = [](const Value& value, Value& storage) -> const TupleObject* {
      if (auto* tuple = value_as_tuple(value)) return tuple;
      if (value_as_instance(value) == nullptr) return nullptr;
      std::string ignored;
      if (!object_get_attr(value, "__xlang3_tuple_value__", storage, ignored)) return nullptr;
      return value_as_tuple(storage);
    };
    if (auto* left_tuple = tuple_storage(lhs, left_tuple_storage)) {
      if (auto* right_tuple = tuple_storage(rhs, right_tuple_storage)) {
        if (left_tuple == right_tuple) {
          value_set_bool(out, equality);
          return true;
        }
        if (left_tuple->items.size() != right_tuple->items.size()) {
          value_set_bool(out, !equality);
          return true;
        }
        for (size_t i = 0; i < left_tuple->items.size(); ++i) {
          if (value_is(left_tuple->items[i], right_tuple->items[i])) continue;
          Value items_equal;
          if (!runtime_value_compare(runtime, "==", left_tuple->items[i], right_tuple->items[i], items_equal, error)) {
            return false;
          }
          if (items_equal.tag != ValueTag::Bool || !items_equal.as.b) {
            value_set_bool(out, !equality);
            return true;
          }
        }
        value_set_bool(out, equality);
        return true;
      }
    }
  }
  return value_compare(op, lhs, rhs, out, error);
}

bool runtime_value_contains(
    Runtime& runtime,
    const Value& container,
    const Value& item,
    bool& out,
    std::string& error) {
  const auto contains_in = [&](const auto& items) {
    for (const auto& candidate : items) {
      if (value_is(candidate, item)) {
        out = true;
        return true;
      }
      Value equal;
      if (!runtime_value_compare(runtime, "==", candidate, item, equal, error)) return false;
      bool is_equal = false;
      if (!runtime_truthy(runtime, equal, is_equal, error)) return false;
      if (is_equal) {
        out = true;
        return true;
      }
    }
    out = false;
    return true;
  };
  auto* container_instance = value_as_instance(container);
  auto* container_class = container_instance == nullptr
      ? nullptr
      : value_as_class(container_instance->klass);
  const bool dict_subclass_payload =
      container_instance != nullptr && container_class != nullptr &&
      class_has_builtin_base_name(container_class, "dict") &&
      value_as_dict(container_instance->mapping_storage) != nullptr;
  if (value_as_dict(container) != nullptr || dict_subclass_payload) {
    Value target = container;
    if (dict_subclass_payload) {
      target = container_instance->mapping_storage;
    }
    Value ignored;
    if (mapping_get_item_runtime(runtime, target, item, ignored, error)) {
      out = true;
      return true;
    }
    if (error == "key not found") {
      error.clear();
      out = false;
      return true;
    }
    return false;
  }
  if (auto* list = value_as_list(container)) return contains_in(list->items);
  if (auto* tuple = value_as_tuple(container)) return contains_in(tuple->items);
  if (auto* set = value_as_set(container)) {
    const auto runtime_hash = [&](const Value& value, int64_t& hash) -> bool {
      if (value_as_instance(value) != nullptr) {
        Value method;
        std::string ignored;
        if (object_get_attr(value, "__hash__", method, ignored)) {
          if (method.tag == ValueTag::None) {
            error = "unhashable type";
            runtime.raise_class_error("TypeError", error);
            return false;
          }
          Value result;
          if (!runtime_call_callable(runtime, method, nullptr, 0, result, error)) return false;
          if (result.tag != ValueTag::Int64) {
            error = "__hash__ method should return an integer";
            runtime.raise_class_error("TypeError", error);
            return false;
          }
          hash = result.as.i64;
          return true;
        }
      }
      size_t raw = 0;
      // Set insertion records hashes through runtime_value_hash_key. Use the
      // same recursive path here so tuples containing user-hashable values
      // probe the bucket chosen at insertion rather than an identity hash.
      if (!runtime_value_hash_key(runtime, value, raw, error)) return false;
      hash = static_cast<int64_t>(raw);
      return true;
    };
    int64_t item_hash = 0;
    if (!runtime_hash(item, item_hash)) return false;
    const size_t hash = static_cast<size_t>(item_hash);
    const auto matches_index = [&](size_t index, bool& matches) {
      Value candidate = set->items[index];
      if (value_is(candidate, item)) {
        matches = true;
        return true;
      }
      if (set->item_hashes[index] != hash) {
        matches = false;
        return true;
      }
      Value equal;
      if (!runtime_value_compare(runtime, "==", candidate, item, equal, error)) return false;
      return runtime_truthy(runtime, equal, matches, error);
    };
    // Equality can run Python and mutate this set. Retry against the current
    // content version before using another cached bucket position.
    for (;;) {
      const uint64_t content_version = set->content_version;
      const bool indexed = set_prepare_membership_index(*set);
      bool restart = false;
      if (indexed && item.tag == ValueTag::Object && item.as.obj != nullptr) {
        for (size_t index = set_membership_identity_first(*set, item);
             index != kSetMembershipIndexEmpty;
             index = set_membership_identity_next(*set, index)) {
          if (set->content_version != content_version) {
            restart = true;
            break;
          }
          if (value_is(set->items[index], item)) {
            out = true;
            return true;
          }
        }
      }
      if (restart) continue;
      if (indexed) {
        for (size_t index = set_membership_index_first(*set, hash);
             index != kSetMembershipIndexEmpty;
             index = set_membership_index_next(*set, index)) {
          if (set->content_version != content_version) {
            restart = true;
            break;
          }
          bool matches = false;
          if (!matches_index(index, matches)) return false;
          if (set->content_version != content_version) {
            restart = true;
            break;
          }
          if (matches) {
            out = true;
            return true;
          }
        }
      } else {
        for (size_t index = 0; index < set->items.size(); ++index) {
          if (set->content_version != content_version) {
            restart = true;
            break;
          }
          bool matches = false;
          if (!matches_index(index, matches)) return false;
          if (set->content_version != content_version) {
            restart = true;
            break;
          }
          if (matches) {
            out = true;
            return true;
          }
        }
      }
      if (restart) continue;
      out = false;
      return true;
    }
  }
  Value contains_method;
  std::string ignored;
  if (object_get_attr(container, "__contains__", contains_method, ignored)) {
    Value result;
    if (!runtime_call_callable(runtime, contains_method, &item, 1, result, error)) return false;
    return runtime_truthy(runtime, result, out, error);
  }
  const auto* dict_view = value_as_dict_view(container);
  const bool values_view = dict_view != nullptr &&
      dict_view->kind == DictIterationKind::Values;
  if (!values_view && value_contains(container, item, out, ignored)) {
    return true;
  }
  Value iterator;
  if (!runtime_get_iter(runtime, container, iterator, error)) {
    if (error.empty()) error = "object is not a container";
    return false;
  }
  while (true) {
    Value candidate;
    bool done = false;
    if (!sequence_iter_next(iterator, done, candidate, error)) {
      return false;
    }
    if (done) {
      out = false;
      return true;
    }
    if (value_is(candidate, item)) {
      out = true;
      return true;
    }
    Value equal;
    if (!runtime_value_compare(runtime, "==", candidate, item, equal, error)) return false;
    bool is_equal = false;
    if (!runtime_truthy(runtime, equal, is_equal, error)) return false;
    if (is_equal) {
      out = true;
      return true;
    }
  }
}

Value Value::instance(Value klass) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_instance_object();
  // The by-value argument already owns the class and is unused after this
  // assignment. Transfer it instead of retaining and dropping another owner
  // for every instance. The helper still promotes a moved borrowed argument
  // to ownership; a plain std::move would leave that instance unprotected.
  value_move_assign_fast(obj->klass, klass);
  if (auto* klass_obj = value_as_class(obj->klass)) {
    obj->slot_count = static_cast<uint32_t>(klass_obj->instance_slot_names.size());
    if (obj->slot_count > 8) {
      obj->overflow_slots.assign(obj->slot_count, Value::invalid());
    }
    const uint8_t container_traits = class_instance_container_traits(klass_obj);
    if ((container_traits & (kInstanceHasDictBase | kInstanceHasOrderedDictBase |
                            kInstanceHasDefaultDictBase)) != 0) {
      obj->mapping_storage = Value::dict({});
      obj->attrs.emplace_back("#__dict__", Value::dict({}));
      obj->has_separate_attribute_storage = true;
    }
    if ((container_traits & kInstanceHasListBase) != 0) {
      obj->sequence_storage = Value::list({});
    }
    if ((container_traits & kInstanceHasSetBase) != 0) {
      obj->sequence_storage = Value::set({});
    } else if ((container_traits & kInstanceHasFrozenSetBase) != 0) {
      obj->sequence_storage = Value::frozenset({});
    }
  }
  if (obj->slot_count == 0) {
    obj->attrs.reserve(4);
  }
  v.as.obj = &obj->header;
  return v;
}

Value Value::bound_method(Value self, Value function) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_bound_method_object();
  obj->self = std::move(self);
  obj->function = std::move(function);
  v.as.obj = &obj->header;
  return v;
}

Value Value::static_method(Value function) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_object_model<StaticMethodObject>(ObjectKind::StaticMethod);
  obj->function = std::move(function);
  v.as.obj = &obj->header;
  return v;
}

Value Value::class_method(Value function) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_object_model<ClassMethodObject>(ObjectKind::ClassMethod);
  obj->function = std::move(function);
  v.as.obj = &obj->header;
  return v;
}

Value Value::super_object(Value klass, Value self) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_object_model<SuperObject>(ObjectKind::Super);
  obj->klass = std::move(klass);
  obj->self = std::move(self);
  v.as.obj = &obj->header;
  return v;
}

Value slot_descriptor(std::string owner_name, std::string name, uint32_t index) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_object_model<SlotDescriptorObject>(ObjectKind::SlotDescriptor);
  value_set_invalid(obj->owner_class);
  obj->owner_name = std::move(owner_name);
  obj->name = std::move(name);
  obj->index = index;
  v.as.obj = &obj->header;
  return v;
}

void slot_descriptor_set_owner_class(Value& descriptor, const Value& owner_class) {
  if (auto* slot = value_as_slot_descriptor(descriptor)) {
    auto* previous = value_as_class(slot->owner_class);
    auto* next = value_as_class(owner_class);
    if (previous != nullptr && previous != next) {
      // Fresh descriptors have no existing proof. Rebinding a live shared
      // descriptor must invalidate all inherited caches before old-owner release.
      class_forget_slot_declarations(previous);
      class_forget_slot_declarations(next);
    }
    value_assign_fast(slot->owner_class, owner_class);
  }
}

void class_forget_slot_declarations(ClassObject* klass) {
  if (klass == nullptr) return;
  klass->own_instance_slot_declarations_known = false;
  invalidate_class_lookup_caches(klass);
}

bool slot_descriptor_validate_receiver_owner(
    const SlotDescriptorObject& descriptor, const Value& receiver, std::string& error) {
  const auto* owner = value_as_class(descriptor.owner_class);
  // Legacy native/restored descriptors can have no class identity. Preserve
  // their existing bounds/payload checks; known Python owners are authoritative.
  if (owner == nullptr) return true;
  const auto* instance = value_as_instance(receiver);
  const auto* receiver_class = instance == nullptr ? nullptr : value_as_class(instance->klass);
  if (receiver_class != nullptr && class_is_subclass(receiver_class, owner)) return true;
  error = slot_descriptor_wrong_receiver_error(descriptor, receiver);
  return false;
}

bool class_allows_raw_instance_slot_fallback(
    ClassObject* klass, const std::string& name, std::string* owner_error) {
  const ClassMroValues* mro = nullptr;
  std::string ignored;
  if (klass == nullptr || !class_mro_values(klass, mro, ignored)) return true;
  bool explicit_name = false;
  for (const auto& value : *mro) {
    auto* candidate = value_as_class(value);
    if (candidate == nullptr || !candidate->own_explicit_instance_slots ||
        std::find(candidate->own_instance_slot_declarations.begin(),
                  candidate->own_instance_slot_declarations.end(), name) ==
            candidate->own_instance_slot_declarations.end()) continue;
    // Explicit __slots__ reserves memory, not an independent attribute name.
    // Only a live member descriptor exposes that memory. After deletion or
    // replacement, normal __dict__/missing-attribute fallback must take over;
    // a saved descriptor still addresses its physical slot directly.
    explicit_name = true;
    break;
  }
  Value descriptor;
  const auto* slot = class_lookup_attr(klass, name, descriptor, ignored)
      ? value_as_slot_descriptor(descriptor) : nullptr;
  if (slot != nullptr) {
    const auto* owner = value_as_class(slot->owner_class);
    if (owner != nullptr && !class_is_subclass(klass, owner)) {
      if (owner_error != nullptr)
        *owner_error = "descriptor '" + slot->name + "' for '" + slot->owner_name +
            "' objects doesn't apply to a '" + klass->name + "' object";
      return false;
    }
    // A valid alias is still a descriptor access to its original field, not
    // permission to use the requested alias's independently inferred storage.
    return slot->name == name;
  }
  return !explicit_name;
}

bool object_model_class_is_live(const ClassObject* klass) {
  std::lock_guard lock(live_classes_mutex());
  return live_classes().find(klass) != live_classes().end();
}

void object_model_release_object(Object* object) {
  switch (object->kind) {
    case ObjectKind::Class: {
      auto* klass = reinterpret_cast<ClassObject*>(object);
      {
        std::lock_guard lock(live_classes_mutex());
        live_classes().erase(klass);
      }
      for (const auto& base : klass->bases) {
        class_unregister_subclass(value_as_class(base), klass);
      }
      delete klass;
      break;
    }
    case ObjectKind::Instance:
      recycle_instance_object(reinterpret_cast<InstanceObject*>(object));
      break;
    case ObjectKind::BoundMethod:
      recycle_bound_method_object(reinterpret_cast<BoundMethodObject*>(object));
      break;
    case ObjectKind::StaticMethod:
      delete reinterpret_cast<StaticMethodObject*>(object);
      break;
    case ObjectKind::ClassMethod:
      delete reinterpret_cast<ClassMethodObject*>(object);
      break;
    case ObjectKind::Super:
      delete reinterpret_cast<SuperObject*>(object);
      break;
    case ObjectKind::SlotDescriptor:
      delete reinterpret_cast<SlotDescriptorObject*>(object);
      break;
    default:
      break;
  }
}

bool event_subscribe(Value event, Value callable, uint64_t& cookie, std::string& error) {
  auto* object = value_as_event(event);
  if (object == nullptr) {
    error = "subscribe expected event object";
    return false;
  }
  if (callable.tag == ValueTag::Invalid || callable.tag == ValueTag::None) {
    error = "event handler is not callable";
    return false;
  }
  std::lock_guard<std::recursive_mutex> lock(object->mutex);
  cookie = object->next_cookie++;
  if (object->next_cookie == 0) {
    object->next_cookie = 1;
  }
  object->handlers.push_back(EventHandlerObject{cookie, std::move(callable)});
  auto changed = object->changed;
  if (changed && !(*changed)(object->handlers.size())) {
    error = "event subscription change handler failed";
    return false;
  }
  return true;
}

bool event_unsubscribe(Value event, uint64_t cookie, std::string& error) {
  auto* object = value_as_event(event);
  if (object == nullptr) {
    error = "unsubscribe expected event object";
    return false;
  }
  std::lock_guard<std::recursive_mutex> lock(object->mutex);
  auto it = std::remove_if(
      object->handlers.begin(),
      object->handlers.end(),
      [cookie](const EventHandlerObject& handler) { return handler.cookie == cookie; });
  if (it == object->handlers.end()) {
    return true;
  }
  object->handlers.erase(it, object->handlers.end());
  auto changed = object->changed;
  if (changed && !(*changed)(object->handlers.size())) {
    error = "event subscription change handler failed";
    return false;
  }
  return true;
}

bool event_fire(Runtime& runtime, Value event, const Value* args, uint32_t argc, Value& out, std::string& error) {
  return event_fire_kw(runtime, std::move(event), args, argc, {}, out, error);
}

bool event_fire_kw(Runtime& runtime, Value event, const Value* args, uint32_t argc,
    const std::vector<std::pair<std::string, Value>>& kwargs, Value& out, std::string& error) {
  auto* object = value_as_event(event);
  if (object == nullptr) {
    error = "fire expected event object";
    return false;
  }
  std::vector<EventHandlerObject> handlers;
  { std::lock_guard<std::recursive_mutex> lock(object->mutex); handlers = object->handlers; }
  Value last = Value::none();
  for (const auto& handler : handlers) {
    Value result;
    if (!runtime_call_callable_kw(runtime, handler.callable, args, argc, kwargs, result, error)) {
      return false;
    }
    value_assign_fast(last, result);
  }
  value_assign_fast(out, last);
  return true;
}

static bool event_subscribe_method(
    Runtime&,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "event.subscribe expects one handler";
    return false;
  }
  uint64_t cookie = 0;
  if (!event_subscribe(args[0], args[1], cookie, error)) {
    return false;
  }
  value_set_int64(out, static_cast<int64_t>(cookie));
  return true;
}

static bool event_unsubscribe_method(
    Runtime&,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2 || args[1].tag != ValueTag::Int64) {
    error = "event.unsubscribe expects one subscription cookie";
    return false;
  }
  if (!event_unsubscribe(args[0], static_cast<uint64_t>(args[1].as.i64), error)) {
    return false;
  }
  value_set_none(out);
  return true;
}

static bool event_fire_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc == 0) {
    error = "event.fire missing event object";
    return false;
  }
  return event_fire(runtime, args[0], args + 1, argc - 1, out, error);
}

std::string object_model_to_string(const Value& value) {
  if (auto* klass = value_as_class(value)) {
    return "<class '" + class_display_name(*klass) + "'>";
  }
  if (auto* instance = value_as_instance(value)) {
    if (auto* klass = value_as_class(instance->klass)) {
      if (is_exception_class_name(klass->name) || class_has_builtin_base_name(klass, "BaseException")) {
        for (const auto& attr : instance->attrs) {
          if (attr.first == "message") {
            std::string message = value_to_string(attr.second);
            if (klass->name == "BaseExceptionGroup" || klass->name == "ExceptionGroup" ||
                class_has_builtin_base_name(klass, "BaseExceptionGroup")) {
              for (const auto& group_attr : instance->attrs) {
                if (group_attr.first != "exceptions") continue;
                if (auto* exceptions = value_as_tuple(group_attr.second)) {
                  message += " (" + std::to_string(exceptions->items.size()) + " sub-exception";
                  if (exceptions->items.size() != 1) message += "s";
                  message += ")";
                }
                break;
              }
            }
            return message;
          }
        }
      }
      for (const auto& attr : instance->attrs) {
        if (attr.first == "__xlang3_string_value__" && value_as_string(attr.second) != nullptr) {
          return string_object_to_string(*value_as_string(attr.second));
        }
      }
      for (const auto& attr : instance->attrs) {
        if (attr.first == "__xlang3_tuple_value__" && value_as_tuple(attr.second) != nullptr) {
          return "<" + klass->name + " object>";
        }
      }
      if (class_has_builtin_base_name(klass, "int")) {
        for (const auto& attr : instance->attrs) {
          if ((attr.first == "__xlang3_int_value__" || attr.first == "_value_") &&
              attr.second.tag == ValueTag::Int64) {
            return std::to_string(attr.second.as.i64);
          }
        }
      }
      if (class_has_builtin_base_name(klass, "float")) {
        for (const auto& attr : instance->attrs) {
          if (attr.first == "__xlang3_float_value__" && attr.second.tag == ValueTag::Double) {
            return value_to_string(attr.second);
          }
        }
      }
      if (instance->native_data != nullptr || !instance->native_type.empty()) {
        return "<" + class_display_name(*klass) + " object>";
      }
      if (attr_truthy_marker(klass, "__xlang3_compact_repr__")) {
        return "<" + klass->name + " object>";
      }
      if (attr_truthy_marker(klass, "__xlang3_enum_finalized__") ||
          enum_class_has_base_name(*klass, "Enum")) {
        return "<" + klass->name + " object>";
      }
      std::ostringstream address;
      address << "0x" << std::hex << reinterpret_cast<uintptr_t>(instance);
      return "<" + class_display_name(*klass) + " object at " + address.str() + ">";
    }
    return "<object>";
  }
  if (value_as_bound_method(value) != nullptr) {
    return "<bound method>";
  }
  if (value_as_static_method(value) != nullptr) {
    return "<staticmethod object>";
  }
  if (value_as_class_method(value) != nullptr) {
    return "<classmethod object>";
  }
  if (value_as_super(value) != nullptr) {
    return "<super object>";
  }
  if (auto* slot = value_as_slot_descriptor(value)) {
    return "<member '" + slot->name + "' of '" + slot->owner_name + "' objects>";
  }
  if (auto* event = value_as_event(value)) {
    return "<event '" + event->name + "'>";
  }
  return "<object>";
}

static bool native_function_descriptor_get_compat(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 2 || argc > 3 || value_as_native_function(args[0]) == nullptr) {
    error = "descriptor '__get__' requires a native function";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (args[1].tag == ValueTag::None) {
    value_assign_fast(out, args[0]);
  } else {
    out = Value::bound_method(args[1], args[0]);
  }
  return true;
}

static bool bound_method_reduce(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if ((argc != 1 && argc != 2) || value_as_bound_method(args[0]) == nullptr) {
    error = "method.__reduce__ expected a bound method";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* bound = value_as_bound_method(args[0]);
  const Value* getattr_function = runtime.find_builtin("getattr");
  Value method_name;
  if (getattr_function == nullptr || !callable_name_attr(bound->function, method_name)) {
    error = "cannot reduce bound method";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::tuple({*getattr_function, Value::tuple({bound->self, std::move(method_name)})});
  return true;
}

static bool native_function_reduce(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if ((argc != 1 && argc != 2) || value_as_native_function(args[0]) == nullptr) {
    error = "builtin_function_or_method.__reduce__ expected a native function";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const auto* native = value_as_native_function(args[0]);
  const size_t separator = native->name.rfind('.');
  if (separator != std::string::npos) {
    const std::string owner_name = native->name.substr(0, separator);
    if (const Value* owner = runtime.find_builtin(owner_name);
        owner != nullptr && value_as_class(*owner) != nullptr) {
      const Value* getattr_function = runtime.find_builtin("getattr");
      if (getattr_function != nullptr) {
        out = Value::tuple({
            *getattr_function,
            Value::tuple({*owner, Value::string(native->name.substr(separator + 1))})});
        return true;
      }
    }
  }
  out = Value::string(separator == std::string::npos ? native->name : native->name.substr(separator + 1));
  return true;
}

static bool native_function_new(
    Runtime& runtime,
    const Value*,
    uint32_t,
    Value&,
    std::string& error,
    void*) {
  error = "object.__new__(X): X is not a type object (builtin_function_or_method)";
  runtime.raise_class_error("TypeError", error);
  return false;
}

void function_capture_builtins(Runtime& runtime, FunctionObject& function, const Value& globals) {
  Value builtins;
  std::string ignored;
  bool found = false;
  if (value_as_module(globals) != nullptr) {
    found = module_get_attr(globals, "__builtins__", builtins, ignored);
  } else if (mapping_is_dict(globals)) {
    found = mapping_get_string_item(globals, "__builtins__", builtins, ignored);
  }
  if (!found) {
    ignored.clear();
    Value builtins_module;
    if (mapping_get_string_item(runtime.module_registry_dict(), "builtins", builtins_module, ignored)) {
      value_assign_fast(builtins, builtins_module);
    }
  }
  if (builtins.tag != ValueTag::Invalid) {
    value_assign_fast(function.builtins, builtins);
  }
}

namespace {

bool lookup_super_attribute(
    const SuperObject& super, const std::string& name,
    Value& out, bool& class_attribute, std::string& error) {
  class_attribute = false;
  auto* klass = value_as_class(super.klass);
  if (klass == nullptr) {
    error = "super object has invalid class";
    return false;
  }
  ClassObject* lookup_klass = klass;
  if (auto* self_instance = value_as_instance(super.self)) {
    if (auto* self_klass = value_as_class(self_instance->klass)) {
      lookup_klass = self_klass;
    }
  } else if (super.self.tag == ValueTag::Object && super.self.as.obj != nullptr &&
             super.self.as.obj->kind == ObjectKind::File) {
    auto* file = reinterpret_cast<FileObject*>(super.self.as.obj);
    if (auto* self_klass = value_as_class(file->klass)) {
      lookup_klass = self_klass;
    }
  } else if (auto* self_klass = value_as_class(super.self)) {
    lookup_klass = self_klass;
    const ClassMroValues* self_mro = nullptr;
    std::string self_mro_error;
    if (class_mro_values(self_klass, self_mro, self_mro_error)) {
      const bool target_in_class_mro = std::any_of(
          self_mro->begin(), self_mro->end(),
          [klass](const Value& value) { return value_as_class(value) == klass; });
      if (!target_in_class_mro) {
        if (auto* metaclass = value_as_class(self_klass->metaclass)) {
          lookup_klass = metaclass;
        }
      }
    }
  }
  const ClassMroValues* mro = nullptr;
  if (!class_mro_values(lookup_klass, mro, error)) {
    return false;
  }
  bool start_class_in_mro = false;
  for (const auto& class_value : *mro) {
    if (value_as_class(class_value) == klass) {
      start_class_in_mro = true;
      break;
    }
  }
  if (!start_class_in_mro && lookup_klass != klass && !class_mro_values(klass, mro, error)) {
    return false;
  }
  bool use_next = false;
  Value attr;
  bool found = false;
  for (const auto& class_value : *mro) {
    auto* candidate = value_as_class(class_value);
    if (candidate == nullptr) {
      continue;
    }
    if (!use_next) {
      if (candidate == klass) {
        use_next = true;
      }
      continue;
    }
    auto it = candidate->attrs.find(name);
    if (it != candidate->attrs.end()) {
      value_assign_fast(attr, it->second);
      found = true;
      break;
    }
  }
  if (!found) {
    if (auto* instance = value_as_instance(super.self)) {
      for (const auto& instance_attr : instance->attrs) {
        if (instance_attr.first == name) {
          value_assign_fast(out, instance_attr.second);
          return true;
        }
      }
    }
    error = "super object has no attribute '" + name + "'";
    return false;
  }
  class_attribute = true;
  value_assign_fast(out, attr);
  return true;
}

} // namespace

bool object_get_super_method_for_call(
    const Value& object, const std::string& name, Value& method, Value& receiver) {
  auto* super = value_as_super(object);
  if (super == nullptr || name == "__new__" || name == "__self__" ||
      name == "__self_class__" || name == "__thisclass__" ||
      (value_as_instance(super->self) == nullptr &&
       (super->self.tag != ValueTag::Object || super->self.as.obj == nullptr ||
        super->self.as.obj->kind != ObjectKind::File))) return false;
  Value attribute;
  bool class_attribute = false;
  std::string ignored;
  if (!lookup_super_attribute(*super, name, attribute, class_attribute, ignored) ||
      !class_attribute) return false;
  auto* native = value_as_native_function(attribute);
  if (value_as_function(attribute) == nullptr &&
      (native == nullptr || !native->bind_as_descriptor)) return false;
  // Share full attribute lookup's MRO selection; never bind an instance-stored
  // callable or execute an arbitrary descriptor in this shortcut. No lookup
  // result is cached across class mutation. Saved attributes still bind normally.
  value_assign_fast(method, attribute);
  value_assign_fast(receiver, super->self);
  return true;
}

bool object_get_attr(const Value& object, const std::string& name, Value& out, std::string& error) {
  if (auto* slot = value_as_slot_descriptor(object)) {
    if (name == "__name__") {
      out = Value::string(slot->name);
      return true;
    }
    if (name == "__objclass__") {
      if (slot->owner_class.tag != ValueTag::Invalid) {
        value_assign_fast(out, slot->owner_class);
      } else {
        out = Value::string(slot->owner_name);
      }
      return true;
    }
    if (name == "__module__") {
      out = Value::string("builtins");
      return true;
    }
    if (name == "__doc__") {
      value_set_none(out);
      return true;
    }
    if (name == "__get__") {
      static const Value get_function = Value::native_function(
          0,
          "member_descriptor.__get__",
          slot_descriptor_get_method,
          const_cast<char*>("__get__"),
          nullptr,
          builtin_fast_adapter<slot_descriptor_get_method, 3>,
          false,
          slot_descriptor_no_keyword_method);
      out = Value::bound_method(
          object, get_function);
      return true;
    }
    if (name == "__set__") {
      static const Value set_function = Value::native_function(
          0,
          "member_descriptor.__set__",
          slot_descriptor_set_method,
          const_cast<char*>("__set__"),
          nullptr,
          builtin_fast_adapter<slot_descriptor_set_method, 3>,
          false,
          slot_descriptor_no_keyword_method);
      out = Value::bound_method(
          object, set_function);
      return true;
    }
    if (name == "__delete__") {
      static const Value delete_function = Value::native_function(
          0,
          "member_descriptor.__delete__",
          slot_descriptor_delete_method,
          const_cast<char*>("__delete__"),
          nullptr,
          builtin_fast_adapter<slot_descriptor_delete_method, 2>,
          false,
          slot_descriptor_no_keyword_method);
      out = Value::bound_method(
          object, delete_function);
      return true;
    }
    error = "member descriptor has no attribute '" + name + "'";
    return false;
  }

  if (auto* type_param = value_as_type_param(object)) {
    if (name == "__name__") {
      out = Value::string(type_param->name);
      return true;
    }
    if (name == "__bound__") {
      value_assign_fast(out, type_param->bound);
      return true;
    }
    if (name == "__default__") {
      value_assign_fast(out, type_param->default_value);
      return true;
    }
    error = "type parameter has no attribute '" + name + "'";
    return false;
  }

  if (auto* generic_alias = value_as_generic_alias(object)) {
    if (name == "__class__" && value_as_class(generic_alias->klass) != nullptr) {
      value_assign_fast(out, generic_alias->klass);
      return true;
    }
    if (name == "__origin__") {
      value_assign_fast(out, generic_alias->origin);
      return true;
    }
    if (name == "__args__") {
      value_assign_fast(out, generic_alias->args);
      return true;
    }
    if (name == "origin") {
      value_assign_fast(out, generic_alias->origin);
      return true;
    }
    if (name == "args") {
      auto* alias_args = value_as_tuple(generic_alias->args);
      if (alias_args != nullptr && alias_args->items.size() == 1) {
        value_assign_fast(out, alias_args->items[0]);
      } else {
        value_assign_fast(out, generic_alias->args);
      }
      return true;
    }
    if (name == "__mro_entries__") {
      out = Value::bound_method(
          object,
          Value::native_function(
              0,
              "types.GenericAlias.__mro_entries__",
              generic_alias_mro_entries_method));
      return true;
    }
    if (name == "__or__" || name == "__ror__") {
      out = Value::bound_method(
          object,
          Value::native_function(
              0,
              name == "__or__" ? "types.GenericAlias.__or__"
                                 : "types.GenericAlias.__ror__",
              name == "__or__" ? generic_alias_or_method
                                 : generic_alias_ror_method));
      return true;
    }
    if (name == "__reduce__" || name == "__reduce_ex__") {
      out = Value::bound_method(
          object,
          Value::native_function(
              0,
              name == "__reduce__" ? "types.GenericAlias.__reduce__"
                                     : "types.GenericAlias.__reduce_ex__",
              generic_alias_reduce_method));
      return true;
    }
    if (name == "__parameters__") {
      std::vector<Value> parameters;
      auto add_parameter = [&](const Value& candidate) {
        for (const auto& existing : parameters) {
          if (value_is(existing, candidate)) return;
        }
        parameters.push_back(candidate);
      };
      auto collect = [&](auto&& self, const Value& value) -> void {
        if (const auto* tuple = value_as_tuple(value)) {
          for (const auto& item : tuple->items) self(self, item);
          return;
        }
        if (const auto* alias = value_as_generic_alias(value)) {
          self(self, alias->args);
          return;
        }
        if (value_as_instance(value) != nullptr) {
          Value subst;
          std::string ignored;
          if (object_get_attr(value, "__typing_subst__", subst, ignored)) {
            add_parameter(value);
            return;
          }
          Value nested_parameters;
          if (object_get_attr(value, "__parameters__", nested_parameters,
                              ignored)) {
            if (const auto* tuple = value_as_tuple(nested_parameters)) {
              for (const auto& item : tuple->items) self(self, item);
            }
          }
        }
      };
      collect(collect, generic_alias->args);
      out = Value::tuple(std::move(parameters));
      return true;
    }
    if (name == "__unpacked__") {
      value_set_bool(out, false);
      return true;
    }
    if (name == "__name__" || name == "__qualname__" || name == "__module__" || name == "__dict__") {
      return object_get_attr(generic_alias->origin, name, out, error);
    }
    if (value_as_class(generic_alias->klass) != nullptr &&
        object_get_attr(generic_alias->klass, name, out, error)) {
      return true;
    }
    error = "GenericAlias object has no attribute '" + name + "'";
    return false;
  }

  if (auto* event = value_as_event(object)) {
    if (name == "__name__") {
      out = Value::string(event->name);
      return true;
    }
    if (name == "__doc__") {
      value_set_none(out);
      return true;
    }
    if (name == "subscribe") {
      out = Value::bound_method(object, Value::native_function(0, "event.subscribe", event_subscribe_method));
      return true;
    }
    if (name == "unsubscribe") {
      out = Value::bound_method(object, Value::native_function(0, "event.unsubscribe", event_unsubscribe_method));
      return true;
    }
    if (name == "fire" || name == "__call__") {
      out = Value::bound_method(object, Value::native_function(0, "event.fire", event_fire_method));
      return true;
    }
    error = "event has no attribute '" + name + "'";
    return false;
  }

  if (auto* complex = value_as_complex(object)) {
    if (name == "real") {
      value_set_number(out, complex->real);
      return true;
    }
    if (name == "imag") {
      value_set_number(out, complex->imag);
      return true;
    }
  }

  if (auto* view = value_as_memoryview(object)) {
    if (view->released) {
      error = "operation forbidden on released memoryview object";
      return false;
    }
    if (name == "readonly") {
      value_set_bool(out, view->readonly);
      return true;
    }
    if (name == "nbytes") {
      value_set_int64(out, static_cast<int64_t>(view->size));
      return true;
    }
    if (name == "itemsize") {
      value_set_int64(out, static_cast<int64_t>(memoryview_format_itemsize(view->format)));
      return true;
    }
    if (name == "format") {
      out = Value::string(view->format);
      return true;
    }
    if (name == "ndim") {
      value_set_int64(out, static_cast<int64_t>(view->shape.empty() ? 1 : view->shape.size()));
      return true;
    }
    if (name == "shape") {
      std::vector<Value> dimensions;
      if (view->shape.empty()) dimensions.push_back(Value::int64(static_cast<int64_t>(memoryview_item_count(*view))));
      else for (const auto dimension : view->shape) dimensions.push_back(Value::int64(dimension));
      out = Value::tuple(std::move(dimensions));
      return true;
    }
    if (name == "strides") {
      std::vector<Value> strides;
      if (view->strides.empty()) strides.push_back(Value::int64(static_cast<int64_t>(memoryview_format_itemsize(view->format))));
      else for (const auto stride : view->strides) strides.push_back(Value::int64(stride));
      out = Value::tuple(std::move(strides));
      return true;
    }
    if (name == "suboffsets") {
      value_set_none(out);
      return true;
    }
    if (name == "obj") {
      value_assign_fast(out, view->exporter.tag != ValueTag::Invalid ? view->exporter : view->owner);
      return true;
    }
    if (name == "c_contiguous" || name == "f_contiguous" || name == "contiguous") {
      value_set_bool(out, view->contiguous);
      return true;
    }
    error = "memoryview has no attribute '" + name + "'";
    return false;
  }

  if (auto* function = value_as_function(object)) {
    if (name == "__code__") {
      if (function->code_object.tag == ValueTag::Invalid && function->module != nullptr &&
          function->function_id < function->module->functions.size()) {
        function->code_object = Value::code(function->module, function->function_id);
      }
      if (function->code_object.tag == ValueTag::Invalid) value_set_none(out);
      else value_assign_fast(out, function->code_object);
      return true;
    }
    // CPython exposes the builtins mapping captured at function creation as a
    // read-only data attribute. Store it directly instead of in __dict__, so
    // ordinary defs need no per-function attribute-dict allocation.
    if (name == "__builtins__") {
      if (function->builtins.tag == ValueTag::Invalid) {
        error = "function has no builtins namespace";
        return false;
      }
      if (value_as_module(function->builtins) != nullptr) {
        value_assign_fast(out, module_namespace_dict(function->builtins));
      } else {
        value_assign_fast(out, function->builtins);
      }
      return true;
    }
    // Function defaults are data attributes: decorators can copy same-named
    // entries into __dict__, but those entries must not shadow the real storage.
    // In particular, mutating __kwdefaults__ must always reach the binder's dict.
    if (name == "__defaults__") {
      if (function->positional_defaults.empty()) {
        auto defaults = function_positional_defaults_for_introspection(*function);
        if (defaults.empty()) value_set_none(out);
        else out = Value::tuple(std::move(defaults));
      } else {
        out = Value::tuple(function->positional_defaults);
      }
      return true;
    }
    if (name == "__kwdefaults__") {
      if (function->kwdefaults_dict.tag != ValueTag::Invalid) {
        value_assign_fast(out, function->kwdefaults_dict);
        return true;
      }
      if (function->kwdefaults.empty()) {
        value_set_none(out);
      } else {
        std::vector<std::pair<Value, Value>> entries;
        entries.reserve(function->kwdefaults.size());
        for (const auto& entry : function->kwdefaults) {
          entries.push_back({Value::string(entry.first), entry.second});
        }
        function->kwdefaults_dict = Value::dict(std::move(entries));
        function_clear_indexed_keyword_defaults(*function);
        value_assign_fast(out, function->kwdefaults_dict);
      }
      return true;
    }
    if (function->attrs_dict.tag != ValueTag::Invalid) {
      std::string ignored;
      if (mapping_get_item(function->attrs_dict, Value::string(name), out, ignored)) {
        if (out.tag == ValueTag::Invalid) {
          error = "function has no attribute '" + name + "'";
          return false;
        }
        return true;
      }
    }
    if (name == "__name__") {
      if (function->module != nullptr && function->function_id < function->module->functions.size()) {
        out = Value::string(function->module->functions[function->function_id].name);
      } else {
        out = Value::string("<function>");
      }
      return true;
    }
    if (name == "__qualname__") {
      if (!function->qualname.empty()) {
        out = Value::string(function->qualname);
      } else if (function->module != nullptr && function->function_id < function->module->functions.size()) {
        const auto& fn = function->module->functions[function->function_id];
        out = Value::string(fn.qualname.empty() ? fn.name : fn.qualname);
      } else {
        out = Value::string("<function>");
      }
      return true;
    }
    if (name == "__module__") {
      if (auto* module = value_as_module(function->globals_module)) {
        Value module_name;
        std::string ignored;
        if (module_get_attr(function->globals_module, "__name__", module_name, ignored) &&
            value_as_string(module_name) != nullptr) {
          value_assign_fast(out, module_name);
        } else {
          out = Value::string(module->name);
        }
      } else {
        value_set_none(out);
      }
      return true;
    }
    if (name == "__doc__") {
      if (function->doc.tag != ValueTag::Invalid) {
        value_assign_fast(out, function->doc);
      } else if (function->module != nullptr && function->function_id < function->module->functions.size() &&
                 !function->module->functions[function->function_id].doc.empty()) {
        // The code module owns the default docstring. Delay its Value/string
        // allocation until introspection asks for __doc__.
        out = Value::string(function->module->functions[function->function_id].doc);
      } else {
        value_set_none(out);
      }
      return true;
    }
    if (name == "__type_params__") {
      if (function->attrs_dict.tag != ValueTag::Invalid) {
        std::string ignored;
        if (mapping_get_item(function->attrs_dict, Value::string(name), out, ignored))
          return true;
      }
      std::vector<Value> values;
      values.reserve(function->type_params.size());
      for (const auto& type_param : function->type_params) {
        values.push_back(Value::type_param(type_param));
      }
      out = Value::tuple(std::move(values));
      return true;
    }
    if (name == "__annotations__") {
      if (function->annotations.tag == ValueTag::Invalid) {
        Value custom_annotate;
        std::string ignored;
        if (function->attrs_dict.tag != ValueTag::Invalid &&
            mapping_get_item(function->attrs_dict, Value::string("__annotate__"), custom_annotate, ignored)) {
          value_set_none(out);
        } else {
          out = Value::dict({});
        }
      } else {
        value_assign_fast(out, function->annotations);
      }
      return true;
    }
    if (name == "__annotate__") {
      out = Value::native_function(
          0,
          "function.__annotate__",
          function_annotate_method,
          new Value(object),
          function_annotate_cleanup);
      return true;
    }
    if (name == "__globals__") {
      if (function->globals_dict.tag != ValueTag::Invalid) {
        value_assign_fast(out, function->globals_dict);
      } else if (mapping_is_dict(function->globals_module)) {
        value_assign_fast(out, function->globals_module);
      } else {
        out = module_namespace_dict(function->globals_module);
      }
      return true;
    }
    if (name == "__get__") {
      out = Value::bound_method(object, Value::native_function(0, "function.__get__", function_descriptor_get_method));
      return true;
    }
    if (name == "__call__") {
      // A Python function's method-wrapper ultimately invokes the function
      // with the same arguments. Returning the function preserves that call
      // behavior for stdlib code that checks getattr(func, "__call__").
      value_assign_fast(out, object);
      return true;
    }
    if (name == "__closure__") {
      if (function->closure.empty()) {
        value_set_none(out);
      } else {
        out = Value::tuple(function->closure);
      }
      return true;
    }
    if (name == "__dict__") {
      if (function->attrs_dict.tag == ValueTag::Invalid) {
        function->attrs_dict = Value::dict({});
      }
      value_assign_fast(out, function->attrs_dict);
      return true;
    }
    error = "function has no attribute '" + name + "'";
    return false;
  }

  if (auto* code = value_as_code(object)) {
    if (code->module == nullptr || code->function_id >= code->module->functions.size()) {
      error = "invalid code object";
      return false;
    }
    const auto& fn = code->module->functions[code->function_id];
    if (name == "co_name") {
      out = Value::string(code->name_override.empty() ? fn.name : code->name_override);
      return true;
    }
    if (name == "co_qualname") {
      out = Value::string(
          code->qualname_override.empty()
              ? (fn.qualname.empty() ? fn.name : fn.qualname)
              : code->qualname_override);
      return true;
    }
    if (name == "co_filename") {
      out = Value::string(!code->filename_override.empty()
                              ? code->filename_override
                              : (code->module->source_file.empty() ? "<xlang3>" : code->module->source_file));
      return true;
    }
    if (name == "co_firstlineno") {
      out = Value::int64(code->first_line_override > 0 ? code->first_line_override : fn.first_line);
      return true;
    }
    if (name == "co_argcount") {
      uint32_t count = 0;
      if (!fn.signature.empty()) {
        for (const auto& param : fn.signature) {
          if (param.kind == ir::ParamKind::PosOnly || param.kind == ir::ParamKind::PosOrKeyword) {
            ++count;
          }
        }
      } else {
        count = static_cast<uint32_t>(fn.params.size());
      }
      out = Value::int64(count);
      return true;
    }
    if (name == "co_posonlyargcount") {
      uint32_t count = 0;
      for (const auto& param : fn.signature) {
        if (param.kind == ir::ParamKind::PosOnly) {
          ++count;
        }
      }
      out = Value::int64(count);
      return true;
    }
    if (name == "co_kwonlyargcount") {
      uint32_t count = 0;
      for (const auto& param : fn.signature) {
        if (param.kind == ir::ParamKind::KeywordOnly) {
          ++count;
        }
      }
      out = Value::int64(count);
      return true;
    }
    if (name == "co_nlocals") {
      out = Value::int64(static_cast<int64_t>(fn.locals.size()));
      return true;
    }
    if (name == "co_stacksize") {
      out = Value::int64(static_cast<int64_t>(fn.register_count));
      return true;
    }
    if (name == "co_flags") {
      if (code->flags_override >= 0) {
        out = Value::int64(code->flags_override);
        return true;
      }
      int64_t flags = 0x01 | 0x02;
      for (const auto& param : fn.signature) {
        if (param.kind == ir::ParamKind::VarArgs) {
          flags |= 0x04;
        } else if (param.kind == ir::ParamKind::KwArgs) {
          flags |= 0x08;
        }
      }
      if (fn.is_generator && !fn.is_coroutine && !fn.is_async) {
        flags |= 0x20;
      }
      if (fn.is_coroutine) {
        flags |= 0x80;
      }
      if (fn.is_async && fn.is_generator && !fn.is_coroutine) {
        flags |= 0x200;
      }
      out = Value::int64(flags);
      return true;
    }
    if (name == "co_varnames") {
      std::vector<Value> values;
      values.reserve(fn.locals.size());
      std::unordered_set<std::string> parameter_names;
      auto append_parameters = [&](ir::ParamKind kind) {
        for (const auto& param : fn.signature) {
          if (param.kind == kind) {
            values.push_back(Value::string(param.name));
            parameter_names.insert(param.name);
          }
        }
      };
      if (!fn.signature.empty()) {
        append_parameters(ir::ParamKind::PosOnly);
        append_parameters(ir::ParamKind::PosOrKeyword);
        append_parameters(ir::ParamKind::KeywordOnly);
        append_parameters(ir::ParamKind::VarArgs);
        append_parameters(ir::ParamKind::KwArgs);
      }
      for (const auto& local : fn.locals) {
        if (parameter_names.find(local) == parameter_names.end()) {
          values.push_back(Value::string(local));
        }
      }
      out = Value::tuple(std::move(values));
      return true;
    }
    if (name == "co_freevars") {
      std::vector<Value> values;
      values.reserve(fn.free_vars.size());
      for (const auto& item : fn.free_vars) {
        values.push_back(Value::string(item));
      }
      out = Value::tuple(std::move(values));
      return true;
    }
    if (name == "co_cellvars") {
      std::vector<Value> values;
      values.reserve(fn.cell_slots.size());
      for (const auto slot : fn.cell_slots) {
        if (slot < fn.locals.size()) {
          values.push_back(Value::string(fn.locals[slot]));
        }
      }
      out = Value::tuple(std::move(values));
      return true;
    }
    if (name == "co_names") {
      const auto names = code_object_names(*code->module, fn);
      std::vector<Value> values;
      values.reserve(names.size());
      for (const auto& item : names) {
        values.push_back(Value::string(item));
      }
      out = Value::tuple(std::move(values));
      return true;
    }
    if (name == "co_consts") {
      std::vector<Value> values;
      values.reserve(fn.constants.size());
      for (const auto& constant : fn.constants) {
        // Invalid is an internal register/cell sentinel, not a Python
        // constant.  Exposing it makes iteration assign an unbound value.
        const bool public_constant = constant.tag != ValueTag::Object ||
            value_as_string(constant) != nullptr || value_as_bytes(constant) != nullptr ||
            value_as_bigint(constant) != nullptr || value_as_complex(constant) != nullptr ||
            value_as_tuple(constant) != nullptr || value_as_set(constant) != nullptr ||
            value_as_slice(constant) != nullptr || value_as_code(constant) != nullptr;
        if (constant.tag != ValueTag::Invalid && public_constant) {
          values.push_back(constant);
        }
      }
      std::unordered_set<uint32_t> nested_ids;
      for (const auto& instruction : fn.code) {
        if (instruction.op == ir::Op::MakeFunction &&
            instruction.b < code->module->functions.size() &&
            nested_ids.insert(instruction.b).second) {
          values.push_back(Value::code(code->module, instruction.b));
        }
      }
      out = Value::tuple(std::move(values));
      return true;
    }
    if (name == "co_code") {
      out = Value::bytes(code_object_compat_bytecode(*code->module, fn));
      return true;
    }
    if (name == "co_linetable" || name == "co_lnotab" || name == "co_exceptiontable") {
      out = Value::bytes({});
      return true;
    }
    if (name == "co_lines") {
      out = Value::bound_method(object, Value::native_function(
          0, "code.co_lines", code_lines_method, nullptr, nullptr,
          builtin_method_fast_adapter<code_lines_method, 1>));
      return true;
    }
    if (name == "co_positions") {
      out = Value::bound_method(object, Value::native_function(0, "code.co_positions", code_positions_method));
      return true;
    }
    if (name == "co_branches") {
      out = Value::bound_method(object, Value::native_function(0, "code.co_branches", code_branches_method));
      return true;
    }
    if (name == "_varname_from_oparg") {
      out = Value::bound_method(
          object,
          Value::native_function(0, "code._varname_from_oparg", code_varname_from_oparg_method));
      return true;
    }
    if (name == "replace") {
      out = Value::bound_method(
          object,
          Value::native_function(0, "code.replace", code_replace_method, nullptr, nullptr, nullptr, false,
                                 code_replace_method_kw));
      return true;
    }
    error = "code has no attribute '" + name + "'";
    return false;
  }

  if (auto* frame = value_as_frame(object)) {
    if (name == "f_code") {
      if (frame->module == nullptr) {
        value_set_none(out);
      } else {
        // A frame retains its original IR across function.__code__ writes and
        // suspension. Cache only its existing materialization; do not consult
        // the mutated function or introduce a Runtime-wide owning code cache.
        if (frame->code_object.tag == ValueTag::Invalid) {
          frame->code_object = Value::code(frame->module, frame->function_id);
        }
        value_assign_fast(out, frame->code_object);
      }
      return true;
    }
    if (name == "f_globals") {
      out = module_namespace_dict(frame->globals_module);
      return true;
    }
    if (name == "f_builtins") {
      if (frame->builtins.tag == ValueTag::Invalid) {
        out = Value::dict({});
      } else {
        value_assign_fast(out, frame->builtins);
      }
      return true;
    }
    if (name == "f_back") {
      if (frame->back.tag == ValueTag::Invalid) {
        value_set_none(out);
      } else {
        value_assign_fast(out, frame->back);
      }
      return true;
    }
    if (name == "f_lineno") {
      out = Value::int64(frame_source_line(*frame));
      return true;
    }
    if (name == "f_lasti") {
      out = Value::int64(static_cast<int64_t>(frame->instruction_index + 1) * 2);
      return true;
    }
    if (name == "f_locals") {
      frame_materialize_locals(*frame);
      if (frame->locals.tag == ValueTag::Invalid) {
        out = Value::dict({});
      } else {
        value_assign_fast(out, frame->locals);
      }
      return true;
    }
    if (name == "f_generator") {
      if (frame->generator_ref.tag == ValueTag::Invalid ||
          !weakref_get_target(frame->generator_ref, out))
        value_set_none(out);
      return true;
    }
    if (name == "f_trace") {
      if (frame->trace.tag == ValueTag::Invalid) {
        value_set_none(out);
      } else {
        value_assign_fast(out, frame->trace);
      }
      return true;
    }
    if (name == "f_trace_lines") {
      value_set_bool(out, frame->trace_lines);
      return true;
    }
    if (name == "f_trace_opcodes") {
      value_set_bool(out, frame->trace_opcodes);
      return true;
    }
    if (name == "clear") {
      out = Value::bound_method(
          object,
          Value::native_function(0, "frame.clear", frame_clear_method));
      return true;
    }
    error = "frame has no attribute '" + name + "'";
    return false;
  }

  if (auto* traceback = value_as_traceback(object)) {
    if (name == "tb_frame") {
      value_assign_fast(out, traceback->frame);
      return true;
    }
    if (name == "tb_next") {
      value_assign_fast(out, traceback->next);
      return true;
    }
    if (name == "tb_lineno") {
      out = Value::int64(traceback->line);
      return true;
    }
    if (name == "tb_lasti") {
      if (traceback->lasti != -2) {
        out = Value::int64(traceback->lasti);
      } else if (auto* frame = value_as_frame(traceback->frame)) {
        out = Value::int64(static_cast<int64_t>(frame->instruction_index + 1) * 2);
      } else {
        out = Value::int64(-1);
      }
      return true;
    }
    error = "traceback has no attribute '" + name + "'";
    return false;
  }

  if (auto* cell = value_as_cell(object)) {
    if (name == "cell_contents") {
      if (cell->value.tag == ValueTag::Invalid) {
        error = "Cell is empty";
        return false;
      }
      value_assign_fast(out, cell->value);
      return true;
    }
    error = "cell has no attribute '" + name + "'";
    return false;
  }

  if (auto* native = value_as_native_function(object)) {
    if (native->attrs_dict != nullptr && native->attrs_dict->tag != ValueTag::Invalid) {
      std::string ignored;
      if (mapping_get_item(*native->attrs_dict, Value::string(name), out, ignored)) {
        return true;
      }
    }
    if (name == "__name__") {
      const size_t separator = native->name.rfind('.');
      out = Value::string(separator == std::string::npos
          ? native->name
          : native->name.substr(separator + 1));
      return true;
    }
    if (name == "__get__" && native->bind_as_descriptor) {
      Value get = Value::native_function(
          0,
          "method_descriptor.__get__",
          native_function_descriptor_get_compat,
          nullptr,
          nullptr,
          nullptr,
          false,
          nullptr,
          false);
      out = Value::bound_method(object, std::move(get));
      return true;
    }
    if (name == "__call__") {
      value_assign_fast(out, object);
      return true;
    }
    if (name == "__reduce__" || name == "__reduce_ex__") {
      out = Value::bound_method(
          object,
          Value::native_function(0, "builtin_function_or_method." + name, native_function_reduce));
      return true;
    }
    if (name == "__new__") {
      out = Value::native_function(0, "builtin_function_or_method.__new__", native_function_new);
      return true;
    }
    if (name == "__self__" && native->name.size() >= 8 &&
        native->name.compare(native->name.size() - 8, 8, ".__new__") == 0) {
      value_set_none(out);
      return true;
    }
    if (name == "__module__") {
      const size_t separator = native->name.find('.');
      std::string module_name = separator == std::string::npos
          ? "builtins" : native->name.substr(0, separator);
      static constexpr std::string_view builtin_owners[] = {
          "object", "type", "bool", "int", "float", "complex", "str", "bytes",
          "bytearray", "memoryview", "tuple", "list", "dict", "set", "frozenset",
          "range", "property", "classmethod", "staticmethod", "super"};
      for (const auto owner : builtin_owners) {
        if (module_name == owner) {
          module_name = "builtins";
          break;
        }
      }
      out = Value::string(std::move(module_name));
      return true;
    }
    if (name == "__qualname__") {
      out = Value::string(native->name);
      return true;
    }
    if (name == "__doc__") {
      value_set_none(out);
      return true;
    }
    if (name == "__annotations__") {
      out = Value::dict({});
      return true;
    }
    if (name == "__defaults__" || name == "__kwdefaults__" || name == "__closure__" ||
        name == "__text_signature__") {
      value_set_none(out);
      return true;
    }
    if (name == "__dict__") {
      if (native->attrs_dict == nullptr) {
        native->attrs_dict = new Value(Value::dict({}));
      }
      value_assign_fast(out, *native->attrs_dict);
      return true;
    }
    error = "'builtin_function_or_method' object has no attribute '" + name + "'";
    return false;
  }

  if (auto* bound = value_as_bound_method(object)) {
    if (name == "__self__") {
      value_assign_fast(out, bound->self);
      return true;
    }
    if (name == "__func__") {
      value_assign_fast(out, bound->function);
      return true;
    }
    if (name == "__call__") {
      value_assign_fast(out, object);
      return true;
    }
    if (name == "__reduce__" || name == "__reduce_ex__") {
      out = Value::bound_method(
          object,
          Value::native_function(0, "method." + name, bound_method_reduce));
      return true;
    }
    if (name == "__name__") {
      return callable_name_attr(bound->function, out);
    }
    if (name == "__qualname__") {
      return callable_qualname_attr(bound->function, out);
    }
    if (name == "__module__" && value_as_native_function(bound->function) != nullptr) {
      value_set_none(out);
      return true;
    }
    if (name == "__module__" || name == "__doc__" || name == "__annotations__" || name == "__text_signature__") {
      return callable_metadata_attr(bound->function, name, out);
    }
    std::string function_error;
    if (object_get_attr(bound->function, name, out, function_error)) {
      return true;
    }
    error = "method has no attribute '" + name + "'";
    return false;
  }

  if (auto* method = value_as_static_method(object)) {
    if (method->attrs_dict.tag != ValueTag::Invalid) {
      std::string ignored;
      if (mapping_get_item(method->attrs_dict, Value::string(name), out, ignored)) {
        return true;
      }
    }
    if (name == "__func__") {
      value_assign_fast(out, method->function);
      return true;
    }
    if (name == "__wrapped__") {
      value_assign_fast(out, method->function);
      return true;
    }
    if (name == "__isabstractmethod__") {
      Value marker;
      std::string ignored;
      if (object_get_attr(method->function, name, marker, ignored)) {
        value_assign_fast(out, marker);
        return true;
      }
      out = Value::boolean(false);
      return true;
    }
    if (name == "__get__") {
      out = Value::bound_method(
          object,
          Value::native_function(0, "staticmethod.__get__", staticmethod_descriptor_get_method));
      return true;
    }
    if (name == "__name__") {
      return callable_name_attr(method->function, out);
    }
    if (name == "__qualname__") {
      return callable_qualname_attr(method->function, out);
    }
    if (name == "__module__" || name == "__doc__" || name == "__annotations__") {
      return callable_metadata_attr(method->function, name, out);
    }
    if (name == "__dict__") {
      if (method->attrs_dict.tag == ValueTag::Invalid) {
        method->attrs_dict = Value::dict({});
      }
      value_assign_fast(out, method->attrs_dict);
      return true;
    }
    error = "staticmethod has no attribute '" + name + "'";
    return false;
  }

  if (auto* method = value_as_class_method(object)) {
    if (method->attrs_dict.tag != ValueTag::Invalid) {
      std::string ignored;
      if (mapping_get_item(method->attrs_dict, Value::string(name), out, ignored)) {
        return true;
      }
    }
    if (name == "__func__") {
      value_assign_fast(out, method->function);
      return true;
    }
    if (name == "__wrapped__") {
      value_assign_fast(out, method->function);
      return true;
    }
    if (name == "__isabstractmethod__") {
      Value marker;
      std::string ignored;
      if (object_get_attr(method->function, name, marker, ignored)) {
        value_assign_fast(out, marker);
        return true;
      }
      out = Value::boolean(false);
      return true;
    }
    if (name == "__get__") {
      out = Value::bound_method(
          object,
          Value::native_function(0, "classmethod.__get__", classmethod_descriptor_get_method));
      return true;
    }
    if (name == "__name__") {
      return callable_name_attr(method->function, out);
    }
    if (name == "__qualname__") {
      return callable_qualname_attr(method->function, out);
    }
    if (name == "__module__" || name == "__doc__" || name == "__annotations__") {
      return callable_metadata_attr(method->function, name, out);
    }
    if (name == "__dict__") {
      if (method->attrs_dict.tag == ValueTag::Invalid) {
        method->attrs_dict = Value::dict({});
      }
      value_assign_fast(out, method->attrs_dict);
      return true;
    }
    error = "classmethod has no attribute '" + name + "'";
    return false;
  }

  if (auto* super = value_as_super(object)) {
    if (name == "__self__") {
      value_assign_fast(out, super->self);
      return true;
    }
    if (name == "__self_class__") {
      if (auto* instance = value_as_instance(super->self)) {
        value_assign_fast(out, instance->klass);
      } else if (value_as_class(super->self) != nullptr) {
        value_assign_fast(out, super->self);
      } else {
        value_set_none(out);
      }
      return true;
    }
    if (name == "__thisclass__") {
      value_assign_fast(out, super->klass);
      return true;
    }
    Value attr;
    bool class_attribute = false;
    if (!lookup_super_attribute(*super, name, attr, class_attribute, error)) return false;
    if (!class_attribute) {
      value_assign_fast(out, attr);
      return true;
    }
    Value descriptor_owner;
    if (auto* self_instance = value_as_instance(super->self)) {
      value_assign_fast(descriptor_owner, self_instance->klass);
    } else if (value_as_class(super->self) != nullptr) {
      value_assign_fast(descriptor_owner, super->self);
    } else {
      value_assign_fast(descriptor_owner, super->klass);
    }
    if (auto* method = value_as_static_method(attr)) {
      value_assign_fast(out, method->function);
    } else if (auto* method = value_as_class_method(attr)) {
      Value function;
      value_assign_fast(function, method->function);
      out = Value::bound_method(descriptor_owner, std::move(function));
    } else if (Value function; descriptor_instance_payload(attr, "staticmethod", function)) {
      value_assign_fast(out, function);
    } else if (Value function; descriptor_instance_payload(attr, "classmethod", function)) {
      out = Value::bound_method(descriptor_owner, std::move(function));
    } else if (value_as_function(attr) != nullptr ||
               (value_as_native_function(attr) != nullptr && value_as_native_function(attr)->bind_as_descriptor)) {
      if (name == "__new__") {
        value_assign_fast(out, attr);
      } else {
        out = Value::bound_method(super->self, attr);
      }
    } else {
      value_assign_fast(out, attr);
    }
    return true;
  }

  if (auto* klass = value_as_class(object)) {
    if (name == "__class__") {
      if (klass->metaclass.tag == ValueTag::Invalid) {
        error = "class has no metaclass";
        return false;
      }
      value_assign_fast(out, klass->metaclass);
      return true;
    }
    if (name == "__name__") {
      out = Value::string(klass->name);
      return true;
    }
    if (name == "__base__") {
      if (klass->base.tag == ValueTag::Invalid) {
        value_set_none(out);
      } else {
        value_assign_fast(out, klass->base);
      }
      return true;
    }
    if (name == "__bases__") {
      out = Value::tuple(klass->bases);
      return true;
    }
    if (name == "__mro__") {
      if (klass->public_mro_cache.tag != ValueTag::Invalid) {
        value_assign_fast(out, klass->public_mro_cache);
        return true;
      }
      const ClassMroValues* mro = nullptr;
      if (!class_mro_values(klass, mro, error)) {
        return false;
      }
      out = Value::tuple(mro->to_vector());
      value_assign_fast(klass->public_mro_cache, out);
      auto* public_tuple = value_as_tuple(klass->public_mro_cache);
      klass->mro_values_view.bind(&public_tuple->items);
      // The published tuple now owns the canonical MRO references. Release
      // the duplicate lookup vector only after replacing its storage view.
      std::vector<Value> retired_mro = std::move(klass->mro_cache);
      klass->mro_cache_version = 0;
      return true;
    }
    if (name == "__flags__") {
      constexpr int64_t kTypeFlagHeapType = 1LL << 9;
      constexpr int64_t kTypeFlagIsAbstract = 1LL << 20;
      int64_t flags = 0;
      const auto module_attr = klass->attrs.find("__module__");
      if (module_attr != klass->attrs.end()) {
        if (auto* module_name = value_as_string(module_attr->second);
            module_name != nullptr && string_object_view(*module_name) != "builtins") {
          flags |= kTypeFlagHeapType;
        }
      }
      const auto abstracts = klass->attrs.find("__abstractmethods__");
      const auto* abstract_set = abstracts == klass->attrs.end() ? nullptr : value_as_set(abstracts->second);
      if (abstract_set != nullptr && !abstract_set->items.empty()) flags |= kTypeFlagIsAbstract;
      out = Value::int64(flags);
      return true;
    }
    if (name == "__dictoffset__") {
      value_set_int64(out, klass->allow_instance_dict ? 1 : 0);
      return true;
    }
    if (name == "__weakrefoffset__") {
      value_set_int64(out, klass->allow_weakref ? 1 : 0);
      return true;
    }
    if (name == "__dict__") {
      out = mapping_proxy(object);
      return true;
    }
    if (name == "__weakref__") {
      // A class-body value takes precedence over the implicit weakref
      // descriptor. dataclasses.field(init=False) uses this to declare its
      // generated weakref slot, so hiding the value makes it look like a
      // defaulted constructor argument during dataclass processing.
      const auto explicit_weakref = klass->attrs.find(name);
      if (explicit_weakref != klass->attrs.end()) {
        value_assign_fast(out, explicit_weakref->second);
        return true;
      }
    }
    if (name == "__weakref__" && klass->allow_weakref) {
      out = slot_descriptor(klass->name, "__weakref__", UINT32_MAX);
      slot_descriptor_set_owner_class(out, object);
      return true;
    }
    if (name == "__annotations__") {
      auto it = klass->attrs.find("__annotations__");
      if (it != klass->attrs.end()) {
        value_assign_fast(out, it->second);
      } else {
        out = Value::dict({});
        klass->attrs["__annotations__"] = out;
      }
      return true;
    }
    if (name == "__annotate__") {
      auto it = klass->attrs.find("__annotate__");
      if (it == klass->attrs.end()) {
        // Python 3.14 exposes __annotate__ as None on heap types even when
        // the class namespace did not define an annotation function. TypedDict
        // composition relies on that inherited type-level contract.
        value_set_none(out);
      } else {
        value_assign_fast(out, it->second);
      }
      return true;
    }
    if (name == "__doc__") {
      auto it = klass->attrs.find("__doc__");
      if (it == klass->attrs.end()) {
        value_set_none(out);
      } else {
        value_assign_fast(out, it->second);
      }
      return true;
    }
    if (name == "__text_signature__") {
      auto text_signature = klass->attrs.find(name);
      if (klass->globals_module.tag == ValueTag::Invalid && text_signature != klass->attrs.end()) {
        value_assign_fast(out, text_signature->second);
        return true;
      }
      auto doc = klass->attrs.find("__doc__");
      auto* doc_string = doc == klass->attrs.end() ? nullptr : value_as_string(doc->second);
      if (doc_string != nullptr) {
        const std::string text = string_object_to_string(*doc_string);
        const size_t line_end = text.find('\n');
        const std::string_view first_line(text.data(), line_end == std::string::npos ? text.size() : line_end);
        const std::string prefix = klass->name + "(";
        const bool clinic_marker = line_end != std::string::npos &&
            text.substr(line_end, 5) == "\n--\n\n";
        if (clinic_marker && first_line.rfind(prefix, 0) == 0 && first_line.back() == ')') {
          out = Value::string(std::string(first_line.substr(klass->name.size())));
          return true;
        }
      }
      value_set_none(out);
      return true;
    }
    if (!class_lookup_attr(klass, name, out, error)) {
      if (name == "__members__" && class_lookup_attr(klass, "_member_map_", out, error)) {
        return true;
      }
      auto* metaclass = value_as_class(klass->metaclass);
      if (metaclass != nullptr) {
        Value meta_attr;
        std::string meta_error;
        if (class_lookup_attr(metaclass, name, meta_attr, meta_error)) {
          return bind_metaclass_attr_for_class_access(object, std::move(meta_attr), out);
        }
      }
      error = "type object '" + klass->name + "' has no attribute '" + name + "'";
      return false;
    }
    if (auto* method = value_as_static_method(out)) {
      Value function;
      value_assign_fast(function, method->function);
      out = std::move(function);
      return true;
    }
    if (auto* method = value_as_class_method(out)) {
      Value function;
      value_assign_fast(function, method->function);
      out = Value::bound_method(object, std::move(function));
      return true;
    }
    if (Value function; descriptor_instance_payload(out, "staticmethod", function)) {
      value_assign_fast(out, function);
      return true;
    }
    if (Value function; descriptor_instance_payload(out, "classmethod", function)) {
      out = Value::bound_method(object, std::move(function));
      return true;
    }
    return true;
  }

  if (auto* instance = value_as_instance(object)) {
    if (name == "__class__") {
      value_assign_fast(out, instance->klass);
      return true;
    }
    auto* klass = value_as_class(instance->klass);
    if (klass == nullptr) {
      error = "instance has invalid class";
      return false;
    }
    if (name == "__weakref__") {
      if (!klass->allow_weakref) {
        error = "object has no attribute '__weakref__'";
        return false;
      }
      if (!weakref_find_ref(object, out)) {
        value_set_none(out);
      }
      return true;
    }
    if (name == "__dict__") {
      if (instance->native_get_attr != nullptr && instance->native_get_attr(object, name, out, error)) {
        return true;
      }
      if (klass->restrict_instance_attrs && !klass->allow_instance_dict) {
        error = "object has no attribute '__dict__'";
        return false;
      }
      const bool created_attribute_dict = instance_attribute_storage(*instance).tag == ValueTag::Invalid;
      if (created_attribute_dict) {
        instance_attribute_storage(*instance) = Value::dict({});
      }
      auto sync_dict_attr = [&](const std::string& attr_name, const Value& attr_value) {
        std::string ignored;
        mapping_set_item(instance_attribute_storage(*instance), Value::string(attr_name), attr_value, ignored);
      };
      if (created_attribute_dict) {
        for (const auto& attr : instance->attrs) {
          if (!attr.first.empty() && attr.first[0] == '#') {
            continue;
          }
          if (attr.first.rfind("__xlang3_", 0) == 0) {
            continue;
          }
          if (exception_instance_internal_attribute(klass, attr.first)) {
            continue;
          }
          sync_dict_attr(attr.first, attr.second);
        }
      }
      value_assign_fast(out, instance_attribute_storage(*instance));
      return true;
    }
    if (instance->native_get_attr != nullptr && instance->native_get_attr(object, name, out, error)) {
      return true;
    }
    auto slot_it = klass->instance_slot_indices.find(name);
    if (slot_it != klass->instance_slot_indices.end() && slot_it->second < instance_slot_count(instance)) {
      std::string slot_owner_error;
      const bool raw_slot_allowed = class_allows_raw_instance_slot_fallback(klass, name, &slot_owner_error);
      if (!slot_owner_error.empty()) { error = std::move(slot_owner_error); return false; }
      if (raw_slot_allowed) {
        const auto& slot_value = instance_slot_at(instance, slot_it->second);
        if (slot_value.tag != ValueTag::Invalid) {
          value_assign_fast(out, slot_value);
          return true;
        }
        if (value_as_dict(instance_attribute_storage(*instance)) != nullptr &&
            mapping_get_item(instance_attribute_storage(*instance), Value::string(name), out, error)) {
          return true;
        }
      }
    }
    const bool has_attribute_dict = value_as_dict(instance_attribute_storage(*instance)) != nullptr;
    if (has_attribute_dict) {
      if (mapping_get_item(instance_attribute_storage(*instance), Value::string(name), out, error)) {
        return true;
      }
      // Runtime payloads are deliberately omitted from an instance's public
      // __dict__.  They remain in the compact attribute storage after a
      // __dict__ is created and must still be visible to native base-type
      // methods (for example methods inherited by a str subclass).
      if (name.rfind("__xlang3_", 0) == 0 ||
          exception_instance_internal_attribute(klass, name)) {
        for (const auto& attr : instance->attrs) {
          if (attr.first == name) {
            value_assign_fast(out, attr.second);
            return true;
          }
        }
      }
    } else {
      for (const auto& attr : instance->attrs) {
        if (attr.first == name) {
          value_assign_fast(out, attr.second);
          return true;
        }
      }
    }
    if (is_exception_class_name(klass->name) || class_has_builtin_base_name(klass, "BaseException")) {
      if (name == "__traceback__" || name == "__cause__" || name == "__context__") {
        value_set_none(out);
        return true;
      }
      if (name == "__suppress_context__") {
        value_set_bool(out, false);
        return true;
      }
      if (name == "args") {
        out = Value::tuple({});
        return true;
      }
    }
    if (name == "__name__") {
      Value fget;
      if (instance_subclass_field(object, "property", "fget", fget) &&
          fget.tag != ValueTag::None && fget.tag != ValueTag::Invalid) {
        std::string ignored;
        if (object_get_attr(fget, "__name__", out, ignored)) {
          return true;
        }
      }
    }
    if (name == "__text_signature__") {
      const ClassMroValues* mro = nullptr;
      if (!class_mro_values(klass, mro, error)) {
        return false;
      }
      for (size_t i = 0; i < mro->size(); ++i) {
        auto* candidate = value_as_class((*mro)[i]);
        if (candidate == nullptr) {
          continue;
        }
        auto attr = candidate->attrs.find(name);
        if (attr == candidate->attrs.end() || attr->second.tag == ValueTag::Invalid) {
          continue;
        }
        if (i + 1 == mro->size()) {
          error = "object has no attribute '__text_signature__'";
          return false;
        }
        break;
      }
    }
    // A class's qualified name is metadata on the type, not an attribute
    // inherited by its instances. Let an instance's __getattr__ handle it.
    if (name == "__qualname__") {
      error = "'" + klass->name + "' object has no attribute '__qualname__'";
      return false;
    }
    Value class_attr;
    if (!class_lookup_attr(klass, name, class_attr, error)) {
      if (name == "__doc__") {
        value_set_none(out);
        return true;
      }
      if (class_has_builtin_base_name(klass, "dict") &&
          value_as_dict(instance->mapping_storage) != nullptr &&
          dict_get_method(instance->mapping_storage, name, out)) {
        return true;
      }
      if (value_as_list(instance->sequence_storage) != nullptr && list_get_method(instance->sequence_storage, name, out)) {
        return true;
      }
      if (value_as_set(instance->sequence_storage) != nullptr && set_get_method(instance->sequence_storage, name, out)) {
        return true;
      }
      for (const auto& instance_attr : instance->attrs) {
        if (instance_attr.first == "__xlang3_string_value__" &&
            class_has_builtin_base_name(klass, "str") &&
            string_get_method(instance_attr.second, name, out))
          return true;
        if (instance_attr.first == "__xlang3_bytes_value__" &&
            (bytes_get_method(instance_attr.second, name, out) ||
             bytearray_get_method(instance_attr.second, name, out)))
          return true;
        if (instance_attr.first == "_value_" &&
            class_has_builtin_base_name(klass, "str") &&
            string_get_method(instance_attr.second, name, out))
          return true;
        if (instance_attr.first == "_value_" &&
            class_has_builtin_base_name(klass, "bytes") &&
            (bytes_get_method(instance_attr.second, name, out) ||
             bytearray_get_method(instance_attr.second, name, out)))
          return true;
      }
      error = "'" + klass->name + "' object has no attribute '" + name + "'";
      return false;
    }
    if (auto* slot = value_as_slot_descriptor(class_attr)) {
      if (!slot_descriptor_validate_receiver_owner(*slot, object, error)) return false;
      if (slot->index >= instance_slot_count(instance)) {
        for (const auto& instance_attr : instance->attrs) {
          if (instance_attr.first == slot->name) {
            value_assign_fast(out, instance_attr.second);
            return true;
          }
        }
        Value tuple_value;
        std::string tuple_error;
        if (object_get_attr(object, "__xlang3_tuple_value__", tuple_value, tuple_error)) {
          if (auto* tuple = value_as_tuple(tuple_value); tuple != nullptr && slot->index < tuple->items.size()) {
            value_assign_fast(out, tuple->items[slot->index]);
            return true;
          }
        }
        error = "descriptor does not apply to this object";
        return false;
      }
      const auto& slot_value = instance_slot_at(instance, slot->index);
      if (slot_value.tag == ValueTag::Invalid) {
        if (value_as_dict(instance_attribute_storage(*instance)) != nullptr &&
            mapping_get_item(instance_attribute_storage(*instance), Value::string(slot->name), out, error)) {
          return true;
        }
        Value tuple_value;
        std::string tuple_error;
        if (object_get_attr(object, "__xlang3_tuple_value__", tuple_value, tuple_error)) {
          if (auto* tuple = value_as_tuple(tuple_value); tuple != nullptr && slot->index < tuple->items.size()) {
            value_assign_fast(out, tuple->items[slot->index]);
            return true;
          }
        }
        error = "object has no attribute '" + slot->name + "'";
        return false;
      }
      value_assign_fast(out, slot_value);
      return true;
    }
    if (auto* method = value_as_static_method(class_attr)) {
      value_assign_fast(out, method->function);
    } else if (auto* method = value_as_class_method(class_attr)) {
      Value function;
      value_assign_fast(function, method->function);
      out = Value::bound_method(instance->klass, std::move(function));
    } else if (Value function; descriptor_instance_payload(class_attr, "staticmethod", function)) {
      value_assign_fast(out, function);
    } else if (Value function; descriptor_instance_payload(class_attr, "classmethod", function)) {
      out = Value::bound_method(instance->klass, std::move(function));
    } else if (value_as_function(class_attr) != nullptr ||
               (value_as_native_function(class_attr) != nullptr && value_as_native_function(class_attr)->bind_as_descriptor)) {
      out = Value::bound_method(object, class_attr);
    } else {
      value_assign_fast(out, class_attr);
    }
    return true;
  }

  if (name == "__doc__") {
    value_set_none(out);
    return true;
  }
  error = "object has no attributes";
  return false;
}

#if defined(_MSC_VER) && defined(_M_X64)
// Keep the new optional probe at the end of .text to limit displacement of existing code.
#pragma code_seg(push, ".text$zz")
#endif
namespace {

bool instance_attribute_is_definitely_absent(const Value& object, const std::string& name) {
  const auto* instance = value_as_instance(object);
  if (instance == nullptr || !XLANG3_VM_GLOBAL_LOCK || xlang_runtime_execution_depth() == 0) return false;
  if (instance->native_get_attr != nullptr) return false;

  // The raw lookup supplies some attributes even when no key exists.
  if (name.empty() || name == "args" || name.compare(0, 2, "__") == 0) return false;
  auto* klass = value_as_class(instance->klass);
  if (klass == nullptr || instance->has_separate_attribute_storage ||
      instance->mapping_storage.tag != ValueTag::Invalid ||
      instance->sequence_storage.tag != ValueTag::Invalid) return false;

  const uint32_t slot_count = instance_slot_count(instance);
  if (slot_count != 0) {
    const auto slot = klass->instance_slot_indices.find(name);
    if (slot != klass->instance_slot_indices.end() && slot->second < slot_count) return false;
  }
  for (const auto& attr : instance->attrs) {
    if (attr.first == name || attr.first == "_value_" ||
        attr.first == "__xlang3_string_value__" || attr.first == "__xlang3_bytes_value__") {
      return false;
    }
  }

  // Read the live class keys using the same cached MRO order as raw lookup.
  // If the cache needs repair, the full lookup owns that work and its errors.
  ClassMroValues order;
  if (const auto* published = value_as_tuple(klass->public_mro_cache)) {
    order.bind(&published->items);
  } else if (klass->mro_cache_version == klass->version && !klass->mro_cache.empty()) {
    order.bind(&klass->mro_cache);
  } else {
    return false;
  }
  if (order.size() == 0 || value_as_class(order[0]) != klass) return false;
  for (const auto& entry : order) {
    const auto* owner = value_as_class(entry);
    if (owner == nullptr) return false;
    const auto attr = owner->attrs.find(name);
    if (attr != owner->attrs.end() && attr->second.tag != ValueTag::Invalid) return false;
  }

  // Preserve the view binding the stock cached-MRO path would perform.
  klass->mro_values_view = order;
  return true;
}

} // namespace

XLANG3_NOINLINE bool object_probe_attr(
    const Value& object, const std::string& name, Value& out, std::string& error) {
  if (instance_attribute_is_definitely_absent(object, name)) return false;
  return object_get_attr(object, name, out, error);
}

#if defined(_MSC_VER) && defined(_M_X64)
#pragma code_seg(pop)
#endif

bool object_set_attr(Value& object, const std::string& name, const Value& value, std::string& error) {
  if (object.tag == ValueTag::Object && object.as.obj != nullptr &&
      object.as.obj->kind == ObjectKind::File) {
    auto* file = reinterpret_cast<FileObject*>(object.as.obj);
    if (name == "name") {
      // FileIO.name is writable metadata (including integer descriptors used
      // by tempfile). It must not change the path/descriptor used for I/O.
      value_assign_fast(file->attrs[name], value);
      return true;
    }
    auto* text = value_as_string(value);
    if (name == "mode" && text != nullptr) {
      file->mode = string_object_to_string(*text);
      return true;
    }
    if (name == "mode" || name == "closed" || name == "closefd" ||
        name == "buffer" || name == "raw" || name == "encoding" || name == "errors" ||
        name == "newlines") {
      error = "file attribute '" + name + "' is read-only";
      return false;
    }
    value_assign_fast(file->attrs[name], value);
    return true;
  }
  if (auto* cell = value_as_cell(object)) {
    if (name == "cell_contents") {
      value_assign_fast(cell->value, value);
      return true;
    }
    error = "cell attribute '" + name + "' is read-only";
    return false;
  }

  if (auto* function = value_as_function(object)) {
    if (name == "__builtins__") {
      error = "function attribute '__builtins__' is read-only";
      return false;
    }
    if (name == "__qualname__") {
      auto* string = value_as_string(value);
      if (string == nullptr) {
        error = "__qualname__ must be set to a string";
        return false;
      }
      function->qualname = string_object_to_string(*string);
      return true;
    }
    if (name == "__code__") {
      auto* code = value_as_code(value);
      if (code == nullptr || code->module == nullptr ||
          code->function_id >= code->module->functions.size()) {
        error = "__code__ must be set to a code object";
        return false;
      }
      const auto& replacement = code->module->functions[code->function_id];
      if (replacement.free_vars.size() != function->closure.size()) {
        error = "__code__ requires a matching number of free variables";
        return false;
      }
      // Defaults and globals belong to the function, not the replacement code.
      // Reindex the positional defaults against the new signature only on this
      // cold mutation path; ordinary calls keep their existing indexed binder.
      if (function->positional_defaults.empty()) {
        function->positional_defaults = function_positional_defaults_for_introspection(*function);
      }
      Value old_kwdefaults;
      if (!object_get_attr(object, "__kwdefaults__", old_kwdefaults, error)) return false;
      if (function->kwdefaults_dict.tag == ValueTag::Invalid) {
        value_assign_fast(function->kwdefaults_dict, old_kwdefaults);
      }
      // Preserve metadata that ordinary defs lazily read from their original IR.
      // Existing frames keep their own shared module owner and finish the old body.
      for (const auto* attribute : {"__name__", "__qualname__", "__doc__"}) {
        Value existing;
        if (!object_get_attr(object, attribute, existing, error) ||
            !object_set_attr(object, attribute, existing, error)) return false;
      }
      value_assign_fast(function->code_object, value);
      function->module = code->module;
      function->function_id = code->function_id;
      ++function->code_version;
      function_rebuild_indexed_defaults(*function);
      return true;
    }
    if (name == "__defaults__") {
      auto* tuple = value_as_tuple(value);
      if (value.tag != ValueTag::None && tuple == nullptr) {
        error = "__defaults__ must be set to a tuple or None";
        return false;
      }
      function->positional_defaults.clear();
      if (tuple != nullptr) {
        function->positional_defaults.reserve(tuple->items.size());
        for (const auto& item : tuple->items) {
          function->positional_defaults.push_back(item);
        }
      }
      function_rebuild_indexed_defaults(*function);
      return true;
    }
    if (name == "__kwdefaults__") {
      if (value.tag != ValueTag::None && !mapping_is_dict(value)) {
        error = "__kwdefaults__ must be set to a dict or None";
        return false;
      }
      // Keep dictionary identity and avoid copying its entries on assignment.
      // The binder reads this live dict for keyword-only defaults; stale
      // indexed keyword slots must never be used after it is made observable.
      value_assign_fast(function->kwdefaults_dict, value);
      function_clear_indexed_keyword_defaults(*function);
      return true;
    }
    if (name == "__annotations__") {
      value_assign_fast(function->annotations, value);
      return true;
    }
    if (name == "__annotate__") {
      value_set_invalid(function->annotations);
    }
    if (name == "__doc__") {
      value_assign_fast(function->doc, value);
      return true;
    }
    if (function->attrs_dict.tag == ValueTag::Invalid) {
      function->attrs_dict = Value::dict({});
    }
    return mapping_set_item(function->attrs_dict, Value::string(name), value, error);
  }
  if (auto* native = value_as_native_function(object)) {
    if (name == "__isabstractmethod__") {
      error = "native function attribute '" + name + "' is read-only";
      return false;
    }
    if (name == "__doc__" || name == "__name__" || name == "__module__") {
      if (native->attrs_dict != nullptr && native->attrs_dict->tag != ValueTag::Invalid) {
        Value existing;
        std::string ignored;
        if (mapping_get_item(*native->attrs_dict, Value::string(name), existing, ignored)) {
          return mapping_set_item(*native->attrs_dict, Value::string(name), value, error);
        }
      }
      error = "native function attribute '" + name + "' is read-only";
      return false;
    }
    if (native->attrs_dict == nullptr) {
      native->attrs_dict = new Value(Value::dict({}));
    }
    return mapping_set_item(*native->attrs_dict, Value::string(name), value, error);
  }
  if (auto* method = value_as_static_method(object)) {
    if (name == "__isabstractmethod__") {
      error = "staticmethod attribute '" + name + "' is read-only";
      return false;
    }
    if (method->attrs_dict.tag == ValueTag::Invalid) {
      method->attrs_dict = Value::dict({});
    }
    return mapping_set_item(method->attrs_dict, Value::string(name), value, error);
  }
  if (auto* method = value_as_class_method(object)) {
    if (name == "__isabstractmethod__") {
      error = "classmethod attribute '" + name + "' is read-only";
      return false;
    }
    if (method->attrs_dict.tag == ValueTag::Invalid) {
      method->attrs_dict = Value::dict({});
    }
    return mapping_set_item(method->attrs_dict, Value::string(name), value, error);
  }
  if (auto* property = value_as_property(object)) {
    if (name == "__name__") {
      value_assign_fast(property->name, value);
      property->has_name = true;
      property->name_from_getter = false;
      return true;
    }
    if (name == "__doc__") {
      value_assign_fast(property->doc, value);
      property->doc_from_getter = false;
      return true;
    }
    error = "property attribute '" + name + "' is read-only";
    return false;
  }
  if (auto* frame = value_as_frame(object)) {
    if (name == "f_lineno") {
      if (value.tag != ValueTag::Int64) {
        error = "f_lineno must be an integer";
        return false;
      }
      if (!frame->allow_line_jump) {
        error = "f_lineno can only be set in a trace function";
        return false;
      }
      if (frame->module != nullptr && frame->function_id < frame->module->functions.size()) {
        const auto& fn = frame->module->functions[frame->function_id];
        for (size_t i = 0; i < fn.source_lines.size(); ++i) {
          if (static_cast<int64_t>(fn.source_lines[i]) == value.as.i64) {
            frame->instruction_index = static_cast<uint32_t>(i);
            return true;
          }
        }
      }
      error = "line is not in current frame";
      return false;
    }
    if (name == "f_trace") {
      value_assign_fast(frame->trace, value);
      return true;
    }
    if (name == "f_trace_lines") {
      frame->trace_lines = value_truthy(value);
      return true;
    }
    if (name == "f_trace_opcodes") {
      frame->trace_opcodes = value_truthy(value);
      return true;
    }
    error = "frame attribute '" + name + "' is read-only";
    return false;
  }
  if (auto* traceback = value_as_traceback(object)) {
    if (name == "tb_next") {
      if (value.tag != ValueTag::None && value_as_traceback(value) == nullptr) {
        error = "tb_next must be a traceback or None";
        return false;
      }
      for (Value cursor = value; auto* next = value_as_traceback(cursor); cursor = next->next) {
        if (&next->header == &traceback->header) {
          error = "traceback loop detected";
          return false;
        }
      }
      value_assign_fast(traceback->next, value);
      return true;
    }
    if (name == "tb_lineno") {
      error = "traceback attribute 'tb_lineno' is read-only";
      return false;
    }
    error = "traceback attribute '" + name + "' is read-only";
    return false;
  }
  if (auto* instance = value_as_instance(object)) {
    auto* klass = value_as_class(instance->klass);
    if (name == "__class__") {
      auto* new_class = value_as_class(value);
      if (new_class == nullptr) {
        error = "__class__ must be set to a class";
        return false;
      }
      if (klass == nullptr) {
        error = "instance has invalid class";
        return false;
      }
      const bool related_classes = class_is_subclass(new_class, klass) || class_is_subclass(klass, new_class);
      auto is_heap_class = [](const ClassObject* candidate) {
        auto module_it = candidate->attrs.find("__module__");
        auto* module_name = module_it == candidate->attrs.end()
                                ? nullptr
                                : value_as_string(module_it->second);
        return module_name == nullptr || string_object_to_string(*module_name) != "builtins";
      };
      const bool compatible_layout =
          new_class->instance_slot_names == klass->instance_slot_names &&
          new_class->allow_instance_dict == klass->allow_instance_dict &&
          new_class->allow_weakref == klass->allow_weakref;
      if (!related_classes &&
          !(is_heap_class(klass) && is_heap_class(new_class) && compatible_layout)) {
        error = "__class__ assignment: object layout differs";
        return false;
      }
      const bool fixed_layout = klass->restrict_instance_attrs || new_class->restrict_instance_attrs;
      if (fixed_layout) {
        if (!compatible_layout) {
          error = "__class__ assignment: object layout differs";
          return false;
        }
      }
      value_assign_fast(instance->klass, value);
      return true;
    }
    if (name == "__dict__") {
      if (klass == nullptr || (klass->restrict_instance_attrs && !klass->allow_instance_dict)) {
        error = "object has no attribute '__dict__'";
        return false;
      }
      if (value_as_dict(value) == nullptr) {
        error = "__dict__ must be set to a dictionary";
        return false;
      }
      value_assign_fast(instance_attribute_storage(*instance), value);
      return true;
    }
    if (instance->native_set_attr != nullptr && instance->native_set_attr(object, name, value, error)) {
      return true;
    }
    if (klass != nullptr) {
      auto slot_it = klass->instance_slot_indices.find(name);
      if (slot_it != klass->instance_slot_indices.end() && slot_it->second < instance_slot_count(instance)) {
        std::string slot_owner_error;
        const bool raw_slot_allowed = class_allows_raw_instance_slot_fallback(klass, name, &slot_owner_error);
        if (!slot_owner_error.empty()) { error = std::move(slot_owner_error); return false; }
        if (raw_slot_allowed) {
          value_assign_fast(instance_slot_at(instance, slot_it->second), value);
          return true;
        }
      }
    }
    for (auto& attr : instance->attrs) {
      if (attr.first == name) {
        value_assign_fast(attr.second, value);
        if (name == "#__dict__") instance->has_separate_attribute_storage = true;
        if (value_as_dict(instance_attribute_storage(*instance)) != nullptr &&
            !exception_instance_internal_attribute(klass, name)) {
          std::string ignored;
          mapping_set_item(instance_attribute_storage(*instance), Value::string(name), value, ignored);
        }
        if (klass != nullptr && name == "__name__" && class_has_builtin_base_name_impl(klass, "property")) {
          std::string ignored;
          object_set_attr(object, "__xlang3_name_from_getter__", Value::boolean(false), ignored);
        }
        return true;
      }
    }
    if (klass != nullptr && klass->name == "object") {
      error = "object has no attribute '" + name + "'";
      return false;
    }
    if (klass != nullptr && klass->restrict_instance_attrs && !klass->allow_instance_dict) {
      error = "object has no attribute '" + name + "'";
      return false;
    }
    instance->attrs.push_back(std::make_pair(name, value));
    if (name == "#__dict__") instance->has_separate_attribute_storage = true;
    if (value_as_dict(instance_attribute_storage(*instance)) != nullptr &&
        !exception_instance_internal_attribute(klass, name)) {
      std::string ignored;
      mapping_set_item(instance_attribute_storage(*instance), Value::string(name), value, ignored);
    }
    if (klass != nullptr && name == "__name__" && class_has_builtin_base_name_impl(klass, "property")) {
      std::string ignored;
      object_set_attr(object, "__xlang3_name_from_getter__", Value::boolean(false), ignored);
    }
    return true;
  }
  if (auto* klass = value_as_class(object)) {
    auto immutable_module = klass->attrs.find("__module__");
    auto* immutable_module_name = immutable_module == klass->attrs.end()
        ? nullptr
        : value_as_string(immutable_module->second);
    if (klass->name == "socket" && immutable_module_name != nullptr &&
        string_object_to_string(*immutable_module_name) == "_socket") {
      error = "cannot set '" + name + "' attribute of immutable type '_socket.socket'";
      return false;
    }
    if (name == "__name__") {
      const auto* new_name = value_as_string(value);
      if (new_name == nullptr) {
        error = "can only assign string to " + klass->name + ".__name__";
        return false;
      }
      klass->name = string_object_to_string(*new_name);
      // Generic constructor/payload classification reads MRO class names.
      // Invalidate this class and descendants before retiring a name owner:
      // its finalizer may reenter a cached inherited constructor immediately.
      invalidate_class_lookup_caches(klass);
      klass->attrs.erase("__name__");
      auto& order = klass->definition_attr_order;
      order.erase(std::remove(order.begin(), order.end(), "__name__"), order.end());
      return true;
    }
    if (name == "__bases__") {
      auto* requested_bases = value_as_tuple(value);
      if (requested_bases == nullptr || requested_bases->items.empty()) {
        error = "can only assign a non-empty tuple to __bases__";
        return false;
      }
      for (const auto& requested_base : requested_bases->items) {
        auto* requested_class = value_as_class(requested_base);
        if (requested_class == nullptr) {
          error = "__bases__ items must be classes";
          return false;
        }
        if (requested_class == klass || class_is_subclass(requested_class, klass)) {
          error = "a __bases__ item causes an inheritance cycle";
          return false;
        }
      }

      const auto previous_bases = klass->bases;
      const Value previous_base = klass->base;
      // Validate against the prospective hierarchy, but retain the old public
      // tuple so failed C3 validation can restore its stable identity.
      Value previous_public_mro = std::move(klass->public_mro_cache);
      klass->mro_values_view.clear();
      for (const auto& previous : klass->bases) {
        class_unregister_subclass(value_as_class(previous), klass);
      }
      klass->bases = requested_bases->items;
      value_assign_fast(klass->base, klass->bases.front());
      for (const auto& requested : klass->bases) {
        class_register_subclass(value_as_class(requested), klass);
      }
      invalidate_class_lookup_caches(klass);

      const ClassMroValues* validated_mro = nullptr;
      if (!class_mro_values(klass, validated_mro, error)) {
        for (const auto& requested : klass->bases) {
          class_unregister_subclass(value_as_class(requested), klass);
        }
        klass->bases = previous_bases;
        value_assign_fast(klass->base, previous_base);
        for (const auto& previous : klass->bases) {
          class_register_subclass(value_as_class(previous), klass);
        }
        invalidate_class_lookup_caches(klass);
        klass->public_mro_cache = std::move(previous_public_mro);
        return false;
      }
      invalidate_public_mro_caches(klass);
      return true;
    }
    if (name == "__isabstractmethod__") {
      auto module_it = klass->attrs.find("__module__");
      auto* module_name = module_it != klass->attrs.end() ? value_as_string(module_it->second) : nullptr;
      if (module_name != nullptr && string_object_to_string(*module_name) == "builtins") {
        error = "cannot set '__isabstractmethod__' attribute of immutable type '" + klass->name + "'";
        return false;
      }
    }
    if (name == "__annotate__") {
      klass->attrs.erase("__annotations__");
    }
    if (name == "__module__") {
      klass->attrs.erase("__firstlineno__");
      auto& order = klass->definition_attr_order;
      order.erase(std::remove(order.begin(), order.end(), "__firstlineno__"), order.end());
    }
    if (klass->attrs.find(name) == klass->attrs.end()) {
      klass->definition_attr_order.push_back(name);
    }
    // Publish the replacement and invalidate weak method-cache targets before
    // releasing the old owner. A descriptor finalizer or function weakref
    // callback can reenter a subclass's subscript operation during decref.
    Value incoming = value;
    Value replaced = std::move(klass->attrs[name]);
    klass->attrs[name] = std::move(incoming);
    if (object_value_is_descriptor(value)) {
      klass->has_descriptors = true;
    }
    update_special_attr_flags(*klass, name);
    invalidate_class_lookup_caches(klass);
    invalidate_descriptor_client_caches(klass, name);
    return true;
  }
  error = "object does not support attribute assignment";
  return false;
}

bool object_delete_attr(Value& object, const std::string& name, std::string& error) {
  if (auto* cell = value_as_cell(object)) {
    if (name == "cell_contents") {
      value_set_invalid(cell->value);
      return true;
    }
    error = "cell has no attribute '" + name + "'";
    return false;
  }

  if (value_as_module(object) != nullptr) {
    return module_delete_attr(object, name, error);
  }

  if (auto* function = value_as_function(object)) {
    if (name == "__builtins__") {
      error = "attribute '__builtins__' of 'function' objects is not writable";
      return false;
    }
    if (name == "__code__") {
      error = "__code__ must be set to a code object";
      return false;
    }
    if (name == "__defaults__" || name == "__kwdefaults__") {
      return object_set_attr(object, name, Value::none(), error);
    }
    if (name == "__module__") {
      if (function->attrs_dict.tag == ValueTag::Invalid) {
        function->attrs_dict = Value::dict({});
      }
      return mapping_set_item(function->attrs_dict, Value::string(name), Value::invalid(), error);
    }
    if (function->attrs_dict.tag != ValueTag::Invalid &&
        mapping_delete_item(function->attrs_dict, Value::string(name), error)) {
      return true;
    }
    error = "function has no attribute '" + name + "'";
    return false;
  }
  if (auto* native = value_as_native_function(object)) {
    if (native->attrs_dict != nullptr &&
        native->attrs_dict->tag != ValueTag::Invalid &&
        mapping_delete_item(*native->attrs_dict, Value::string(name), error)) {
      return true;
    }
    error = "function has no attribute '" + name + "'";
    return false;
  }
  if (auto* method = value_as_static_method(object)) {
    if (method->attrs_dict.tag != ValueTag::Invalid &&
        mapping_delete_item(method->attrs_dict, Value::string(name), error)) {
      return true;
    }
    error = "staticmethod has no attribute '" + name + "'";
    return false;
  }
  if (auto* method = value_as_class_method(object)) {
    if (method->attrs_dict.tag != ValueTag::Invalid &&
        mapping_delete_item(method->attrs_dict, Value::string(name), error)) {
      return true;
    }
    error = "classmethod has no attribute '" + name + "'";
    return false;
  }
  if (auto* property = value_as_property(object)) {
    if (name == "__name__") {
      Value getter_name;
      std::string ignored;
      if (property->fget.tag != ValueTag::None &&
          property->fget.tag != ValueTag::Invalid &&
          object_get_attr(property->fget, "__name__", getter_name, ignored)) {
        value_assign_fast(property->name, getter_name);
        property->has_name = true;
        property->name_from_getter = true;
      } else {
        value_set_invalid(property->name);
        property->has_name = false;
        property->name_from_getter = false;
      }
      return true;
    }
    error = "property has no attribute '" + name + "'";
    return false;
  }
  if (auto* instance = value_as_instance(object)) {
    auto* klass = value_as_class(instance->klass);
    if (instance->native_delete_attr != nullptr && instance->native_delete_attr(object, name, error)) {
      return true;
    }
    if (klass != nullptr) {
      auto slot_it = klass->instance_slot_indices.find(name);
      if (slot_it != klass->instance_slot_indices.end() && slot_it->second < instance_slot_count(instance)) {
        std::string slot_owner_error;
        const bool raw_slot_allowed = class_allows_raw_instance_slot_fallback(klass, name, &slot_owner_error);
        if (!slot_owner_error.empty()) { error = std::move(slot_owner_error); return false; }
        if (raw_slot_allowed) {
          value_set_invalid(instance_slot_at(instance, slot_it->second));
          if (value_as_dict(instance_attribute_storage(*instance)) != nullptr) {
            std::string ignored;
            (void)mapping_delete_item(instance_attribute_storage(*instance), Value::string(name), ignored);
          }
          return true;
        }
      }
    }
    for (auto it = instance->attrs.begin(); it != instance->attrs.end(); ++it) {
      if (it->first == name) {
        instance->attrs.erase(it);
        if (name == "#__dict__") {
          instance->has_separate_attribute_storage = std::any_of(
              instance->attrs.begin(), instance->attrs.end(), [](const auto& attr) {
                return attr.first == "#__dict__";
              });
        }
        if (value_as_dict(instance_attribute_storage(*instance)) != nullptr) {
          std::string ignored;
          (void)mapping_delete_item(instance_attribute_storage(*instance), Value::string(name), ignored);
        }
        return true;
      }
    }
    if (value_as_dict(instance_attribute_storage(*instance)) != nullptr) {
      std::string ignored;
      if (mapping_delete_item(instance_attribute_storage(*instance),
                              Value::string(name), ignored))
        return true;
    }
    error = "object has no attribute '" + name + "'";
    return false;
  }
  if (auto* klass = value_as_class(object)) {
    auto it = klass->attrs.find(name);
    if (it == klass->attrs.end()) {
      error = "type object '" + klass->name + "' has no attribute '" + name + "'";
      return false;
    }
    // Detach first so reentrant decref observes both the new attribute set and
    // invalidated subclass caches, rather than a dead cached function pointer.
    Value removed = std::move(it->second);
    klass->attrs.erase(it);
    auto& order = klass->definition_attr_order;
    order.erase(std::remove(order.begin(), order.end(), name), order.end());
    invalidate_class_lookup_caches(klass);
    invalidate_descriptor_client_caches(klass, name);
    return true;
  }
  error = "object does not support attribute deletion";
  return false;
}

bool object_construct(Value klass, const Value* args, uint32_t argc, Value& out, std::string& error) {
  if (value_as_class(klass) == nullptr) {
    error = "object is not a class";
    return false;
  }
  if (argc != 0) {
    error = "class construction with arguments requires __init__ dispatch";
    return false;
  }
  out = Value::instance(std::move(klass));
  return true;
}

static bool class_set_base_impl(
    Value klass, Value base, std::string& error, bool construction) {
  auto* klass_obj = value_as_class(klass);
  if (klass_obj == nullptr) {
    error = "object is not a class";
    return false;
  }
  if (base.tag != ValueTag::Invalid && value_as_class(base) == nullptr) {
    error = "base object is not a class";
    return false;
  }
  auto* added_base_class = value_as_class(base);
  if (added_base_class != nullptr && attr_truthy_marker(added_base_class, "__xlang3_final_type__")) {
    error = "type '" + added_base_class->name + "' is not an acceptable base type";
    return false;
  }
  // SDK/native base mutation cannot certify the historical layout. Python
  // construction alone preserves metadata captured before descriptor dedup.
  if (!construction) klass_obj->own_instance_slot_declarations_known = false;
  // Do not let a previously exposed tuple describe the prospective hierarchy.
  // Keep its owner alive through the change; successful invalidation retires it.
  [[maybe_unused]] Value previous_public_mro = std::move(klass_obj->public_mro_cache);
  klass_obj->mro_values_view.clear();
  invalidate_class_lookup_caches(klass_obj);
  std::vector<std::string> own_slots;
  for (const auto& attr : klass_obj->attrs) {
    auto* descriptor = value_as_slot_descriptor(attr.second);
    if (descriptor != nullptr && descriptor->owner_name == klass_obj->name) {
      own_slots.push_back(descriptor->name);
    }
  }
  for (const auto& slot : own_slots) {
    klass_obj->instance_slot_names.erase(
        std::remove(
            klass_obj->instance_slot_names.begin(),
            klass_obj->instance_slot_names.end(),
            slot),
        klass_obj->instance_slot_names.end());
  }
  // Native classes are initially created with the implicit `object` base.
  // The first explicit base assignment replaces that placeholder, matching a
  // Python class declaration, instead of creating the invalid order
  // `(object, RequestedBase)`.
  if (!klass_obj->has_explicit_bases) {
    for (const auto& previous : klass_obj->bases) {
      class_unregister_subclass(value_as_class(previous), klass_obj);
    }
    klass_obj->bases.clear();
    klass_obj->base = Value::invalid();
  }
  klass_obj->has_explicit_bases = true;
  klass_obj->bases.push_back(base);
  if (auto* base_class = added_base_class) {
    if (!choose_compatible_metaclass(klass_obj->metaclass, base_class->metaclass, error)) {
      invalidate_public_mro_caches(klass_obj);
      return false;
    }
    klass_obj->has_descriptors = klass_obj->has_descriptors || class_or_bases_have_descriptors(base_class);
    inherit_special_attr_flags(*klass_obj, *base_class);
    klass_obj->allow_weakref = klass_obj->allow_weakref || base_class->allow_weakref;
    for (const auto& slot : base_class->instance_slot_names) {
      if (std::find(klass_obj->instance_slot_names.begin(), klass_obj->instance_slot_names.end(), slot) ==
          klass_obj->instance_slot_names.end()) {
        klass_obj->instance_slot_names.push_back(slot);
      }
    }
    // Some class construction paths materialize inferred member descriptors
    // before their compact slot-name metadata is finalized.  A derived class
    // must still reserve distinct storage for every inherited descriptor,
    // especially for secondary bases in a multiple-inheritance layout.
    for (const auto& attr : base_class->attrs) {
      const auto* descriptor = value_as_slot_descriptor(attr.second);
      if (descriptor == nullptr || descriptor->owner_name != base_class->name)
        continue;
      if (std::find(
              klass_obj->instance_slot_names.begin(),
              klass_obj->instance_slot_names.end(), descriptor->name) ==
          klass_obj->instance_slot_names.end()) {
        klass_obj->instance_slot_names.push_back(descriptor->name);
      }
    }
  }
  for (auto& slot : own_slots) {
    if (std::find(klass_obj->instance_slot_names.begin(), klass_obj->instance_slot_names.end(), slot) ==
        klass_obj->instance_slot_names.end()) {
      klass_obj->instance_slot_names.push_back(slot);
    }
  }
  klass_obj->instance_slot_indices.clear();
  for (size_t i = 0; i < klass_obj->instance_slot_names.size(); ++i) {
    klass_obj->instance_slot_indices[klass_obj->instance_slot_names[i]] = static_cast<uint32_t>(i);
  }
  for (const auto& slot : own_slots) {
    auto index_it = klass_obj->instance_slot_indices.find(slot);
    if (index_it == klass_obj->instance_slot_indices.end()) {
      continue;
    }
    auto attr_it = klass_obj->attrs.find(slot);
    if (attr_it == klass_obj->attrs.end() || value_as_slot_descriptor(attr_it->second) != nullptr) {
      klass_obj->attrs[slot] = slot_descriptor(klass_obj->name, slot, index_it->second);
      slot_descriptor_set_owner_class(klass_obj->attrs[slot], klass);
      klass_obj->has_descriptors = true;
    }
  }
  if (klass_obj->bases.size() == 1) {
    klass_obj->base = std::move(base);
  }
  update_abc_abstract_methods_for_class(*klass_obj);
  if (!finalize_enum_class(*klass_obj)) {
    error = "enum class finalization failed";
    invalidate_public_mro_caches(klass_obj);
    return false;
  }
  class_register_subclass(added_base_class, klass_obj);
  invalidate_class_lookup_caches(klass_obj);
  invalidate_public_mro_caches(klass_obj);
  return true;
}

bool class_set_base(Value klass, Value base, std::string& error) {
  return class_set_base_impl(std::move(klass), std::move(base), error, false);
}

bool class_set_base_for_construction(Value klass, Value base, std::string& error) {
  return class_set_base_impl(std::move(klass), std::move(base), error, true);
}

bool class_get_subclasses(const Value& klass, Value& out, std::string& error) {
  auto* class_object = value_as_class(klass);
  if (class_object == nullptr) {
    error = "__subclasses__() requires a class";
    return false;
  }
  std::vector<Value> subclasses;
  subclasses.reserve(class_object->subclasses.size());
  for (auto* subclass : class_object->subclasses) {
    if (subclass != nullptr) {
      subclasses.push_back(class_value(subclass));
    }
  }
  out = Value::list(std::move(subclasses));
  return true;
}

bool class_get_mro_values(ClassObject* klass, const ClassMroValues*& out, std::string& error) {
  return class_mro_values(klass, out, error);
}

// Preserve this call boundary: focused Release A/B favored the outlined form
// for function-call fast paths; small workloads are sensitive to code layout.
// Recheck the official workload and full Release gate before changing inlining.
XLANG3_NOINLINE bool class_is_subclass(const ClassObject* klass, const ClassObject* base) {
  // Truth tests and other runtime protocols ask this repeatedly for stable
  // classes. Reading the version-guarded Value MRO directly avoids allocating
  // a temporary pointer vector for every query. Class/base mutations
  // invalidate the same MRO cache, so dynamic inheritance remains observable.
  const ClassMroValues* mro = nullptr;
  std::string error;
  if (!class_mro_values(const_cast<ClassObject*>(klass), mro, error)) {
    return false;
  }
  for (const auto& item : *mro) {
    // The MRO builder stores validated class Values, so membership only
    // needs pointer identity, without checking each Value's tag/object kind.
    if (reinterpret_cast<const ClassObject*>(item.as.obj) == base) return true;
  }
  return false;
}

bool object_get_class_attr_for_instance(const Value& object, const std::string& name, Value& out, std::string& error) {
  auto* instance = value_as_instance(object);
  if (instance == nullptr) {
    return false;
  }
  auto* klass = value_as_class(instance->klass);
  if (klass == nullptr) {
    error = "instance has invalid class";
    return false;
  }
  return class_lookup_attr(klass, name, out, error);
}

namespace {

bool class_get_bound_attr_impl(
    Runtime& runtime,
    const Value& owner_class,
    const Value& instance,
    const std::string& name,
    Value& out,
    std::string& error,
    const NativeFunctionObject** native_identity = nullptr) {
  auto* class_object = value_as_class(owner_class);
  if (class_object == nullptr || !class_lookup_attr(class_object, name, out, error)) {
    return false;
  }
  if (auto* native = value_as_native_function(out);
      native != nullptr && native->name == "type.__call__") {
    return false;
  }
  if (auto* method = value_as_static_method(out)) {
    value_assign_fast(out, method->function);
    return true;
  }
  if (auto* method = value_as_class_method(out)) {
    Value function;
    value_assign_fast(function, method->function);
    out = Value::bound_method(owner_class, std::move(function));
    return true;
  }
  if (Value function; descriptor_instance_payload(out, "staticmethod", function)) {
    value_assign_fast(out, function);
    return true;
  }
  if (Value function; descriptor_instance_payload(out, "classmethod", function)) {
    out = Value::bound_method(owner_class, std::move(function));
    return true;
  }
  const auto* native = value_as_native_function(out);
  if (value_as_function(out) != nullptr || (native != nullptr && native->bind_as_descriptor)) {
    if (native_identity != nullptr && native != nullptr &&
        builtin_is_native_object_identity_compare(*native)) {
      *native_identity = native;
    } else {
      out = Value::bound_method(instance, out);
    }
    return true;
  }
  if (auto* property = value_as_property(out)) {
    // Native property objects expose __get__ through the builtin-method API,
    // rather than object_get_attr. Bind their real Python getter directly,
    // retaining it while callbacks can mutate the descriptor's owning class.
    Value getter;
    value_assign_fast(getter, property->fget);
    if (getter.tag == ValueTag::None || getter.tag == ValueTag::Invalid) {
      error = "unreadable attribute";
      runtime.raise_class_error("AttributeError", error);
      return false;
    }
    return runtime_call_callable(runtime, getter, &instance, 1, out, error);
  }
  if (!object_value_has_descriptor_get(out)) {
    return true;
  }
  Value get_method;
  if (!object_get_attr(out, "__get__", get_method, error)) {
    return false;
  }
  Value descriptor_args[2];
  value_assign_fast(descriptor_args[0], instance);
  value_assign_fast(descriptor_args[1], owner_class);
  Value resolved;
  if (!runtime_call_callable(runtime, get_method, descriptor_args, 2, resolved, error)) {
    return false;
  }
  out = std::move(resolved);
  return true;
}

bool object_get_special_method_impl(
    Runtime& runtime,
    const Value& object,
    const std::string& name,
    Value& out,
    std::string& error,
    const NativeFunctionObject** native_identity) {
  if (auto* module = value_as_module(object)) {
    return class_get_bound_attr(runtime, module->klass, object, name, out, error);
  }
  if (auto* klass = value_as_class(object)) {
    auto* metaclass = value_as_class(klass->metaclass);
    if (metaclass == nullptr) {
      error = "class has no metaclass";
      return false;
    }
    Value attr;
    if (!class_lookup_attr(metaclass, name, attr, error)) {
      error = "type object '" + klass->name + "' has no special method '" + name + "'";
      return false;
    }
    if (value_is(klass->metaclass, object) &&
        (value_as_function(attr) != nullptr ||
         (value_as_native_function(attr) != nullptr &&
          value_as_native_function(attr)->bind_as_descriptor))) {
      out = Value::bound_method(object, std::move(attr));
      return true;
    }
    return bind_metaclass_attr_for_class_access(object, std::move(attr), out);
  }
  if (auto* instance = value_as_instance(object)) {
    if (value_as_class(instance->klass) != nullptr) {
      if (class_get_bound_attr_impl(runtime, instance->klass, object, name, out, error, native_identity)) {
        return true;
      }
      if (instance->native_get_attr == nullptr) {
        return false;
      }
      error.clear();
      return object_get_attr(object, name, out, error);
    }
  }
  if (value_as_set(object) != nullptr && set_get_method(object, name, out)) {
    return true;
  }
  return object_get_attr(object, name, out, error);
}

} // namespace

bool class_get_bound_attr(
    Runtime& runtime,
    const Value& owner_class,
    const Value& instance,
    const std::string& name,
    Value& out,
    std::string& error) {
  return class_get_bound_attr_impl(runtime, owner_class, instance, name, out, error);
}

bool object_get_special_method(
    Runtime& runtime,
    const Value& object,
    const std::string& name,
    Value& out,
    std::string& error) {
  return object_get_special_method_impl(runtime, object, name, out, error, nullptr);
}

bool object_get_class_annotations(Runtime& runtime, const Value& object, Value& out, std::string& error) {
  auto* klass = value_as_class(object);
  if (klass == nullptr) {
    error = "type.__annotations__ getter expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto annotations = klass->attrs.find("__annotations__");
  if (annotations != klass->attrs.end() && value_as_property(annotations->second) == nullptr) {
    value_assign_fast(out, annotations->second);
    return true;
  }
  auto annotate = klass->attrs.find("__annotate__");
  if (annotate != klass->attrs.end() && annotate->second.tag != ValueTag::None &&
      annotate->second.tag != ValueTag::Invalid) {
    const Value format = Value::int64(1);
    if (!runtime_call_callable(runtime, annotate->second, &format, 1, out, error)) {
      return false;
    }
    if (value_as_dict(out) == nullptr) {
      error = "__annotate__ returned a non-dict";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  } else {
    out = Value::dict({});
  }
  value_assign_fast(klass->attrs["__annotations__"], out);
  invalidate_class_lookup_caches(klass);
  return true;
}

bool object_get_function_annotations(Runtime& runtime, const Value& object, Value& out, std::string& error) {
  auto* function = value_as_function(object);
  if (function == nullptr) {
    error = "function.__annotations__ getter expected a function";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (function->annotations.tag != ValueTag::Invalid) {
    value_assign_fast(out, function->annotations);
    return true;
  }

  Value annotate;
  std::string ignored;
  if (function->attrs_dict.tag == ValueTag::Invalid ||
      !mapping_get_item(function->attrs_dict, Value::string("__annotate__"), annotate, ignored) ||
      annotate.tag == ValueTag::None) {
    out = Value::dict({});
  } else {
    const Value format = Value::int64(1);
    if (!runtime_call_callable(runtime, annotate, &format, 1, out, error)) {
      return false;
    }
    if (value_as_dict(out) == nullptr) {
      error = "__annotate__ returned a non-dict";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  value_assign_fast(function->annotations, out);
  return true;
}

bool object_lookup_class_attr(const Value& klass, const std::string& name, Value& out, std::string& error) {
  auto* klass_obj = value_as_class(klass);
  if (klass_obj == nullptr) {
    error = "object is not a class";
    return false;
  }
  return class_lookup_attr(klass_obj, name, out, error);
}

bool object_lookup_class_attr_before_base(
    const Value& klass,
    const std::string& name,
    std::string_view stop_base,
    Value& out,
    std::string& error) {
  auto* klass_obj = value_as_class(klass);
  if (klass_obj == nullptr) {
    error = "object is not a class";
    return false;
  }
  const ClassMroValues* mro = nullptr;
  if (!class_mro_values(klass_obj, mro, error)) return false;
  for (const auto& class_value : *mro) {
    auto* candidate = value_as_class(class_value);
    if (candidate == nullptr) continue;
    if (candidate->name == stop_base) return false;
    auto it = candidate->attrs.find(name);
    if (it != candidate->attrs.end() && it->second.tag != ValueTag::Invalid) {
      value_assign_fast(out, it->second);
      return true;
    }
  }
  return false;
}

bool object_lookup_inherited_class_attr(
    const Value& klass,
    const std::string& name,
    Value& out,
    std::string& error) {
  auto* klass_obj = value_as_class(klass);
  if (klass_obj == nullptr) {
    error = "object is not a class";
    return false;
  }
  const ClassMroValues* mro = nullptr;
  if (!class_mro_values(klass_obj, mro, error)) {
    return false;
  }
  for (size_t i = 1; i < mro->size(); ++i) {
    auto* candidate = value_as_class((*mro)[i]);
    if (candidate == nullptr) {
      error = "invalid class in method resolution order";
      return false;
    }
    auto it = candidate->attrs.find(name);
    if (it != candidate->attrs.end() && it->second.tag != ValueTag::Invalid) {
      value_assign_fast(out, it->second);
      return true;
    }
  }
  return false;
}

bool object_value_has_descriptor_get(const Value& value) {
  if (value_as_slot_descriptor(value) != nullptr) {
    return true;
  }
  return descriptor_lookup_method(value, "__get__");
}

bool object_value_has_descriptor_set(const Value& value) {
  if (value_as_slot_descriptor(value) != nullptr) {
    return true;
  }
  return descriptor_lookup_method(value, "__set__");
}

bool object_value_has_descriptor_delete(const Value& value) {
  if (value_as_slot_descriptor(value) != nullptr) {
    return true;
  }
  return descriptor_lookup_method(value, "__delete__");
}

bool object_value_is_descriptor(const Value& value) {
  return object_value_has_descriptor_get(value) ||
         object_value_has_descriptor_set(value) ||
         object_value_has_descriptor_delete(value);
}

bool object_value_is_data_descriptor(const Value& value) {
  return value_as_property(value) != nullptr ||
         object_value_has_descriptor_set(value) ||
         object_value_has_descriptor_delete(value);
}

bool instance_set_native_data(
    Value instance,
    std::string native_type,
    void* native_data,
    void (*native_data_cleanup)(void*),
    std::string& error) {
  return instance_set_native_owner(std::move(instance), std::move(native_type), native_data,
      native_data, native_data_cleanup, error);
}

bool instance_set_native_owner(Value instance, std::string native_type, void* native_data,
    void* owner, void (*native_data_cleanup)(void*), std::string& error) {
  auto* instance_obj = value_as_instance(instance);
  if (instance_obj == nullptr) {
    error = "object is not an instance";
    return false;
  }
  if (instance_obj->native_data_cleanup != nullptr && instance_obj->native_data != nullptr) {
    instance_obj->native_data_cleanup(instance_obj->native_owner);
  }
  if (instance_obj->native_gc_registered) {
    native_gc_instances().erase(&instance_obj->header);
    instance_obj->native_gc_registered = false;
  }
  instance_obj->native_type = std::move(native_type);
  instance_obj->native_data = native_data;
  instance_obj->native_data_cast = nullptr;
  instance_obj->native_owner = owner;
  instance_obj->native_data_cleanup = native_data_cleanup;
  instance_obj->native_gc_references.clear();
  instance_obj->native_gc_traverse = nullptr;
  instance_obj->native_data_clear = nullptr;
  instance_obj->native_data_truthy = nullptr;
  instance_obj->native_get_attr = nullptr;
  instance_obj->native_set_attr = nullptr;
  instance_obj->native_delete_attr = nullptr;
  instance_obj->native_trace_hook = nullptr;
  return true;
}

bool instance_set_native_gc_references(Value instance, const Value* references,
    uint32_t reference_count, void (*clear)(void*), std::string& error) {
  auto* instance_obj = value_as_instance(instance);
  if (instance_obj == nullptr) {
    error = "object is not an instance";
    return false;
  }
  if (reference_count != 0 && references == nullptr) {
    error = "native GC references are null";
    return false;
  }
  // Native payloads refresh tracing edges on hot state transitions such as
  // every asyncio Task step. The mirror contains non-owning Object pointers,
  // so replacing it does not decref Values or reenter Python; keep stable
  // candidates registered and avoid an unordered_set erase/insert (and its
  // node allocation) on every transition. Reuse vector capacity as well.
  auto& objects = instance_obj->native_gc_references;
  instance_obj->native_gc_traverse = nullptr;
  objects.clear();
  objects.reserve(reference_count);
  for (uint32_t index = 0; index < reference_count; ++index) {
    if (references[index].tag == ValueTag::Object && references[index].as.obj != nullptr) {
      // These are tracing edges for references already owned by the native
      // payload. They deliberately do not increment the reference count.
      objects.push_back(references[index].as.obj);
    }
  }
  instance_obj->native_data_clear = clear;
  if (clear != nullptr && !objects.empty()) {
    if (!instance_obj->native_gc_registered) {
      native_gc_instances().insert(&instance_obj->header);
      instance_obj->native_gc_registered = true;
    }
  } else if (instance_obj->native_gc_registered) {
    native_gc_instances().erase(&instance_obj->header);
    instance_obj->native_gc_registered = false;
  }
  return true;
}

bool instance_set_native_gc_traversal(Value instance,
    NativeGCTraverse traverse, void (*clear)(void*), std::string& error) {
  auto* instance_obj = value_as_instance(instance);
  if (instance_obj == nullptr) {
    error = "object is not an instance";
    return false;
  }
  if (traverse != nullptr && clear == nullptr) {
    error = "native GC traversal requires a clear callback";
    return false;
  }
  instance_obj->native_gc_references.clear();
  instance_obj->native_gc_traverse = traverse;
  instance_obj->native_data_clear = clear;
  if (traverse != nullptr) {
    if (!instance_obj->native_gc_registered) {
      native_gc_instances().insert(&instance_obj->header);
      instance_obj->native_gc_registered = true;
    }
  } else if (instance_obj->native_gc_registered) {
    native_gc_instances().erase(&instance_obj->header);
    instance_obj->native_gc_registered = false;
  }
  return true;
}

const std::unordered_set<Object*>& native_gc_instance_registry() {
  return native_gc_instances();
}

void* instance_get_native_data(const Value& instance, const std::string& native_type) {
  auto* instance_obj = value_as_instance(instance);
  if (instance_obj == nullptr) {
    return nullptr;
  }
  if (instance_obj->native_type == native_type) return instance_obj->native_data;
  return instance_obj->native_data_cast
      ? instance_obj->native_data_cast(instance_obj->native_data, native_type.c_str()) : nullptr;
}

bool instance_set_native_truthy(Value instance, bool (*truthy)(const void*), std::string& error) {
  auto* instance_obj = value_as_instance(instance);
  if (instance_obj == nullptr) {
    error = "object is not an instance";
    return false;
  }
  instance_obj->native_data_truthy = truthy;
  return true;
}

bool instance_native_truthy(const Value& instance, bool& out) {
  auto* instance_obj = value_as_instance(instance);
  if (instance_obj == nullptr || instance_obj->native_data == nullptr || instance_obj->native_data_truthy == nullptr) {
    return false;
  }
  out = instance_obj->native_data_truthy(instance_obj->native_data);
  return true;
}

bool runtime_instance_truthy(Runtime& runtime, const Value& value, bool& out, std::string& error) {
  if (instance_native_truthy(value, out)) return true;
  if (auto* instance = value_as_instance(value)) {
    auto* klass = value_as_class(instance->klass);
    auto* int_class = runtime.find_builtin("int");
    auto* float_class = runtime.find_builtin("float");
    const bool int_subclass = klass != nullptr && int_class != nullptr &&
        value_as_class(*int_class) != nullptr && class_is_subclass(klass, value_as_class(*int_class));
    const bool float_subclass = klass != nullptr && float_class != nullptr &&
        value_as_class(*float_class) != nullptr && class_is_subclass(klass, value_as_class(*float_class));
    if (int_subclass || float_subclass) {
      Value stored;
      std::string ignored;
      if (object_get_attr(
              value,
              int_subclass ? "__xlang3_int_value__" : "__xlang3_float_value__",
              stored,
              ignored) ||
          object_get_attr(value, "_value_", stored, ignored)) {
        out = value_truthy(stored);
      } else {
        // A numeric subclass constructed without an explicit value inherits
        // int()/float()'s zero default.
        out = false;
      }
      return true;
    }
  }
  Value hook;
  std::string ignored;
  const bool has_bool = object_get_class_attr_for_instance(value, "__bool__", hook, ignored);
  if (!has_bool && !object_get_class_attr_for_instance(value, "__len__", hook, ignored)) {
    out = true;
    return true;
  }
  Value result;
  error.clear();
  // Special methods live on the class. A class attribute may itself be a
  // descriptor (for example unittest.mock's MagicProxy), so bind it before
  // invoking the method rather than trying to call the descriptor object.
  const bool descriptor = object_value_has_descriptor_get(hook);
  Value callable;
  if (descriptor) {
    auto* instance = value_as_instance(value);
    if (instance == nullptr ||
        !class_get_bound_attr(runtime, instance->klass, value,
                              has_bool ? "__bool__" : "__len__", callable, error)) {
      return false;
    }
  } else {
    value_assign_fast(callable, hook);
  }
  if (!runtime_call_callable(runtime, callable,
                             descriptor ? nullptr : &value,
                             descriptor ? 0 : 1, result, error)) return false;
  if (has_bool && result.tag == ValueTag::Bool) { out = result.as.b; return true; }
  if (!has_bool && (result.tag == ValueTag::Int64 || result.tag == ValueTag::Bool)) {
    const int64_t length = result.tag == ValueTag::Bool ? result.as.b : result.as.i64;
    if (length >= 0) { out = length != 0; return true; }
    error = "__len__() should return >= 0";
    runtime.raise_class_error("ValueError", error);
    return false;
  }
  error = has_bool ? "__bool__ should return bool" : "__len__ should return an integer";
  runtime.raise_class_error("TypeError", error);
  return false;
}

bool instance_set_native_attr_hooks(
    Value instance,
    NativeInstanceGetAttr get_attr,
    NativeInstanceSetAttr set_attr,
    NativeInstanceDeleteAttr delete_attr,
    std::string& error) {
  auto* instance_obj = value_as_instance(instance);
  if (instance_obj == nullptr) {
    error = "object is not an instance";
    return false;
  }
  instance_obj->native_get_attr = get_attr;
  instance_obj->native_set_attr = set_attr;
  instance_obj->native_delete_attr = delete_attr;
  return true;
}

} // namespace xlang3
