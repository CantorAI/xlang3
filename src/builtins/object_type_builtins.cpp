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
#include "xlang3/builtins.h"

#include "xlang3/attribute.h"
#include "xlang3/builtin_methods.h"
#include "xlang3/functional_iterators.h"
#include "xlang3/generator.h"
#include "xlang3/interpreter.h"
#include "xlang3/mapping.h"
#include "xlang3/module_object.h"
#include "xlang3/object_model.h"
#include "xlang3/sequence.h"
#include "xlang3/set_object.h"
#include "xlang3/value_hash.h"

#include <cstdint>
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <locale.h>
#ifdef __APPLE__
#include <xlocale.h>
#endif
#include <exception>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace xlang3 {

Value make_dict_fromkeys_classmethod();
bool choose_compatible_metaclass(Value& current, const Value& candidate, std::string& error);

namespace {

bool resolve_class_bases(Runtime& runtime, TupleObject* bases, std::vector<Value>& resolved_bases, std::string& error);

bool class_attrs_have(const std::vector<std::pair<std::string, Value>>& attrs, const std::string& name) {
  for (const auto& attr : attrs) {
    if (attr.first == name) {
      return true;
    }
  }
  return false;
}

bool call_set_name_callbacks(
    Runtime& runtime,
    const Value& cls,
    const std::vector<std::pair<std::string, Value>>& callbacks,
    std::string& error) {
  for (const auto& callback : callbacks) {
    Value name_arg = Value::string(callback.first);
    Value call_args[] = {cls, name_arg};
    Value ignored;
    if (!runtime_call_callable(runtime, callback.second, call_args, 2, ignored, error)) {
      if (error.empty()) {
        error = "Error calling __set_name__";
      }
      return false;
    }
  }
  return true;
}

bool call_init_subclass(
    Runtime& runtime,
    const Value& cls,
    TupleObject* bases,
    const std::vector<std::pair<std::string, Value>>& kwargs,
    std::string& error) {
  if ((bases == nullptr || bases->items.empty()) && kwargs.empty()) {
    return true;
  }
  Value hook;
  if (!object_lookup_inherited_class_attr(cls, "__init_subclass__", hook, error)) {
    error.clear();
    return true;
  }
  Value ignored;
  if (auto* method = value_as_class_method(hook)) {
    if (kwargs.empty()) {
      if (auto* native = value_as_native_function(method->function);
          native != nullptr && native->name == "object.__init_subclass__") {
        return true;
      }
    }
    Value call_args[] = {cls};
    return runtime_call_callable_kw(runtime, method->function, call_args, 1, kwargs, ignored, error);
  }
  if (auto* static_method = value_as_static_method(hook)) {
    return runtime_call_callable_kw(runtime, static_method->function, nullptr, 0, kwargs, ignored, error);
  }
  if (value_as_function(hook) != nullptr || value_as_native_function(hook) != nullptr) {
    Value call_args[] = {cls};
    return runtime_call_callable_kw(runtime, hook, call_args, 1, kwargs, ignored, error);
  }
  return runtime_call_callable_kw(runtime, hook, nullptr, 0, kwargs, ignored, error);
}

bool call_init_subclass(Runtime& runtime, const Value& cls, TupleObject* bases, std::string& error) {
  static const std::vector<std::pair<std::string, Value>> empty_kwargs;
  return call_init_subclass(runtime, cls, bases, empty_kwargs, error);
}

std::string current_module_name(Runtime& runtime) {
  Value name_value;
  std::string ignored;
  if (module_get_attr(runtime.current_globals_module(), "__name__", name_value, ignored)) {
    if (auto* name = value_as_string(name_value)) {
      return string_object_to_string(*name);
    }
  }
  return "__main__";
}

std::string builtin_value_type_name(Runtime& runtime, const Value& value) {
  Value type;
  if (runtime_type_of_value(runtime, value, type)) {
    if (auto* klass = value_as_class(type)) {
      return klass->name;
    }
  }
  return value_to_string(value);
}

bool dict_init_update_one(Runtime& runtime, Value& target, const Value& source, std::string& error) {
  if (auto* source_dict = value_as_dict(source)) {
    for (const auto& entry : source_dict->entries) {
      if (!mapping_set_item(target, entry.first, entry.second, error)) {
        return false;
      }
    }
    return true;
  }
  if (auto* source_instance = value_as_instance(source)) {
    const Value* dict_type = runtime.find_builtin("dict");
    auto* source_class = value_as_class(source_instance->klass);
    auto* dict_class = dict_type == nullptr ? nullptr : value_as_class(*dict_type);
    if (source_class != nullptr && dict_class != nullptr &&
        class_is_subclass(source_class, dict_class)) {
      auto* storage = value_as_dict(source_instance->mapping_storage);
      if (storage == nullptr) {
        error = "dict subclass has no mapping storage";
        return false;
      }
      for (const auto& entry : storage->entries) {
        if (!mapping_set_item(target, entry.first, entry.second, error)) {
          return false;
        }
      }
      return true;
    }
  }

  Value keys_method;
  std::string attr_error;
  if (attribute_get(source, "keys", keys_method, attr_error)) {
    Value keys_result;
    if (!runtime_call_callable(runtime, keys_method, nullptr, 0, keys_result, error)) {
      return false;
    }
    Value getitem_method;
    if (!attribute_get(source, "__getitem__", getitem_method, attr_error)) {
      error = "'" + builtin_value_type_name(runtime, source) + "' object is not a mapping";
      return false;
    }
    std::vector<Value> keys;
    if (!runtime_collect_iterable(runtime, keys_result, keys, error)) {
      return false;
    }
    for (const auto& key : keys) {
      Value value;
      if (!runtime_call_callable(runtime, getitem_method, &key, 1, value, error) ||
          !mapping_set_item(target, key, value, error)) {
        return false;
      }
    }
    return true;
  }

  Value iterator;
  if (!runtime_get_iter(runtime, source, iterator, error)) {
    if (error.empty() || error == "object is not iterable") {
      Value ignored_exception;
      (void)runtime.take_pending_exception(ignored_exception);
      error = "'" + builtin_value_type_name(runtime, source) + "' object is not iterable";
    }
    return false;
  }
  for (;;) {
    bool done = false;
    Value item;
    if (!sequence_iter_next(iterator, done, item, error)) {
      return false;
    }
    if (done) {
      break;
    }
    const TupleObject* tuple = value_as_tuple(item);
    const ListObject* list = value_as_list(item);
    const Value* key = nullptr;
    const Value* value = nullptr;
    if (tuple != nullptr && tuple->items.size() == 2) {
      key = &tuple->items[0];
      value = &tuple->items[1];
    } else if (list != nullptr && list->items.size() == 2) {
      key = &list->items[0];
      value = &list->items[1];
    } else {
      error = "dict update sequence element has length other than 2";
      runtime.raise_class_error("ValueError", error);
      return false;
    }
    if (!mapping_set_item(target, *key, *value, error)) {
      return false;
    }
  }
  return true;
}

bool builtin_dict_init_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1) {
    error = "descriptor '__init__' of 'dict' object needs an argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (argc > 2) {
    error = "dict expected at most 1 argument, got " + std::to_string(argc - 1);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value target;
  if (auto* dict = value_as_dict(args[0])) {
    dict->entries.clear();
    target = args[0];
  } else if (auto* instance = value_as_instance(args[0])) {
    if (auto* storage = value_as_dict(instance->mapping_storage)) {
      storage->entries.clear();
      target = instance->mapping_storage;
    }
  }
  if (target.tag == ValueTag::Invalid) {
    error = "descriptor '__init__' requires a 'dict' object but received a '" + builtin_value_type_name(runtime, args[0]) + "'";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (argc == 2 && !dict_init_update_one(runtime, target, args[1], error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  for (uint32_t i = 0; i < kwargc; ++i) {
    if (kwargs[i].name == nullptr || kwargs[i].value == nullptr) {
      continue;
    }
    if (!mapping_set_item(target, Value::string(kwargs[i].name), *kwargs[i].value, error)) {
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  value_set_none(out);
  return true;
}

bool builtin_dict_init(Runtime& runtime, const Value* args, uint32_t argc, Value& out, std::string& error, void* user_data) {
  return builtin_dict_init_kw(runtime, args, argc, nullptr, 0, out, error, user_data);
}

bool builtin_list_init(Runtime& runtime, const Value* args, uint32_t argc, Value& out, std::string& error, void*) {
  if (argc < 1 || argc > 2) {
    error = "list expected at most 1 argument, got " + std::to_string(argc > 0 ? argc - 1 : 0);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* target = value_as_mutable_list_storage(args[0]);
  if (target == nullptr) {
    error = "descriptor '__init__' requires a 'list' object but received a '" +
            builtin_value_type_name(runtime, args[0]) + "'";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  std::vector<Value> items;
  if (argc == 2 && !runtime_collect_iterable(runtime, args[1], items, error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  target->items = std::move(items);
  value_set_none(out);
  return true;
}

bool collect_type_new_slots(const Value& value, std::vector<std::string>& slots) {
  if (auto* string = value_as_string(value)) {
    const auto name = string_object_to_string(*string);
    if (name != "__dict__" && name != "__weakref__" &&
        std::find(slots.begin(), slots.end(), name) == slots.end()) {
      slots.push_back(name);
    }
    return true;
  }
  if (auto* tuple = value_as_tuple(value)) {
    for (const auto& item : tuple->items) {
      if (!collect_type_new_slots(item, slots)) {
        return false;
      }
    }
    return true;
  }
  if (auto* list = value_as_list(value)) {
    for (const auto& item : list->items) {
      if (!collect_type_new_slots(item, slots)) {
        return false;
      }
    }
    return true;
  }
  if (auto* set = value_as_set(value)) {
    for (const auto& item : set->items) {
      if (!collect_type_new_slots(item, slots)) {
        return false;
      }
    }
    return true;
  }
  if (auto* dict = value_as_dict(value)) {
    for (const auto& entry : dict->entries) {
      if (!collect_type_new_slots(entry.first, slots)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

std::string mangle_type_slot_name(std::string_view class_name, const std::string& slot_name) {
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

DictObject* type_new_namespace_dict(const Value& value) {
  if (auto* dict = value_as_dict(value)) {
    return dict;
  }
  if (auto* instance = value_as_instance(value)) {
    return value_as_dict(instance->mapping_storage);
  }
  return nullptr;
}

bool apply_optimized_instance_slots(
    Runtime& runtime,
    Value& class_value,
    const std::vector<std::string>& slots,
    std::string& error) {
  auto* klass = value_as_class(class_value);
  if (klass == nullptr) {
    return true;
  }
  auto incompatible_layout = [&]() {
    std::string message = "metaclass produced an incompatible instance layout for '" + klass->name +
        "' (expected:";
    for (const auto& slot : slots) message += " " + slot;
    message += "; actual:";
    for (const auto& slot : klass->instance_slot_names) message += " " + slot;
    message += ")";
    return message;
  };
  if (klass->instance_slot_names.size() > slots.size()) {
    error = incompatible_layout();
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  for (size_t i = 0; i < klass->instance_slot_names.size(); ++i) {
    if (klass->instance_slot_names[i] != slots[i]) {
      error = incompatible_layout();
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  if (slots.size() > klass->instance_slot_names.size()) {
    // A metaclass-produced extension is not captured own declaration history.
    class_forget_slot_declarations(klass);
  }
  const size_t existing = klass->instance_slot_names.size();
  for (size_t i = existing; i < slots.size(); ++i) {
    klass->instance_slot_names.push_back(slots[i]);
  }
  klass->instance_slot_indices.clear();
  for (size_t i = 0; i < klass->instance_slot_names.size(); ++i) {
    const auto& name = klass->instance_slot_names[i];
    klass->instance_slot_indices[name] = static_cast<uint32_t>(i);
    if (i >= existing && klass->attrs.find(name) == klass->attrs.end()) {
      Value descriptor = slot_descriptor(klass->name, name, static_cast<uint32_t>(i));
      slot_descriptor_set_owner_class(descriptor, class_value);
      klass->attrs.emplace(name, std::move(descriptor));
      klass->has_descriptors = true;
    }
  }
  klass->version = next_class_version_tag();
  return true;
}

bool value_has_abstract_marker(Runtime& runtime, const Value& value, bool& out, std::string& error) {
  // Exact builtin values cannot carry an abstract marker in Python, so class
  // namespace constants need no dynamic getattr dispatch. User-defined
  // instances, descriptors, and the dynamic wrappers below stay on the full
  // protocol path.
  if (value.tag == ValueTag::None || value.tag == ValueTag::Bool ||
      value.tag == ValueTag::Int64 || value.tag == ValueTag::Double) {
    out = false;
    return true;
  }
  if (value_as_static_method(value) != nullptr ||
      value_as_class_method(value) != nullptr ||
      value_as_property(value) != nullptr) {
    // These exact builtin descriptors define __isabstractmethod__ themselves;
    // attribute_get preserves their forwarding/property rules without making
    // a generic Python getattr call for each ABC namespace entry.
    Value marker;
    std::string marker_error;
    if (attribute_get(value, "__isabstractmethod__", marker, marker_error)) {
      return runtime_truthy(runtime, marker, out, error);
    }
  }
  if (auto* native = value_as_native_function(value)) {
    if (native->attrs_dict == nullptr || native->attrs_dict->tag == ValueTag::Invalid) {
      out = false;
      return true;
    }
    Value marker;
    std::string marker_error;
    if (mapping_get_string_item(
            *native->attrs_dict, "__isabstractmethod__", marker, marker_error)) {
      return runtime_truthy(runtime, marker, out, error);
    }
    if (marker_error == "key not found") {
      out = false;
      return true;
    }
    error = std::move(marker_error);
    return false;
  }
  if (auto* bound = value_as_bound_method(value)) {
    // Attribute lookup on bound methods delegates ordinary attributes to
    // __func__, so reuse its guarded marker lookup before going fully generic.
    return value_has_abstract_marker(runtime, bound->function, out, error);
  }
  if (value.as.obj != nullptr) {
    switch (value.as.obj->kind) {
      case ObjectKind::String:
      case ObjectKind::BigInt:
      case ObjectKind::Complex:
      case ObjectKind::Bytes:
      case ObjectKind::ByteArray:
      case ObjectKind::MemoryView:
      case ObjectKind::Slice:
      case ObjectKind::Tuple:
      case ObjectKind::List:
      case ObjectKind::Dict:
      case ObjectKind::MappingProxy:
      case ObjectKind::Set:
      case ObjectKind::DictKeysView:
      case ObjectKind::DictValuesView:
      case ObjectKind::DictItemsView:
      case ObjectKind::DictIterator:
      case ObjectKind::SetIterator:
      case ObjectKind::Range:
      case ObjectKind::RangeIterator:
      case ObjectKind::SequenceIterator:
      case ObjectKind::EnumerateIterator:
      case ObjectKind::ZipIterator:
      case ObjectKind::ZipLongestIterator:
      case ObjectKind::MapIterator:
      case ObjectKind::FilterIterator:
      case ObjectKind::CallableIterator:
      case ObjectKind::ChainIterator:
      case ObjectKind::ProtocolIterator:
      case ObjectKind::Generator:
      case ObjectKind::AsyncGeneratorAwaitable:
        out = false;
        return true;
      default:
        break;
    }
  }
  if (auto* function = value_as_function(value)) {
    // Python functions cannot override attribute lookup: for the common class
    // namespace entry, the abstract marker lives directly in the function
    // attribute dict. Read it there to avoid a generic getattr call while
    // ABCMeta builds standard-library classes; preserve the full protocol
    // fallback below for descriptors, instances, and custom objects.
    if (function->attrs_dict.tag == ValueTag::Invalid) {
      out = false;
      return true;
    }
    Value marker;
    std::string marker_error;
    if (mapping_get_string_item(
            function->attrs_dict, "__isabstractmethod__", marker, marker_error)) {
      return runtime_truthy(runtime, marker, out, error);
    }
    if (marker_error == "key not found") {
      out = false;
      return true;
    }
    error = std::move(marker_error);
    return false;
  }
  const Value* getattr_function = runtime.find_builtin("getattr");
  if (getattr_function == nullptr) {
    error = "getattr is unavailable";
    return false;
  }
  Value getattr_args[] = {value, Value::string("__isabstractmethod__"), Value::boolean(false)};
  Value marker;
  if (!runtime_call_callable(runtime, *getattr_function, getattr_args, 3, marker, error)) return false;
  return runtime_truthy(runtime, marker, out, error);
}

bool class_namespace_value_may_define_set_name(const Value& value) {
  if (value.tag != ValueTag::Object || value.as.obj == nullptr) {
    return false;
  }
  // __set_name__ is a type-level descriptor hook. Built-in scalar,
  // container, function, and wrapper types cannot acquire it dynamically;
  // user instances/classes and property descriptors can.
  return value.as.obj->kind == ObjectKind::Instance ||
      value.as.obj->kind == ObjectKind::Class ||
      value.as.obj->kind == ObjectKind::Property;
}

bool metaclass_is_abc_meta(const Value& value) {
  auto* klass = value_as_class(value);
  if (klass == nullptr) {
    return false;
  }
  return klass->name == "ABCMeta" || class_has_builtin_base_name(klass, "ABCMeta");
}

void add_abstract_name(std::vector<Value>& names, const std::string& name) {
  for (const auto& item : names) {
    auto* string = value_as_string(item);
    if (string != nullptr && string_object_view(*string) == name) {
      return;
    }
  }
  names.push_back(Value::string(name));
}

void collect_abstract_names_from_iterable(const Value& value, std::vector<std::string>& names) {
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

bool abc_abstract_methods_for_type_new(Runtime& runtime, TupleObject* bases, DictObject* namespace_dict,
                                       Value& out, std::string& error) {
  std::vector<Value> abstracts;
  std::vector<std::string> inherited_names;
  for (const auto& base : bases->items) {
    Value base_abstracts;
    std::string ignored;
    if (object_get_attr(base, "__abstractmethods__", base_abstracts, ignored)) {
      collect_abstract_names_from_iterable(base_abstracts, inherited_names);
    }
  }
  for (const auto& name : inherited_names) {
    Value override_value;
    bool has_override = false;
    for (const auto& entry : namespace_dict->entries) {
      auto* key = value_as_string(entry.first);
      // Namespace keys stay alive for this class build, so compare views while
      // inheriting ABC abstract names instead of allocating one string copy per
      // candidate key.
      if (key != nullptr && string_object_view(*key) == name) {
        value_assign_fast(override_value, entry.second);
        has_override = true;
        break;
      }
    }
    bool is_abstract = false;
    if (has_override && !value_has_abstract_marker(runtime, override_value, is_abstract, error)) return false;
    if (!has_override || is_abstract) {
      add_abstract_name(abstracts, name);
    }
  }
  for (const auto& entry : namespace_dict->entries) {
    auto* key = value_as_string(entry.first);
    bool is_abstract = false;
    if (key != nullptr && !value_has_abstract_marker(runtime, entry.second, is_abstract, error)) return false;
    if (key != nullptr && is_abstract) {
      add_abstract_name(abstracts, string_object_to_string(*key));
    }
  }
  out = Value::frozenset(std::move(abstracts));
  return true;
}

const char* builtin_type_name_for_kind(ObjectKind kind) {
  switch (kind) {
    case ObjectKind::String:
      return "str";
    case ObjectKind::BigInt:
      return "int";
    case ObjectKind::Complex:
      return "complex";
    case ObjectKind::Bytes:
      return "bytes";
    case ObjectKind::ByteArray:
      return "bytearray";
    case ObjectKind::MemoryView:
      return "memoryview";
    case ObjectKind::Slice:
      return "slice";
    case ObjectKind::Tuple:
      return "tuple";
    case ObjectKind::List:
      return "list";
    case ObjectKind::Dict:
      return "dict";
    case ObjectKind::MappingProxy:
      return "mappingproxy";
    case ObjectKind::DictKeysView:
      return "dict_keys";
    case ObjectKind::DictValuesView:
      return "dict_values";
    case ObjectKind::DictItemsView:
      return "dict_items";
    case ObjectKind::Set:
      return "set";
    case ObjectKind::Range:
      return "range";
    case ObjectKind::RangeIterator:
    case ObjectKind::SequenceIterator:
    case ObjectKind::DictIterator:
    case ObjectKind::SetIterator:
      return "iterator";
    case ObjectKind::EnumerateIterator:
      return "enumerate";
    case ObjectKind::ZipIterator:
      return "iterator";
    case ObjectKind::ZipLongestIterator:
      return "zip_longest";
    case ObjectKind::MapIterator:
      return "map";
    case ObjectKind::FilterIterator:
      return "filter";
    case ObjectKind::CallableIterator:
      return "callable_iterator";
    case ObjectKind::ChainIterator:
      return "chain";
    case ObjectKind::ProtocolIterator:
      return "iterator";
    case ObjectKind::Generator:
      return "generator";
    case ObjectKind::AsyncGeneratorAwaitable:
      return "async_generator_awaitable";
    case ObjectKind::Module:
      return "module";
    case ObjectKind::Function:
      return "function";
    case ObjectKind::NativeFunction:
      return "builtin_function_or_method";
    case ObjectKind::Code:
      return "code";
    case ObjectKind::Frame:
      return "frame";
    case ObjectKind::Traceback:
      return "traceback";
    case ObjectKind::Class:
      return "type";
    case ObjectKind::Instance:
      return nullptr;
    case ObjectKind::BoundMethod:
      return "method";
    case ObjectKind::StaticMethod:
      return "staticmethod";
    case ObjectKind::ClassMethod:
      return "classmethod";
    case ObjectKind::Super:
      return "super";
    case ObjectKind::SlotDescriptor:
      return "member_descriptor";
    case ObjectKind::Property:
      return "property";
    case ObjectKind::Cell:
      return "cell";
    case ObjectKind::File:
      return "file";
    case ObjectKind::GenericAlias:
      return "GenericAlias";
    case ObjectKind::TypeParam:
      return "type_parameter";
  }
  return "object";
}

const Value* find_builtin_type(Runtime& runtime, const char* name) {
  return name == nullptr ? nullptr : runtime.find_builtin(name);
}

bool call_class_check_hook(
    Runtime& runtime,
    const Value& classinfo,
    const char* hook_name,
    const Value& hook_arg,
    bool& applied,
    bool& out,
    std::string& error) {
  applied = false;
  // Python-defined hooks, including typing.Protocol, must execute their Python
  // body. Keep optimizations in generic dispatch instead of translating a
  // pure-Python library's member loop into a native implementation.
  Value hook;
  std::string hook_error;
  const Value* hook_owner = &classinfo;
  if (auto* klass = value_as_class(classinfo)) {
    hook_owner = &klass->metaclass;
  }
  if (!object_get_attr(*hook_owner, hook_name, hook, hook_error)) {
    return true;
  }

  Value function_value;
  std::vector<Value> leading_args;
  if (auto* bound = value_as_bound_method(hook)) {
    value_assign_fast(function_value, bound->function);
    leading_args.push_back(bound->self);
  } else {
    value_assign_fast(function_value, hook);
    auto* native = value_as_native_function(function_value);
    if (value_as_function(function_value) != nullptr || (native != nullptr && native->bind_as_descriptor)) {
      leading_args.push_back(classinfo);
    }
  }
  leading_args.push_back(hook_arg);

  Value result;
  if (auto* native = value_as_native_function(function_value)) {
    if (native->callback == nullptr ||
        !native->callback(
            runtime,
            leading_args.empty() ? nullptr : leading_args.data(),
            static_cast<uint32_t>(leading_args.size()),
            result,
            error,
            native->user_data)) {
      if (error.empty()) {
        error = std::string(hook_name) + " failed";
      }
      return false;
    }
  } else if (auto* function = value_as_function(function_value)) {
    CallArgsView args;
    args.leading = leading_args.empty() ? nullptr : leading_args.data();
    args.leading_count = static_cast<uint32_t>(leading_args.size());
    Interpreter interpreter(runtime);
    RuntimeResult call_result = interpreter.run_function_value(function, args);
    if (!call_result.errors.empty()) {
      error = call_result.errors.front();
      return false;
    }
    value_assign_fast(result, call_result.value);
  } else {
    return true;
  }

  applied = true;
  out = value_truthy(result);
  return true;
}

bool class_tuple_matches(
    Runtime& runtime,
    const Value& check_subject,
    const Value& actual_type,
    const Value& classinfo,
    bool subclass_check,
    bool& out,
    std::string& error) {
  if (auto* tuple = value_as_tuple(classinfo)) {
    for (const auto& item : tuple->items) {
      bool item_match = false;
      if (!class_tuple_matches(runtime, check_subject, actual_type, item, subclass_check, item_match, error)) {
        return false;
      }
      if (item_match) {
        out = true;
        return true;
      }
    }
    out = false;
    return true;
  }
  if (auto* alias = value_as_generic_alias(classinfo); alias != nullptr && alias->is_union) {
    auto* members = value_as_tuple(alias->args);
    if (members == nullptr) {
      error = "invalid union type";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    for (const auto& item : members->items) {
      bool item_match = false;
      if (!class_tuple_matches(runtime, check_subject, actual_type, item, subclass_check, item_match, error)) {
        return false;
      }
      if (item_match) {
        out = true;
        return true;
      }
    }
    out = false;
    return true;
  }

  auto* expected = value_as_class(classinfo);
  auto* actual = value_as_class(actual_type);
  if (expected == nullptr || actual == nullptr) {
    const char* hook_name = subclass_check ? "__subclasscheck__" : "__instancecheck__";
    const Value& hook_arg = subclass_check ? actual_type : check_subject;
    bool hook_applied = false;
    if (!call_class_check_hook(runtime, classinfo, hook_name, hook_arg, hook_applied, out, error)) {
      return false;
    }
    if (hook_applied) return true;
    error = subclass_check ? "issubclass() arg 2 must be a class or tuple of classes"
                           : "isinstance() arg 2 must be a class or tuple of classes";
    runtime.raise_class_error("TypeError", error);
    return false;
  }

  if (!subclass_check && expected->name == "Iterator" &&
      value_is_functional_iterator(check_subject)) {
    out = true;
    return true;
  }
  if (!subclass_check && check_subject.tag == ValueTag::Object &&
      check_subject.as.obj != nullptr && check_subject.as.obj->kind == ObjectKind::File) {
    const auto* file = reinterpret_cast<const FileObject*>(check_subject.as.obj);
    const std::string& name = expected->name;
    if (name == "IOBase" || name == "_IOBase" ||
        ((name == "TextIOBase" || name == "_TextIOBase") && !file->binary) ||
        ((name == "RawIOBase" || name == "_RawIOBase" || name == "FileIO") && file->binary && file->buffering == 0) ||
        ((name == "BufferedIOBase" || name == "_BufferedIOBase") && file->binary && file->buffering != 0)) {
      out = true;
      return true;
    }
  }

  const Value* builtin_type = runtime.find_builtin("type");
  const auto* builtin_type_class = builtin_type == nullptr
      ? nullptr
      : value_as_class(*builtin_type);
  if (builtin_type != nullptr && builtin_type_class != nullptr &&
      value_is(expected->metaclass, *builtin_type) &&
      builtin_type_class->version == builtin_type_class->builtin_type_check_version) {
    // With the exact, unmodified builtin type metaclass, these hooks are the
    // native MRO test itself. Avoid resolving and calling type's descriptor
    // for every isinstance/issubclass; any mutation advances type.version and
    // falls through to the fully observable custom-hook path above.
    out = class_is_subclass(actual, expected);
    return true;
  }

  const char* hook_name = subclass_check ? "__subclasscheck__" : "__instancecheck__";
  const Value& hook_arg = subclass_check ? actual_type : check_subject;
  bool hook_applied = false;
  if (!call_class_check_hook(runtime, classinfo, hook_name, hook_arg, hook_applied, out, error)) {
    return false;
  }
  if (hook_applied) {
    return true;
  }
  out = class_is_subclass(actual, expected);
  return true;
}

bool class_tuple_matches_reported_type(
    Runtime& runtime,
    const Value& actual_type,
    const Value& classinfo,
    bool& out,
    std::string& error) {
  if (auto* tuple = value_as_tuple(classinfo)) {
    for (const auto& item : tuple->items) {
      bool item_match = false;
      if (!class_tuple_matches_reported_type(runtime, actual_type, item, item_match, error)) {
        return false;
      }
      if (item_match) {
        out = true;
        return true;
      }
    }
    out = false;
    return true;
  }
  if (auto* alias = value_as_generic_alias(classinfo); alias != nullptr && alias->is_union) {
    auto* members = value_as_tuple(alias->args);
    if (members == nullptr) {
      error = "invalid union type";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    for (const auto& item : members->items) {
      bool item_match = false;
      if (!class_tuple_matches_reported_type(runtime, actual_type, item, item_match, error)) {
        return false;
      }
      if (item_match) {
        out = true;
        return true;
      }
    }
    out = false;
    return true;
  }

  auto* expected = value_as_class(classinfo);
  auto* actual = value_as_class(actual_type);
  if (expected == nullptr || actual == nullptr) {
    error = "isinstance() arg 2 must be a class or tuple of classes";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = class_is_subclass(actual, expected);
  return true;
}

bool builtin_id(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "id() expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  uint64_t id = static_cast<uint64_t>(args[0].tag);
  switch (args[0].tag) {
    case ValueTag::Bool:
      id = (id << 32u) ^ (args[0].as.b ? 1u : 0u);
      break;
    case ValueTag::Int64:
      id = (id << 32u) ^ static_cast<uint64_t>(args[0].as.i64);
      break;
    case ValueTag::Double:
      id = (id << 32u) ^ static_cast<uint64_t>(args[0].flags);
      break;
    case ValueTag::Object:
      id = reinterpret_cast<uintptr_t>(args[0].as.obj);
      break;
    case ValueTag::None:
    case ValueTag::Invalid:
      break;
  }
  out = Value::int64(static_cast<int64_t>(id & 0x7fffffffffffffffULL));
  return true;
}

bool builtin_isinstance_values(
    Runtime& runtime,
    const Value& object,
    const Value& class_info,
    Value& out,
    std::string& error) {
  Value actual_type;
  if (!runtime_type_of_value(runtime, object, actual_type)) {
    error = "isinstance() could not resolve object type";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  bool result = false;
  if (!class_tuple_matches(runtime, object, actual_type, class_info, false, result, error)) {
    return false;
  }
  // Immediate values cannot override __class__ or carry instance attributes.
  // In particular, an integer row index failing isinstance(index, tuple) must
  // not pay for a failed _spec_class lookup on every Python __getitem__ call.
  // Run the complete class-info/hook check first: custom __instancecheck__,
  // tuple/union ordering, and errors remain observable for these values too.
  if (!result && object.tag != ValueTag::Object) {
    out = Value::boolean(false);
    return true;
  }
  if (!result) {
    if (auto* instance = value_as_instance(object)) {
      if (auto* klass = value_as_class(instance->klass)) {
        Value class_descriptor;
        std::string descriptor_error;
        if (object_get_class_attr_for_instance(object, "__class__", class_descriptor, descriptor_error)) {
          if (auto* property = value_as_property(class_descriptor);
              property != nullptr && property->fget.tag != ValueTag::None && property->fget.tag != ValueTag::Invalid) {
            Value reported_type;
            if (!runtime_call_callable(runtime, property->fget, &object, 1, reported_type, error)) {
              return false;
            }
            if (value_as_class(reported_type) != nullptr &&
                !class_tuple_matches_reported_type(runtime, reported_type, class_info, result, error)) {
              return false;
            }
          }
        }
      }
    }
  }
  if (!result) {
    Value reported_type;
    std::string reported_error;
    if (object_probe_attr(object, "_spec_class", reported_type, reported_error) &&
        value_as_class(reported_type) != nullptr &&
        !class_tuple_matches_reported_type(runtime, reported_type, class_info, result, error)) {
      return false;
    }
  }
  out = Value::boolean(result);
  return true;
}

bool builtin_isinstance(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "isinstance() expected 2 arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return builtin_isinstance_values(runtime, args[0], args[1], out, error);
}

bool match_protocol(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    bool sequence) {
  if (argc != 1) {
    error = "pattern protocol check expected one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const Value& subject = args[0];
  if (subject.tag != ValueTag::Object || subject.as.obj == nullptr) {
    out = Value::boolean(false);
    return true;
  }
  const auto kind = subject.as.obj->kind;
  if (sequence && (kind == ObjectKind::List || kind == ObjectKind::Tuple || kind == ObjectKind::Range)) {
    out = Value::boolean(true);
    return true;
  }
  if (!sequence && (kind == ObjectKind::Dict || kind == ObjectKind::MappingProxy)) {
    out = Value::boolean(true);
    return true;
  }
  if (sequence && (kind == ObjectKind::String || kind == ObjectKind::Bytes || kind == ObjectKind::ByteArray)) {
    out = Value::boolean(false);
    return true;
  }
  if (value_as_instance(subject) == nullptr) {
    out = Value::boolean(false);
    return true;
  }

  // Pattern matching uses the standard library's protocol classes, including
  // concrete and user-defined subclasses. Keep their definitions in Python.
  Value abc;
  if (!runtime.import_module("collections.abc", abc, error)) {
    error = "match protocol import: " + error;
    return false;
  }
  Value protocol;
  if (!module_get_attr(abc, sequence ? "Sequence" : "Mapping", protocol, error)) {
    error = "match protocol attribute: " + error;
    return false;
  }
  Value matches;
  if (!builtin_isinstance_values(runtime, subject, protocol, matches, error)) {
    error = "match protocol isinstance: " + error;
    return false;
  }
  if (sequence && matches.as.b) {
    for (const char* excluded : {"str", "bytes", "bytearray"}) {
      const Value* type = runtime.find_builtin(excluded);
      if (type == nullptr) continue;
      Value is_excluded;
      if (!builtin_isinstance_values(runtime, subject, *type, is_excluded, error)) return false;
      if (is_excluded.as.b) {
        out = Value::boolean(false);
        return true;
      }
    }
  }
  out = std::move(matches);
  return true;
}

bool builtin_match_sequence(Runtime& runtime, const Value* args, uint32_t argc,
                            Value& out, std::string& error, void*) {
  return match_protocol(runtime, args, argc, out, error, true);
}

bool builtin_match_mapping(Runtime& runtime, const Value* args, uint32_t argc,
                           Value& out, std::string& error, void*) {
  return match_protocol(runtime, args, argc, out, error, false);
}

bool builtin_issubclass_values(
    Runtime& runtime,
    const Value& subclass,
    const Value& class_info,
    Value& out,
    std::string& error) {
  if (value_as_class(subclass) == nullptr) {
    error = "issubclass() arg 1 must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  bool result = false;
  if (!class_tuple_matches(runtime, subclass, subclass, class_info, true, result, error)) {
    return false;
  }
  out = Value::boolean(result);
  return true;
}

bool builtin_issubclass(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "issubclass() expected 2 arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return builtin_issubclass_values(runtime, args[0], args[1], out, error);
}

template <bool IsSubclass>
bool builtin_class_check_fast(
    Runtime& runtime,
    const Value* leading,
    uint32_t leading_count,
    const Value* registers,
    const uint32_t* register_args,
    uint32_t register_arg_count,
    Value& out,
    std::string& error,
    void*) {
  if (leading_count + register_arg_count != 2) {
    error = IsSubclass ? "issubclass() expected 2 arguments" : "isinstance() expected 2 arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const Value* first = builtin_fast_arg_at(
      leading, leading_count, registers, register_args, register_arg_count, 0);
  const Value* second = builtin_fast_arg_at(
      leading, leading_count, registers, register_args, register_arg_count, 1);
  if (first == nullptr || second == nullptr) {
    error = "invalid class check fast call";
    return false;
  }
  if constexpr (IsSubclass) {
    return builtin_issubclass_values(runtime, *first, *second, out, error);
  }
  return builtin_isinstance_values(runtime, *first, *second, out, error);
}

bool builtin_object_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1) {
    error = "object.__new__ expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_as_class(args[0]) == nullptr) {
    error = "object.__new__ first argument must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::instance(args[0]);
  return true;
}

bool builtin_object_new_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg*,
    uint32_t,
    Value& out,
    std::string& error,
    void* user_data) {
  return builtin_object_new(runtime, args, argc, out, error, user_data);
}

bool builtin_module_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1) {
    error = "module.__new__ expected a type";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_as_class(args[0]) == nullptr) {
    error = "module.__new__ first argument must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  // module.__new__ only allocates.  A subclass may accept different constructor
  // arguments and initialize the module later through module.__init__.
  out = Value::module("");
  value_as_module(out)->implicit_name = false;
  value_assign_fast(value_as_module(out)->klass, args[0]);
  value_as_module(out)->runtime = &runtime;
  return true;
}

bool builtin_module_init(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 2 || argc > 3) {
    error = "module.__init__ expected name and optional doc";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_as_module(args[0]) == nullptr) {
    error = "module.__init__ self must be a module";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* name = value_as_string(args[1]);
  if (name == nullptr) {
    error = "module() argument 'name' must be str, not " + builtin_value_type_name(runtime, args[1]);
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value& self = const_cast<Value&>(args[0]);
  std::string ignored;
  module_set_attr(self, "__name__", args[1], ignored);
  module_set_attr(self, "__doc__", argc == 3 ? args[2] : Value::none(), ignored);
  value_set_none(out);
  return true;
}

bool builtin_method_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 3) {
    error = "method.__new__ expected function and instance";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_as_class(args[0]) == nullptr) {
    error = "method.__new__ first argument must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::bound_method(args[2], args[1]);
  return true;
}

bool builtin_object_format(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "object.__format__ expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* format_spec = value_as_string(args[1]);
  if (format_spec == nullptr) {
    error = "object.__format__ argument must be str";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (!string_object_to_string(*format_spec).empty()) {
    error = "unsupported format string passed to object.__format__";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return builtin_str_from_value(runtime, args[0], out, error);
}

bool builtin_object_reduce(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "object.__reduce__() takes no arguments (" + std::to_string(argc > 0 ? argc - 1 : 0) + " given)";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value object_type;
  if (!runtime_type_of_value(runtime, args[0], object_type)) {
    error = "object.__reduce__ could not resolve object type";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value copyreg;
  if (!runtime.import_module("copyreg", copyreg, error)) {
    return false;
  }
  Value newobj;
  std::vector<Value> constructor_args;
  constructor_args.push_back(object_type);
  Value getnewargs_ex;
  std::string getnewargs_ex_error;
  if (object_get_attr(args[0], "__getnewargs_ex__", getnewargs_ex, getnewargs_ex_error)) {
    Value supplied;
    if (!runtime_call_callable(runtime, getnewargs_ex, nullptr, 0, supplied, error)) {
      return false;
    }
    const auto* supplied_pair = value_as_tuple(supplied);
    if (supplied_pair == nullptr || supplied_pair->items.size() != 2 ||
        value_as_tuple(supplied_pair->items[0]) == nullptr ||
        value_as_dict(supplied_pair->items[1]) == nullptr) {
      error = "__getnewargs_ex__ should return a tuple of (args, kwargs)";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    if (!module_get_attr(copyreg, "__newobj_ex__", newobj, error)) return false;
    constructor_args.push_back(supplied_pair->items[0]);
    constructor_args.push_back(supplied_pair->items[1]);
  } else {
    if (!module_get_attr(copyreg, "__newobj__", newobj, error)) return false;
    Value getnewargs;
    std::string getnewargs_error;
    if (object_get_attr(args[0], "__getnewargs__", getnewargs, getnewargs_error)) {
      Value supplied_args;
      if (!runtime_call_callable(runtime, getnewargs, nullptr, 0, supplied_args, error)) {
        return false;
      }
      const auto* supplied_tuple = value_as_tuple(supplied_args);
      if (supplied_tuple == nullptr) {
        error = "__getnewargs__ should return a tuple, not '" +
            builtin_value_type_name(runtime, supplied_args) + "'";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      constructor_args.insert(
          constructor_args.end(), supplied_tuple->items.begin(), supplied_tuple->items.end());
    } else if (auto* instance = value_as_instance(args[0]); instance != nullptr &&
               class_has_builtin_base_name(value_as_class(instance->klass), "int")) {
      Value integer_value;
      std::string value_error;
      if (object_get_attr(args[0], "__xlang3_int_value__", integer_value, value_error)) {
        constructor_args.push_back(std::move(integer_value));
      }
    }
  }

  Value state = Value::none();
  Value getstate;
  std::string attr_error;
  if (object_get_attr(args[0], "__getstate__", getstate, attr_error)) {
    if (!runtime_call_callable(runtime, getstate, nullptr, 0, state, error)) {
      return false;
    }
  } else if (auto* instance = value_as_instance(args[0])) {
    Value dict_state = Value::none();
    std::string dict_error;
    const bool has_dict_state = object_get_attr(args[0], "__dict__", dict_state, dict_error);
    std::vector<std::pair<Value, Value>> slot_entries;
    if (auto* klass = value_as_class(instance->klass)) {
      for (size_t i = 0; i < klass->instance_slot_names.size() && i < instance_slot_count(instance); ++i) {
        const auto& slot_name = klass->instance_slot_names[i];
        const auto& slot_value = instance_slot_at(instance, static_cast<uint32_t>(i));
        if (slot_name != "__dict__" && slot_name != "__weakref__" && slot_value.tag != ValueTag::Invalid) {
          slot_entries.emplace_back(Value::string(slot_name), slot_value);
        }
      }
    }
    if (!slot_entries.empty()) {
      state = Value::tuple({has_dict_state ? dict_state : Value::none(), Value::dict(std::move(slot_entries))});
    } else if (has_dict_state) {
      value_assign_fast(state, dict_state);
    }
  }

  out = Value::tuple({newobj, Value::tuple(std::move(constructor_args)), std::move(state)});
  return true;
}

bool builtin_traceback_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 5 || value_as_class(args[0]) == nullptr ||
      (args[1].tag != ValueTag::None && value_as_traceback(args[1]) == nullptr) ||
      value_as_frame(args[2]) == nullptr || args[3].tag != ValueTag::Int64 ||
      args[4].tag != ValueTag::Int64) {
    error = "traceback() expected (tb_next, frame, lasti, lineno)";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::traceback(args[2], args[1], args[4].as.i64, args[3].as.i64);
  return true;
}

bool builtin_traceback_init(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 5 || value_as_traceback(args[0]) == nullptr) {
    error = "traceback.__init__ expected (tb_next, frame, lasti, lineno)";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  value_set_none(out);
  return true;
}

bool builtin_object_reduce_ex(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "object.__reduce_ex__() takes exactly one argument (" + std::to_string(argc > 0 ? argc - 1 : 0) + " given)";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (auto* instance = value_as_instance(args[0])) {
    Value reduce_attr;
    std::string lookup_error;
    const bool has_reduce = object_lookup_class_attr(
        instance->klass, "__reduce__", reduce_attr, lookup_error);
    const auto* native_reduce = value_as_native_function(reduce_attr);
    if (has_reduce && (native_reduce == nullptr || native_reduce->name != "object.__reduce__")) {
      Value reduce_method;
      if (!object_get_attr(args[0], "__reduce__", reduce_method, error)) {
        return false;
      }
      return runtime_call_callable(runtime, reduce_method, nullptr, 0, out, error);
    }
  }
  int64_t protocol = 0;
  if (value_int_like_to_i64(args[1], protocol) && protocol < 2) {
    Value copyreg;
    Value reduce_ex;
    if (!runtime.import_module("copyreg", copyreg, error) ||
        !module_get_attr(copyreg, "_reduce_ex", reduce_ex, error)) {
      return false;
    }
    Value reduce_args[2] = {args[0], args[1]};
    return runtime_call_callable(runtime, reduce_ex, reduce_args, 2, out, error);
  }
  return builtin_object_reduce(runtime, args, 1, out, error, nullptr);
}

bool builtin_object_getstate(
    Runtime& runtime, const Value* args, uint32_t argc, Value& out,
    std::string& error, void*) {
  if (argc != 1) {
    error = "object.__getstate__() takes no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value dict_state;
  std::string ignored;
  const bool has_dict_state = object_get_attr(args[0], "__dict__", dict_state, ignored);
  std::vector<std::pair<Value, Value>> slot_entries;
  if (auto* instance = value_as_instance(args[0])) {
    if (auto* klass = value_as_class(instance->klass)) {
      for (size_t i = 0; i < klass->instance_slot_names.size() && i < instance_slot_count(instance); ++i) {
        const auto& slot_name = klass->instance_slot_names[i];
        const auto& slot_value = instance_slot_at(instance, static_cast<uint32_t>(i));
        if (slot_name != "__dict__" && slot_name != "__weakref__" &&
            slot_value.tag != ValueTag::Invalid) {
          slot_entries.emplace_back(Value::string(slot_name), slot_value);
        }
      }
    }
  }
  if (!slot_entries.empty()) {
    out = Value::tuple({has_dict_state ? dict_state : Value::none(), Value::dict(std::move(slot_entries))});
  } else if (has_dict_state) {
    value_assign_fast(out, dict_state);
  } else {
    value_set_none(out);
  }
  return true;
}

bool builtin_singleton_reduce(
    Runtime& runtime,
    const Value*,
    uint32_t argc,
    Value& out,
    std::string& error,
    void* user_data) {
  if (argc != 1 || user_data == nullptr) {
    error = "singleton __reduce__() takes no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::string(static_cast<const char*>(user_data));
  return true;
}

bool builtin_object_subclasses(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = argc == 0
        ? "unbound method type.__subclasses__() needs an argument"
        : "type.__subclasses__() takes no arguments (" +
              std::to_string(argc - 1) + " given)";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (!class_get_subclasses(args[0], out, error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return true;
}

bool builtin_bytes_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  auto* klass = argc == 0 ? nullptr : value_as_class(args[0]);
  if (klass == nullptr || !class_has_builtin_base_name(klass, "bytes")) {
    error = "bytes.__new__ first argument must be a subtype of bytes";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const Value* builtin_bytes = runtime.find_builtin("bytes");
  Value payload;
  if (builtin_bytes == nullptr ||
      !runtime_call_callable(
          runtime, *builtin_bytes, argc == 1 ? nullptr : args + 1,
          argc - 1, payload, error))
    return false;
  if (value_as_bytes(payload) == nullptr) {
    error = "bytes.__new__ did not create bytes";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_as_class(*builtin_bytes) == klass) {
    out = std::move(payload);
    return true;
  }
  out = Value::instance(args[0]);
  value_as_instance(out)->attrs.emplace_back(
      "__xlang3_bytes_value__", std::move(payload));
  return true;
}

bool builtin_bytes_repr(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "bytes.__repr__ expected one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value payload;
  if (value_as_bytes(args[0]) != nullptr) {
    value_assign_fast(payload, args[0]);
  } else {
    std::string ignored;
    if (!object_get_attr(args[0], "__xlang3_bytes_value__", payload,
                         ignored) ||
        value_as_bytes(payload) == nullptr) {
      error = "descriptor '__repr__' requires a 'bytes' object";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  out = noninterned_string_value(value_to_repr(payload));
  return true;
}

bool builtin_str_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1) {
    error = "str.__new__ expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* klass = value_as_class(args[0]);
  if (klass == nullptr) {
    error = "str.__new__ first argument must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (argc > 2) {
    if (argc > 4) {
      error = "str.__new__ expected at most value, encoding, and errors";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    if (value_as_bytes(args[1]) == nullptr && value_as_bytearray(args[1]) == nullptr) {
      error = "str.__new__ encoding without a bytes-like object";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    auto* encoding_string = value_as_string(args[2]);
    if (encoding_string == nullptr) {
      error = "str.__new__ encoding must be a string";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    if (argc == 4 && value_as_string(args[3]) == nullptr) {
      error = "str.__new__ errors must be a string";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    Value decode;
    if (!object_get_attr(args[1], "decode", decode, error)) return false;
    Value decode_args[2] = {args[2], argc == 4 ? args[3] : Value::string("strict")};
    Value decoded;
    if (!runtime_call_callable(runtime, decode, decode_args, 2, decoded, error)) return false;
    if (value_as_string(decoded) == nullptr) {
      error = "decoder returned a non-string result";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    const Value* builtin_str = runtime.find_builtin("str");
    if (builtin_str != nullptr && value_as_class(*builtin_str) == klass) {
      out = std::move(decoded);
      return true;
    }
    out = Value::instance(args[0]);
    value_as_instance(out)->attrs.emplace_back("__xlang3_string_value__", decoded);
    return true;
  }
  Value text = Value::string("");
  if (argc == 2 && !builtin_str_from_value(runtime, args[1], text, error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const Value* builtin_str = runtime.find_builtin("str");
  if (builtin_str != nullptr && value_as_class(*builtin_str) == klass) {
    value_assign_fast(out, text);
    return true;
  }
  out = Value::instance(args[0]);
  value_as_instance(out)->attrs.emplace_back("__xlang3_string_value__", text);
  return true;
}

bool builtin_str_getnewargs(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "str.__getnewargs__() takes no arguments (" +
        std::to_string(argc > 0 ? argc - 1 : 0) + " given)";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value text;
  if (value_as_string(args[0]) != nullptr) {
    value_assign_fast(text, args[0]);
  } else {
    std::string ignored;
    if (!object_get_attr(args[0], "__xlang3_string_value__", text, ignored) ||
        value_as_string(text) == nullptr) {
      error = "descriptor '__getnewargs__' requires a 'str' object";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  out = Value::tuple({std::move(text)});
  return true;
}

bool builtin_tuple_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1 || argc > 3) {
    error = "tuple.__new__ expected a class, optional iterable, and optional named-field dict";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* klass = value_as_class(args[0]);
  if (klass == nullptr) {
    error = "tuple.__new__ first argument must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }

  std::vector<Value> items;
  if (argc >= 2) {
    if (auto* tuple = value_as_tuple(args[1])) {
      items = tuple->items;
    } else if (!runtime_collect_iterable(runtime, args[1], items, error)) {
      return false;
    }
  }
  if (argc == 3 && value_as_dict(args[2]) == nullptr) {
    error = "tuple.__new__ named-field payload must be a dict";
    runtime.raise_class_error("TypeError", error);
    return false;
  }

  Value tuple_storage = Value::tuple(std::move(items));
  const Value* builtin_tuple = runtime.find_builtin("tuple");
  if (builtin_tuple != nullptr && builtin_tuple->tag == args[0].tag && builtin_tuple->as.obj == args[0].as.obj) {
    value_assign_fast(out, tuple_storage);
    return true;
  }

  out = Value::instance(args[0]);
  auto* instance = value_as_instance(out);
  if (instance == nullptr) {
    error = "tuple.__new__ could not allocate tuple subclass";
    return false;
  }
  instance->attrs.push_back({"__xlang3_tuple_value__", Value::invalid()});
  value_assign_fast(instance->attrs.back().second, tuple_storage);
  return true;
}

bool try_int_conversion_protocol(Runtime& runtime, const Value& value, Value& parsed, std::string& error) {
  Value convert_method;
  Value converted;
  std::string call_error;
  if (!(object_get_attr(value, "__int__", convert_method, call_error) ||
        object_get_attr(value, "__index__", convert_method, call_error))) {
    return false;
  }
  if (!runtime_call_callable(runtime, convert_method, nullptr, 0, converted, call_error)) {
    error = call_error;
    return false;
  }
  if (converted.tag == ValueTag::Int64 || value_as_bigint(converted) != nullptr) {
    value_assign_fast(parsed, converted);
    return true;
  }
  if (converted.tag == ValueTag::Bool) {
    parsed = Value::int64(converted.as.b ? 1 : 0);
    return true;
  }
  Value stored;
  std::string ignored;
  if ((object_get_attr(converted, "__xlang3_int_value__", stored, ignored) ||
       object_get_attr(converted, "_value_", stored, ignored)) &&
      (stored.tag == ValueTag::Int64 || value_as_bigint(stored) != nullptr)) {
    value_assign_fast(parsed, stored);
    return true;
  }
  error = "__int__ returned non-int";
  runtime.raise_class_error("TypeError", error);
  return false;
}

bool parse_complex_text(std::string_view input, double& real, double& imaginary) {
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) input.remove_prefix(1);
  while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) input.remove_suffix(1);
  if (input.size() >= 2 && input.front() == '(' && input.back() == ')') {
    input.remove_prefix(1);
    input.remove_suffix(1);
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) input.remove_prefix(1);
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) input.remove_suffix(1);
  }
  if (input.empty()) return false;
  for (char byte : input)
    if (std::isspace(static_cast<unsigned char>(byte))) return false;
  auto parse_number = [](std::string_view text, double& output) {
    if (text.empty()) return false;
    std::string owned(text);
    char* end = nullptr;
    errno = 0;
    output = std::strtod(owned.c_str(), &end);
    // CPython accepts both floating-point underflow (yielding signed zero) and
    // overflow (yielding infinity) in complex string components.
    return end == owned.c_str() + owned.size();
  };
  real = 0.0;
  imaginary = 0.0;
  if (input.back() != 'j' && input.back() != 'J')
    return parse_number(input, real);
  input.remove_suffix(1);
  size_t split = std::string_view::npos;
  for (size_t index = 1; index < input.size(); ++index) {
    if ((input[index] == '+' || input[index] == '-') &&
        input[index - 1] != 'e' && input[index - 1] != 'E')
      split = index;
  }
  std::string_view imaginary_text = input;
  if (split != std::string_view::npos) {
    if (!parse_number(input.substr(0, split), real)) return false;
    imaginary_text = input.substr(split);
  }
  if (imaginary_text.empty() || imaginary_text == "+") imaginary = 1.0;
  else if (imaginary_text == "-") imaginary = -1.0;
  else if (!parse_number(imaginary_text, imaginary)) return false;
  return true;
}

bool builtin_complex_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1 || argc > 3 || value_as_class(args[0]) == nullptr) {
    error = "complex.__new__ expected a type and up to two numeric arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto stored_numeric_part = [&](const Value& value, double& real, double& imag) {
    if (value.tag == ValueTag::Bool) real = value.as.b ? 1.0 : 0.0;
    else if (value.tag == ValueTag::Int64) real = static_cast<double>(value.as.i64);
    else if (value.tag == ValueTag::Double) real = value.as.f64;
    else if (auto* complex = value_as_complex(value)) {
      real = complex->real;
      imag = complex->imag;
    } else {
      Value stored;
      std::string ignored;
      if (object_get_attr(value, "__xlang3_complex_value__", stored, ignored)) {
        if (auto* complex = value_as_complex(stored)) {
          real = complex->real;
          imag = complex->imag;
          return true;
        }
      }
      if (object_get_attr(value, "__xlang3_float_value__", stored, ignored) &&
          stored.tag == ValueTag::Double) {
        real = stored.as.f64;
        return true;
      }
      if ((object_get_attr(value, "__xlang3_int_value__", stored, ignored) ||
           object_get_attr(value, "_value_", stored, ignored)) &&
          stored.tag == ValueTag::Int64) {
        real = static_cast<double>(stored.as.i64);
        return true;
      }
      return false;
    }
    return true;
  };
  auto numeric_part = [&](const Value& value, double& real, double& imag,
                          bool allow_complex_protocol) {
    if (stored_numeric_part(value, real, imag)) return true;
    const char* protocols[] = {"__complex__", "__float__", "__index__"};
    for (const char* protocol : protocols) {
      if (!allow_complex_protocol && std::string_view(protocol) == "__complex__")
        continue;
      Value method;
      std::string lookup_error;
      if (!object_get_attr(value, protocol, method, lookup_error)) continue;
      Value converted;
      std::string call_error;
      if (!runtime_call_callable(runtime, method, nullptr, 0, converted, call_error)) {
        error = call_error;
        return false;
      }
      if (std::string_view(protocol) == "__complex__") {
        double converted_real = 0.0;
        double converted_imag = 0.0;
        if (stored_numeric_part(converted, converted_real, converted_imag) &&
            (value_as_complex(converted) != nullptr ||
             [&]() {
               Value stored;
               std::string ignored;
               return object_get_attr(converted, "__xlang3_complex_value__", stored, ignored) &&
                   value_as_complex(stored) != nullptr;
             }())) {
          real = converted_real;
          imag = converted_imag;
          return true;
        }
        error = "__complex__ returned non-complex";
      } else {
        double converted_real = 0.0;
        double converted_imag = 0.0;
        if (stored_numeric_part(converted, converted_real, converted_imag) &&
            converted_imag == 0.0) {
          real = converted_real;
          return true;
        }
        error = std::string(protocol) + " returned non-number";
      }
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    return false;
  };
  double real = 0.0;
  double imaginary_from_real = 0.0;
  bool first_is_complex = false;
  if (argc >= 2 &&
      !numeric_part(args[1], real, imaginary_from_real, true)) {
    if (!error.empty()) return false;
    auto* text = value_as_string(args[1]);
    if (text == nullptr) {
      error = "complex() first argument must be a string or a number";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    if (argc >= 3) {
      error = "complex() can't take second arg if first is a string";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    if (!parse_complex_text(string_object_view(*text), real, imaginary_from_real)) {
      error = "complex() arg is a malformed string";
      runtime.raise_class_error("ValueError", error);
      return false;
    }
  }
  if (argc >= 2) first_is_complex = value_as_complex(args[1]) != nullptr;
  double imaginary_real = 0.0;
  double imaginary_imag = 0.0;
  if (argc >= 3 &&
      !numeric_part(args[2], imaginary_real, imaginary_imag, false)) {
    if (!error.empty()) return false;
    error = "complex() second argument must be a number";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  double result_real = real;
  double result_imag = imaginary_from_real;
  if (argc >= 3) {
    result_real -= imaginary_imag;
    result_imag = first_is_complex ? imaginary_from_real + imaginary_real : imaginary_real;
  }
  Value parsed = Value::complex(result_real, result_imag);
  const Value* complex_class = runtime.find_builtin("complex");
  if (complex_class != nullptr && value_is(args[0], *complex_class)) {
    out = std::move(parsed);
  } else {
    out = Value::instance(args[0]);
    if (!object_set_attr(out, "__xlang3_complex_value__", parsed, error)) return false;
  }
  return true;
}

bool builtin_int_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1 || argc > 3) {
    error = "int.__new__ expected class, optional value, and optional base";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* klass = value_as_class(args[0]);
  if (klass == nullptr) {
    error = "int.__new__ first argument must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  int base = 10;
  if (argc == 3) {
    if (args[2].tag != ValueTag::Int64) {
      error = "int.__new__ base must be an integer";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    base = static_cast<int>(args[2].as.i64);
  }
  Value parsed = Value::int64(0);
  if (argc == 1) {
    parsed = Value::int64(0);
  } else if (args[1].tag == ValueTag::Int64) {
    parsed = args[1];
  } else if (value_as_bigint(args[1]) != nullptr) {
    value_assign_fast(parsed, args[1]);
  } else if (args[1].tag == ValueTag::Bool) {
    parsed = Value::int64(args[1].as.b ? 1 : 0);
  } else if (args[1].tag == ValueTag::Double) {
    parsed = Value::int64(static_cast<int64_t>(args[1].as.f64));
  } else {
    Value stored;
    std::string ignored;
    if (argc != 3 && object_get_attr(args[1], "__xlang3_int_value__", stored, ignored) &&
        (stored.tag == ValueTag::Int64 || value_as_bigint(stored) != nullptr)) {
      value_assign_fast(parsed, stored);
    } else if (argc != 3 &&
               object_get_attr(args[1], "__xlang3_float_value__", stored, ignored) &&
               stored.tag == ValueTag::Double) {
      parsed = Value::int64(static_cast<int64_t>(stored.as.f64));
    } else if (argc != 3 && object_get_attr(args[1], "_value_", stored, ignored) &&
               (stored.tag == ValueTag::Int64 || value_as_bigint(stored) != nullptr)) {
      value_assign_fast(parsed, stored);
    } else if (auto* text = value_as_string(args[1])) {
      const auto view = string_object_view(*text);
      if (sys_int_string_exceeds_limit(view, base)) {
        error = "Exceeds the limit for integer string conversion";
        runtime.raise_class_error("ValueError", error);
        return false;
      }
      parsed = value_bigint_from_decimal(view, base, error);
      if (parsed.tag == ValueTag::Invalid) {
        error = "invalid literal for int()";
        runtime.raise_class_error("ValueError", error);
        return false;
      }
    } else if (auto* bytes = value_as_bytes(args[1])) {
      const auto view = bytes_object_view(*bytes);
      if (sys_int_string_exceeds_limit(view, base)) {
        error = "Exceeds the limit for integer string conversion";
        runtime.raise_class_error("ValueError", error);
        return false;
      }
      parsed = value_bigint_from_decimal(view, base, error);
      if (parsed.tag == ValueTag::Invalid) {
        error = "invalid literal for int()";
        runtime.raise_class_error("ValueError", error);
        return false;
      }
    } else if (auto* bytearray = value_as_bytearray(args[1])) {
      if (sys_int_string_exceeds_limit(bytearray->value, base)) {
        error = "Exceeds the limit for integer string conversion";
        runtime.raise_class_error("ValueError", error);
        return false;
      }
      parsed = value_bigint_from_decimal(bytearray->value, base, error);
      if (parsed.tag == ValueTag::Invalid) {
        error = "invalid literal for int()";
        runtime.raise_class_error("ValueError", error);
        return false;
      }
    } else {
      std::string protocol_error;
      if (argc != 3 && try_int_conversion_protocol(runtime, args[1], parsed, protocol_error)) {
        // Protocol conversion succeeded.
      } else if (!protocol_error.empty()) {
        error = protocol_error;
        return false;
      } else {
        error = "int.__new__ value must be a string, bytes-like object, number, or bool";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
    }
  }

  const Value* builtin_int = runtime.find_builtin("int");
  if (builtin_int != nullptr && value_as_class(*builtin_int) == klass) {
    value_assign_fast(out, parsed);
    return true;
  }
  out = Value::instance(args[0]);
  std::string ignored;
  (void)object_set_attr(out, "__xlang3_int_value__", parsed, ignored);
  return true;
}

bool builtin_type_new_impl(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const std::vector<std::pair<std::string, Value>>& class_keywords,
    Value& out,
    std::string& error,
    void*,
    const std::vector<Value>* pre_resolved_bases = nullptr) {
  if (argc != 4) {
    error = "type.__new__ expected metaclass, name, bases, and namespace";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_as_class(args[0]) == nullptr) {
    error = "type.__new__ metaclass must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* name = value_as_string(args[1]);
  auto* bases = value_as_tuple(args[2]);
  auto* namespace_dict = type_new_namespace_dict(args[3]);
  if (name == nullptr || bases == nullptr || namespace_dict == nullptr) {
    error = "type.__new__ expected str, tuple, and dict";
    runtime.raise_class_error("TypeError", error);
    return false;
  }

  std::vector<std::pair<std::string, Value>> attrs;
  attrs.reserve(namespace_dict->entries.size());
  const std::string class_name = string_object_to_string(*name);
  std::vector<std::string> explicit_slots;
  bool has_explicit_slots = false;
  for (const auto& entry : namespace_dict->entries) {
    auto* key = value_as_string(entry.first);
    if (key == nullptr) {
      error = "type.__new__ namespace keys must be strings";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    const auto key_name = string_object_to_string(*key);
    if (key_name == "__slots__") {
      has_explicit_slots = true;
      if (!collect_type_new_slots(entry.second, explicit_slots)) {
        error = "type.__new__ __slots__ must be a string or iterable of strings";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      for (auto& slot : explicit_slots) {
        slot = mangle_type_slot_name(class_name, slot);
      }
    }
    attrs.push_back({key_name, entry.second});
  }
  if (class_attrs_have(attrs, "__eq__") &&
      !class_attrs_have(attrs, "__hash__")) {
    attrs.push_back({"__hash__", Value::none()});
  }
  if (has_explicit_slots) {
    for (const auto& slot : explicit_slots) {
      for (const auto& attr : attrs) {
        if (attr.first == slot && attr.first != "__doc__") {
          error = "'" + slot + "' in __slots__ conflicts with class variable";
          runtime.raise_class_error("ValueError", error);
          return false;
        }
      }
    }
  }

  Value base = Value::invalid();
  std::vector<Value> resolved_bases_storage;
  if (pre_resolved_bases == nullptr &&
      !resolve_class_bases(runtime, bases, resolved_bases_storage, error)) {
    return false;
  }
  const auto& resolved_bases = pre_resolved_bases == nullptr
      ? resolved_bases_storage : *pre_resolved_bases;
  if (resolved_bases.empty()) {
    if (const auto* object_type = runtime.find_builtin("object")) {
      value_assign_fast(base, *object_type);
    }
  } else {
    value_assign_fast(base, resolved_bases[0]);
  }

  Value final_marker;
  std::string final_error;
  if (base.tag != ValueTag::Invalid &&
      object_get_attr(base, "__xlang3_final_type__", final_marker, final_error) &&
      value_truthy(final_marker)) {
    auto* final_class = value_as_class(base);
    error = "type '" + std::string(final_class == nullptr ? "object" : final_class->name) +
        "' is not an acceptable base type";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (!class_attrs_have(attrs, "__module__")) {
    attrs.push_back({"__module__", Value::string(current_module_name(runtime))});
  }
  if (!class_attrs_have(attrs, "__qualname__")) {
    attrs.push_back({"__qualname__", Value::string(class_name)});
  }

  std::vector<std::pair<std::string, Value>> set_name_callbacks;
  for (const auto& attr : attrs) {
    if (!class_namespace_value_may_define_set_name(attr.second)) {
      continue;
    }
    Value callback;
    std::string ignored;
    if (attribute_get(attr.second, "__set_name__", callback, ignored)) {
      set_name_callbacks.emplace_back(attr.first, std::move(callback));
    }
  }
  std::vector<std::string> inferred_slots;
  // __static_attributes__ is introspection metadata in Python 3.14.  It must
  // not create member descriptors or a slot layout for an ordinary class;
  // only an explicit __slots__ declaration changes instance storage.
  out = Value::class_object(class_name, std::move(attrs), base, inferred_slots, args[0]);
  if (auto* created_class = value_as_class(out); created_class != nullptr && !resolved_bases.empty()) {
    created_class->has_explicit_bases = true;
  }
  for (size_t i = 1; i < resolved_bases.size(); ++i) {
    if (!class_set_base_for_construction(out, resolved_bases[i], error)) {
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  if (!call_set_name_callbacks(runtime, out, set_name_callbacks, error)) {
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  if (metaclass_is_abc_meta(args[0])) {
    Value abstract_methods;
    if (!abc_abstract_methods_for_type_new(runtime, bases, namespace_dict, abstract_methods, error)) return false;
    if (!object_set_attr(out, "__abstractmethods__", abstract_methods, error)) {
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  if (!call_init_subclass(runtime, out, bases, class_keywords, error)) {
    return false;
  }
  return true;
}

bool builtin_type_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void* user_data) {
  static const std::vector<std::pair<std::string, Value>> empty_keywords;
  return builtin_type_new_impl(runtime, args, argc, empty_keywords, out, error, user_data);
}

bool builtin_type_new_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void* user_data) {
  std::vector<std::pair<std::string, Value>> class_keywords;
  class_keywords.reserve(kwargc);
  for (uint32_t i = 0; i < kwargc; ++i) {
    if (kwargs[i].name == nullptr || kwargs[i].value == nullptr) {
      error = "type.__new__ keyword metadata is invalid";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    class_keywords.push_back({kwargs[i].name, *kwargs[i].value});
  }
  return builtin_type_new_impl(runtime, args, argc, class_keywords, out, error, user_data);
}

bool builtin_build_class_from_namespace_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void* user_data) {
  if (argc != 5 && argc != 6) {
    error = "__build_class__ expected metaclass, name, bases, namespace, instance layout, and optional resolved bases";
    runtime.raise_class_error("TypeError", error);
    return false;
  }

  std::vector<std::string> optimized_instance_slots;
  const bool has_optimized_instance_slots = args[4].tag != ValueTag::None;
  if (has_optimized_instance_slots &&
      !collect_type_new_slots(args[4], optimized_instance_slots)) {
    error = "__build_class__ instance layout must be a sequence of strings";
    runtime.raise_class_error("TypeError", error);
    return false;
  }

  std::vector<std::pair<std::string, Value>> class_keywords;
  class_keywords.reserve(kwargc);
  for (uint32_t i = 0; i < kwargc; ++i) {
    if (kwargs[i].name == nullptr || kwargs[i].value == nullptr) {
      error = "__build_class__ keyword metadata is invalid";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    class_keywords.push_back({kwargs[i].name, *kwargs[i].value});
  }

  auto* original_bases = value_as_tuple(args[2]);
  std::vector<Value> resolved_bases;
  if (argc == 6) {
    auto* prepared_bases = value_as_tuple(args[5]);
    if (prepared_bases == nullptr) {
      error = "__build_class__ resolved bases must be a tuple";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    resolved_bases = prepared_bases->items;
  } else if (!resolve_class_bases(runtime, original_bases, resolved_bases, error)) {
    return false;
  }
  bool bases_changed = original_bases->items.size() != resolved_bases.size();
  if (!bases_changed) {
    for (size_t i = 0; i < resolved_bases.size(); ++i) {
      if (!value_is(original_bases->items[i], resolved_bases[i])) {
        bases_changed = true;
        break;
      }
    }
  }
  Value effective_bases = bases_changed ? Value::tuple(resolved_bases) : args[2];
  Value namespace_value = args[3];
  if (bases_changed) {
    auto* namespace_dict = type_new_namespace_dict(namespace_value);
    if (namespace_dict != nullptr) {
      std::string set_error;
      if (!mapping_set_item(namespace_value, Value::string("__orig_bases__"), args[2], set_error)) {
        error = std::move(set_error);
        return false;
      }
    }
  }
  Value build_args[] = {args[0], args[1], effective_bases, namespace_value};

  if (value_as_class(args[0]) == nullptr) {
    Value call_args[] = {args[1], effective_bases, namespace_value};
    if (!runtime_call_callable_kw(runtime, args[0], call_args, 3, class_keywords, out, error)) {
      if (error.empty()) {
        error = "__build_class__ metaclass is not callable";
      }
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    return !has_optimized_instance_slots ||
        apply_optimized_instance_slots(runtime, out, optimized_instance_slots, error);
  }

  Value constructed;
  Value new_value;
  std::string new_error;
  const bool has_new = object_get_attr(args[0], "__new__", new_value, new_error);
  auto* native_new = has_new ? value_as_native_function(new_value) : nullptr;
  const bool use_default_type_new =
      !has_new ||
      (native_new != nullptr && (native_new->name == "type.__new__" || native_new->name == "object.__new__"));
  if (use_default_type_new) {
    if (!builtin_type_new_impl(
            runtime, build_args, 4, class_keywords, constructed, error,
            user_data, &resolved_bases)) {
      return false;
    }
  } else {
    Value new_args[] = {args[0], args[1], effective_bases, namespace_value};
    if (!runtime_call_callable_kw(runtime, new_value, new_args, 4, class_keywords, constructed, error)) {
      if (error.empty()) {
        error = "__new__ failed";
      }
      return false;
    }
  }

  if (value_as_class(constructed) == nullptr) {
    value_assign_fast(out, constructed);
    return true;
  }
  if (has_optimized_instance_slots &&
      !apply_optimized_instance_slots(runtime, constructed, optimized_instance_slots, error)) {
    return false;
  }

  std::vector<Value> generic_parameters;
  auto add_generic_parameter = [&](const Value& parameter) {
    for (const auto& existing : generic_parameters) {
      if (value_is(existing, parameter)) return;
    }
    generic_parameters.push_back(parameter);
  };
  auto collect_generic_parameters = [&](auto&& self, const Value& value) -> void {
    if (value_as_type_param(value) != nullptr) {
      add_generic_parameter(value);
      return;
    }
    if (auto* instance = value_as_instance(value)) {
      auto* parameter_class = value_as_class(instance->klass);
      if (parameter_class != nullptr &&
          (parameter_class->name == "TypeVar" || parameter_class->name == "ParamSpec" ||
           parameter_class->name == "TypeVarTuple")) {
        add_generic_parameter(value);
        return;
      }
    }
    if (auto* alias = value_as_generic_alias(value)) {
      self(self, alias->args);
      return;
    }
    if (auto* tuple = value_as_tuple(value)) {
      for (const auto& item : tuple->items) self(self, item);
    }
  };
  for (const auto& original_base : original_bases->items) {
    collect_generic_parameters(collect_generic_parameters, original_base);
  }
  if (!generic_parameters.empty()) {
    Value parameters = Value::tuple(std::move(generic_parameters));
    if (!object_set_attr(constructed, "__parameters__", parameters, error)) {
      return false;
    }
  }

  Value init_value;
  std::string init_error;
  if (object_lookup_class_attr(args[0], "__init__", init_value, init_error)) {
    if (auto* native = value_as_native_function(init_value)) {
      if (native->name == "object.__init__") {
        value_assign_fast(out, constructed);
        return true;
      }
    }
    Value init_args[] = {constructed, args[1], effective_bases, namespace_value};
    Value ignored;
    if (!runtime_call_callable_kw(runtime, init_value, init_args, 4, class_keywords, ignored, error)) {
      if (error.empty()) {
        error = "__init__ failed";
      }
      return false;
    }
  }
  value_assign_fast(out, constructed);
  return true;
}

bool builtin_build_class_from_namespace(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void* user_data) {
  return builtin_build_class_from_namespace_kw(runtime, args, argc, nullptr, 0, out, error, user_data);
}

bool resolve_class_bases(Runtime& runtime, TupleObject* bases, std::vector<Value>& resolved_bases, std::string& error) {
  if (bases == nullptr) {
    error = "bases must be a tuple";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  resolved_bases.clear();
  resolved_bases.reserve(bases->items.size());
  if (bases->items.empty()) {
    return true;
  }
  Value original_bases;
  for (size_t base_index = 0; base_index < bases->items.size(); ++base_index) {
    const auto& base = bases->items[base_index];
    if (auto* alias = value_as_generic_alias(base)) {
      if (value_as_class(alias->origin) == nullptr) {
        error = "__mro_entries__ resolved base is not a class";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      // typing.Generic[T] contributes no base when a later parameterized
      // base already supplies Generic.  This is the key redundancy rule in
      // typing._GenericAlias.__mro_entries__ and prevents an impossible MRO
      // such as (Generic, ObjectStream) when ObjectStream derives Generic.
      if (auto* origin_class = value_as_class(alias->origin);
          origin_class != nullptr && origin_class->name == "Generic") {
        bool later_generic_alias = false;
        for (size_t later = base_index + 1; later < bases->items.size(); ++later) {
          if (value_as_generic_alias(bases->items[later]) != nullptr) {
            later_generic_alias = true;
            break;
          }
        }
        if (later_generic_alias) {
          continue;
        }
      }
      resolved_bases.push_back(alias->origin);
    } else if (value_as_class(base) != nullptr) {
      resolved_bases.push_back(base);
    } else {
      if (original_bases.tag == ValueTag::Invalid) {
        original_bases = Value::tuple(bases->items);
      }
      Value mro_entries;
      std::string attr_error;
      if (!attribute_get(base, "__mro_entries__", mro_entries, attr_error)) {
        error = "bases must be classes";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      Value replacement;
      if (!runtime_call_callable(runtime, mro_entries, &original_bases, 1, replacement, error)) {
        return false;
      }
      auto* replacement_tuple = value_as_tuple(replacement);
      if (replacement_tuple == nullptr) {
        error = "__mro_entries__ must return a tuple";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      for (const auto& replacement_base : replacement_tuple->items) {
        if (value_as_class(replacement_base) == nullptr) {
          error = "__mro_entries__ returned a non-class base";
          runtime.raise_class_error("TypeError", error);
          return false;
        }
        resolved_bases.push_back(replacement_base);
      }
    }
  }
  return true;
}

bool builtin_resolve_class_bases(Runtime& runtime, const Value* args, uint32_t argc,
                                 Value& out, std::string& error, void*) {
  if (argc != 1) {
    error = "__xlang3_resolve_bases__ expected one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  std::vector<Value> resolved_bases;
  if (!resolve_class_bases(runtime, value_as_tuple(args[0]), resolved_bases, error)) return false;
  out = Value::tuple(std::move(resolved_bases));
  return true;
}

bool builtin_select_metaclass(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "__xlang3_select_metaclass__ expected bases";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* bases = value_as_tuple(args[0]);
  if (bases == nullptr) {
    error = "__xlang3_select_metaclass__ bases must be a tuple";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const auto* type_type = runtime.find_builtin("type");
  if (type_type == nullptr) {
    error = "type is not initialized";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  value_assign_fast(out, *type_type);
  for (const auto& base : bases->items) {
    auto* base_class = value_as_class(base);
    if (base_class == nullptr) {
      error = "metaclass bases must be classes";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    if (!choose_compatible_metaclass(out, base_class->metaclass, error)) {
      runtime.raise_class_error("TypeError", error);
      return false;
    }
  }
  return true;
}

bool builtin_type_prepare(
    Runtime&,
    const Value*,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 2 || argc > 3) {
    error = "type.__prepare__ expected name and bases";
    return false;
  }
  out = Value::dict_reserved(0);
  return true;
}

bool builtin_type_prepare_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg*,
    uint32_t,
    Value& out,
    std::string& error,
    void* user_data) {
  return builtin_type_prepare(runtime, args, argc, out, error, user_data);
}

bool builtin_type_init(Runtime& runtime, const Value*, uint32_t argc, Value& out, std::string& error, void*) {
  if (argc != 1 && argc != 4) {
    error = "type.__init__ expected class or class, name, bases, and namespace";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  value_set_none(out);
  return true;
}

bool builtin_type_init_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg*,
    uint32_t,
    Value& out,
    std::string& error,
    void* user_data) {
  return builtin_type_init(runtime, args, argc, out, error, user_data);
}

bool builtin_type_instancecheck(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "type.__instancecheck__ expected class and instance";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value actual_type;
  if (!runtime_type_of_value(runtime, args[1], actual_type)) {
    value_set_bool(out, false);
    return true;
  }
  auto* expected = value_as_class(args[0]);
  auto* actual = value_as_class(actual_type);
  if (expected == nullptr || actual == nullptr) {
    value_set_bool(out, false);
    return true;
  }
  value_set_bool(out, class_is_subclass(actual, expected));
  return true;
}

bool builtin_type_subclasscheck(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "type.__subclasscheck__ expected class and subclass";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* expected = value_as_class(args[0]);
  auto* actual = value_as_class(args[1]);
  if (expected == nullptr || actual == nullptr) {
    value_set_bool(out, false);
    return true;
  }
  value_set_bool(out, class_is_subclass(actual, expected));
  return true;
}

bool builtin_bool_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1 || argc > 2 || value_as_class(args[0]) == nullptr) {
    error = "bool.__new__ expected class and optional value";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  bool truth = false;
  if (argc == 2 && !runtime_truthy(runtime, args[1], truth, error)) return false;
  value_set_bool(out, truth);
  return true;
}

bool builtin_bool_and(Runtime&, const Value* args, uint32_t argc, Value& out, std::string& error, void*) {
  if (argc != 2) {
    error = "bool.__and__ expected one argument";
    return false;
  }
  return value_bit_and(args[0], args[1], out, error);
}

bool builtin_type_or(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "type.__or__ expected one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value left;
  Value right;
  value_assign_fast(left, args[0]);
  value_assign_fast(right, args[1]);
  const Value* none_type = runtime.find_builtin("NoneType");
  if (none_type != nullptr) {
    if (left.tag == ValueTag::None) {
      value_assign_fast(left, *none_type);
    }
    if (right.tag == ValueTag::None) {
      value_assign_fast(right, *none_type);
    }
  }
  if (!value_bit_or(left, right, out, error)) {
    if (const Value* not_implemented = runtime.find_builtin("NotImplemented")) {
      value_assign_fast(out, *not_implemented);
      error.clear();
      return true;
    }
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return true;
}

bool builtin_type_call(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1 || value_as_class(args[0]) == nullptr) {
    error = "type.__call__ expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  static const std::vector<std::pair<std::string, Value>> no_keywords;
  return runtime_construct_class_kw(
      runtime, args[0], args + 1, argc - 1, no_keywords, out, error);
}

bool builtin_type_call_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1 || value_as_class(args[0]) == nullptr) {
    error = "type.__call__ expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  std::vector<std::pair<std::string, Value>> keyword_values;
  keyword_values.reserve(kwargc);
  for (uint32_t i = 0; i < kwargc; ++i) {
    if (kwargs[i].name == nullptr || kwargs[i].value == nullptr) {
      error = "type.__call__ received an invalid keyword argument";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    keyword_values.emplace_back(kwargs[i].name, *kwargs[i].value);
  }
  return runtime_construct_class_kw(
      runtime, args[0], args + 1, argc - 1, keyword_values, out, error);
}

bool builtin_type_annotations_get(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "type.__annotations__ getter expected a class";
    return false;
  }
  auto* klass = value_as_class(args[0]);
  if (klass == nullptr) {
    error = "type.__annotations__ getter expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto module_it = klass->attrs.find("__module__");
  if (module_it != klass->attrs.end()) {
    if (auto* module_name = value_as_string(module_it->second)) {
      if (string_object_to_string(*module_name) == "builtins") {
        error = "type object '" + klass->name + "' has no attribute '__annotations__'";
        runtime.raise_class_error("AttributeError", error);
        return false;
      }
    }
  }
  return object_get_class_annotations(runtime, args[0], out, error);
}

bool builtin_type_mro_get(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1 || value_as_class(args[0]) == nullptr) {
    error = "type.__mro__ getter expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return object_get_attr(args[0], "__mro__", out, error);
}

bool builtin_type_mro(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1 || value_as_class(args[0]) == nullptr) {
    error = "type.mro() expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value mro_tuple;
  if (!object_get_attr(args[0], "__mro__", mro_tuple, error)) {
    return false;
  }
  auto* tuple = value_as_tuple(mro_tuple);
  if (tuple == nullptr) {
    error = "type.mro() internal __mro__ is not a tuple";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  out = Value::list(tuple->items);
  return true;
}

bool builtin_type_dict_get(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1 || value_as_class(args[0]) == nullptr) {
    error = "type.__dict__ getter expected a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return object_get_attr(args[0], "__dict__", out, error);
}

bool builtin_mappingproxy_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "mappingproxy() expected mapping";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_as_class(args[0]) == nullptr) {
    error = "mappingproxy.__new__ first argument must be a class";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (!mapping_is_mapping(args[1])) {
    error = "mappingproxy() argument must be a mapping";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = mapping_proxy(args[1]);
  return true;
}

bool builtin_uninstantiable_iterator_new(
    Runtime& runtime,
    const Value*,
    uint32_t,
    Value&,
    std::string& error,
    void*) {
  error = "cannot create 'iterator' instances";
  runtime.raise_class_error("TypeError", error);
  return false;
}

bool builtin_functional_iterator_iter(Runtime& runtime, const Value* args, uint32_t argc,
                                      Value& out, std::string& error, void*) {
  if (argc != 1) {
    error = "iterator.__iter__ expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  value_assign_fast(out, args[0]);
  return true;
}

bool builtin_frozenset_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 1 || argc > 2) {
    error = "frozenset.__new__ expected a class and optional iterable";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* klass = value_as_class(args[0]);
  if (klass == nullptr || !class_has_builtin_base_name(klass, "frozenset")) {
    error = "frozenset.__new__ first argument must be a frozenset type";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  std::vector<Value> items;
  if (argc == 2 && !runtime_collect_iterable(runtime, args[1], items, error))
    return false;
  for (const auto& item : items) {
    size_t hash = 0;
    if (!runtime_value_hash_key(runtime, item, hash, error)) return false;
  }
  Value storage = Value::frozenset(std::move(items));
  const Value* builtin_frozenset = runtime.find_builtin("frozenset");
  if (builtin_frozenset != nullptr &&
      builtin_frozenset->tag == args[0].tag &&
      builtin_frozenset->as.obj == args[0].as.obj) {
    value_assign_fast(out, storage);
    return true;
  }
  out = Value::instance(args[0]);
  auto* instance = value_as_instance(out);
  if (instance == nullptr) {
    error = "frozenset.__new__ could not allocate frozenset subclass";
    return false;
  }
  value_assign_fast(instance->sequence_storage, storage);
  return true;
}

bool builtin_functional_iterator_next(Runtime& runtime, const Value* args, uint32_t argc,
                                      Value& out, std::string& error, void*) {
  if (argc != 1) {
    error = "iterator.__next__ expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value iterator = args[0];
  bool done = false;
  if (!sequence_iter_next(iterator, done, out, error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (done) {
    error.clear();
    runtime.raise_class_error("StopIteration", error);
    return false;
  }
  return true;
}

void register_builtin_type(Runtime& runtime, const char* name, const Value& object_base) {
  Value metaclass = Value::invalid();
  if (const auto* type_type = runtime.find_builtin("type")) {
    value_assign_fast(metaclass, *type_type);
  }
  Value builtin_type = Value::class_object(
      name,
      {{"__module__", Value::string("builtins")}, {"__qualname__", Value::string(name)}},
      object_base,
      {},
      std::move(metaclass));
  if (std::string_view(name) == "iterator") {
    std::string ignored;
    object_set_attr(builtin_type, "__xlang3_final_type__", Value::boolean(true), ignored);
    object_set_attr(
        builtin_type,
        "__new__",
        Value::static_method(runtime.make_native_function("iterator.__new__", builtin_uninstantiable_iterator_new)),
        ignored);
  }
  runtime.register_builtin(name, std::move(builtin_type));
}

bool builtin_async_generator_awaitable_await(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "async_generator_awaitable.__await__ expected self";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  value_assign_fast(out, args[0]);
  return true;
}

bool builtin_object_init(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    if (argc > 1) {
      if (auto* instance = value_as_instance(args[0])) {
        if (auto* klass = value_as_class(instance->klass)) {
          if (class_has_builtin_base_name(klass, "str") ||
              class_has_builtin_base_name(klass, "bytes") ||
              class_has_builtin_base_name(klass, "int") ||
              class_has_builtin_base_name(klass, "float") ||
              class_has_builtin_base_name(klass, "tuple") ||
              class_has_builtin_base_name(klass, "frozenset")) {
            value_set_none(out);
            return true;
          }
          Value new_attr;
          std::string new_error;
          if (object_lookup_class_attr(instance->klass, "__new__", new_attr, new_error)) {
            if (auto* method = value_as_static_method(new_attr)) {
              value_assign_fast(new_attr, method->function);
            }
            if (value_as_function(new_attr) != nullptr) {
              value_set_none(out);
              return true;
            }
            if (auto* native = value_as_native_function(new_attr)) {
              if (native->name != "object.__new__") {
                value_set_none(out);
                return true;
              }
            }
          }
        }
      }
    }
    error = "object.__init__ expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  value_set_none(out);
  return true;
}

bool builtin_object_init_subclass(Runtime&, const Value*, uint32_t argc, Value& out, std::string& error, void*) {
  if (argc != 1) {
    error = "object.__init_subclass__ expected class";
    return false;
  }
  value_set_none(out);
  return true;
}

bool builtin_object_init_subclass_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg*,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void* user_data) {
  if (kwargc != 0) {
    Value qualname;
    std::string ignored;
    std::string class_name = "object";
    if (argc != 0 && object_get_attr(args[0], "__qualname__", qualname, ignored)) {
      if (auto* text = value_as_string(qualname))
        class_name = string_object_to_string(*text);
    }
    error = class_name + ".__init_subclass__() takes no keyword arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return builtin_object_init_subclass(runtime, args, argc, out, error, user_data);
}

bool builtin_object_subclasshook(
    Runtime& runtime,
    const Value*,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "object.__subclasshook__() takes exactly one argument (" +
            std::to_string(argc > 0 ? argc - 1 : 0) + " given)";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const Value* not_implemented = runtime.find_builtin("NotImplemented");
  if (not_implemented == nullptr) {
    error = "NotImplemented is unavailable";
    return false;
  }
  value_assign_fast(out, *not_implemented);
  return true;
}

bool builtin_int_new_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void* user_data) {
  if (kwargc == 0) return builtin_int_new(runtime, args, argc, out, error, user_data);
  if (kwargc != 1 || kwargs[0].name == nullptr || kwargs[0].value == nullptr ||
      std::string_view(kwargs[0].name) != "base") {
    error = "int.__new__() got an unexpected keyword argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (argc >= 3) {
    error = "int.__new__() got multiple values for argument 'base'";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  std::vector<Value> positional;
  positional.reserve(argc + 1);
  for (uint32_t i = 0; i < argc; ++i) positional.push_back(args[i]);
  positional.push_back(*kwargs[0].value);
  return builtin_int_new(
      runtime, positional.data(), static_cast<uint32_t>(positional.size()), out, error, user_data);
}

bool builtin_object_repr(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "object.__repr__ expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = noninterned_string_value(value_to_repr(args[0]));
  return true;
}

bool builtin_object_str(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "object.__str__ expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value repr_method;
  std::string attr_error;
  if (attribute_get(args[0], "__repr__", repr_method, attr_error)) {
    Value result;
    if (!runtime_call_callable(runtime, repr_method, nullptr, 0, result, error)) {
      return false;
    }
    if (value_as_string(result) == nullptr) {
      error = "__repr__ returned non-string";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    out = result;
    return true;
  }
  out = noninterned_string_value(value_to_repr(args[0]));
  return true;
}

bool descriptor_init_common(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    const char* type_name) {
  if (argc != 2) {
    error = std::string(type_name) + ".__init__ expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value self;
  value_assign_fast(self, args[0]);
  if (!object_set_attr(self, "__func__", args[1], error) ||
      !object_set_attr(self, "__wrapped__", args[1], error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  value_set_none(out);
  return true;
}

bool descriptor_init_common_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    const char* type_name) {
  if (argc < 1 || argc > 2) {
    error = std::string(type_name) + ".__init__ expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const Value* callable = argc == 2 ? &args[1] : nullptr;
  for (uint32_t i = 0; i < kwargc; ++i) {
    const std::string_view name = kwargs[i].name != nullptr ? std::string_view(kwargs[i].name) : std::string_view();
    if (name != "callable") {
      error = std::string(type_name) + ".__init__ got an unexpected keyword argument";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    if (callable != nullptr) {
      error = std::string(type_name) + ".__init__ got multiple values for argument 'callable'";
      runtime.raise_class_error("TypeError", error);
      return false;
    }
    callable = kwargs[i].value;
  }
  if (callable == nullptr) {
    error = std::string(type_name) + ".__init__ expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value init_args[] = {args[0], *callable};
  return descriptor_init_common(runtime, init_args, 2, out, error, type_name);
}

bool builtin_classmethod_init(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  return descriptor_init_common(runtime, args, argc, out, error, "classmethod");
}

bool builtin_classmethod_init_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void*) {
  return descriptor_init_common_kw(runtime, args, argc, kwargs, kwargc, out, error, "classmethod");
}

bool builtin_staticmethod_init(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  return descriptor_init_common(runtime, args, argc, out, error, "staticmethod");
}

bool builtin_staticmethod_init_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void*) {
  return descriptor_init_common_kw(runtime, args, argc, kwargs, kwargc, out, error, "staticmethod");
}

bool builtin_object_eq(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "object.__eq__ expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_is(args[0], args[1])) {
    value_set_bool(out, true);
    return true;
  }
  const Value* not_implemented = runtime.find_builtin("NotImplemented");
  if (not_implemented == nullptr) {
    error = "NotImplemented is unavailable";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  value_assign_fast(out, *not_implemented);
  return true;
}

bool builtin_object_ne(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "object.__ne__ expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  if (value_is(args[0], args[1])) {
    value_set_bool(out, false);
    return true;
  }
  const Value* not_implemented = runtime.find_builtin("NotImplemented");
  if (not_implemented == nullptr) {
    error = "NotImplemented is unavailable";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  value_assign_fast(out, *not_implemented);
  return true;
}

bool builtin_object_order(
    Runtime& runtime,
    const Value*,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "object comparison expected 1 argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const Value* not_implemented = runtime.find_builtin("NotImplemented");
  if (not_implemented == nullptr) {
    error = "NotImplemented is unavailable";
    runtime.raise_class_error("RuntimeError", error);
    return false;
  }
  value_assign_fast(out, *not_implemented);
  return true;
}

bool builtin_object_hash(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "object.__hash__ expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  size_t hash = 0;
  if (!value_hash_key(args[0], hash, error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::int64(static_cast<int64_t>(hash));
  return true;
}

bool builtin_object_dir(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "__dir__ expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }

  std::set<std::string> names{"__class__"};
  const auto add_class_names = [&](const ClassObject* root, bool class_object) {
    std::vector<const ClassObject*> pending{root};
    std::set<const ClassObject*> visited;
    while (!pending.empty()) {
      const ClassObject* current = pending.back();
      pending.pop_back();
      if (current == nullptr || !visited.insert(current).second) {
        continue;
      }
      for (const auto& attr : current->attrs) {
        if (!class_object && attr.first == "__qualname__") continue;
        names.insert(attr.first);
      }
      for (const auto& slot : current->instance_slot_names) {
        names.insert(slot);
      }
      for (const auto& base : current->bases) {
        if (auto* base_class = value_as_class(base)) {
          pending.push_back(base_class);
        }
      }
    }
  };

  if (auto* instance = value_as_instance(args[0])) {
    for (const auto& attr : instance->attrs) {
      if (attr.first == "#__dict__") {
        if (auto* dict = value_as_dict(attr.second)) {
          for (const auto& entry : dict->entries) {
            if (auto* key = value_as_string(entry.first))
              names.insert(string_object_to_string(*key));
          }
        }
      } else if (attr.first.empty() || attr.first[0] != '#') {
        names.insert(attr.first);
      }
    }
    if (auto* dict = value_as_dict(instance->mapping_storage)) {
      for (const auto& entry : dict->entries) {
        if (auto* key = value_as_string(entry.first))
          names.insert(string_object_to_string(*key));
      }
    }
    add_class_names(value_as_class(instance->klass), false);
    if (names.find("__text_signature__") != names.end()) {
      Value text_signature;
      std::string ignored;
      if (!object_get_attr(args[0], "__text_signature__", text_signature, ignored)) {
        names.erase("__text_signature__");
      }
    }
  } else if (auto* klass = value_as_class(args[0])) {
    add_class_names(klass, true);
  } else if (auto* module = value_as_module(args[0])) {
    for (const auto& attr : module->name_to_slot) {
      if (attr.second < module->slots.size() && module->slots[attr.second].tag != ValueTag::Invalid) {
        names.insert(attr.first);
      }
    }
    names.insert("__name__");
  } else {
    Value type;
    if (runtime_type_of_value(runtime, args[0], type)) {
      add_class_names(value_as_class(type), false);
    }
  }

  std::vector<Value> result;
  result.reserve(names.size());
  for (const auto& name : names) {
    result.push_back(Value::string(name));
  }
  out = Value::list(std::move(result));
  return true;
}

bool builtin_object_getattribute(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "object.__getattribute__ expected 2 arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* name = value_as_string(args[1]);
  if (name == nullptr) {
    error = "attribute name must be string";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const std::string attribute_name = string_object_to_string(*name);
  if (auto* instance = value_as_instance(args[0])) {
    Value descriptor;
    std::string descriptor_error;
    if (object_get_class_attr_for_instance(
            args[0], attribute_name, descriptor, descriptor_error) &&
        object_value_has_descriptor_get(descriptor)) {
      bool has_direct_attribute = false;
      if (auto* klass = value_as_class(instance->klass)) {
        const auto slot = klass->instance_slot_indices.find(attribute_name);
        has_direct_attribute = slot != klass->instance_slot_indices.end() &&
            slot->second < instance_slot_count(instance) &&
            instance_slot_at(instance, slot->second).tag != ValueTag::Invalid;
      }
      Value direct;
      std::string ignored;
      if (!has_direct_attribute &&
          value_as_dict(instance_attribute_storage(*instance)) != nullptr)
        has_direct_attribute = mapping_get_string_item(
            instance_attribute_storage(*instance), attribute_name,
            direct, ignored);
      if (!has_direct_attribute) {
        for (const auto& attr : instance->attrs) {
          if (attr.first == attribute_name) {
            has_direct_attribute = true;
            break;
          }
        }
      }
      if (object_value_is_data_descriptor(descriptor) ||
          !has_direct_attribute) {
        Value get_method;
        if (!attribute_get(descriptor, "__get__", get_method, error))
          return false;
        Value get_args[2] = {args[0], instance->klass};
        return runtime_call_callable(
            runtime, get_method, get_args, 2, out, error);
      }
    }
  }
  if (!attribute_get(args[0], attribute_name, out, error)) {
    runtime.raise_class_error("AttributeError", error);
    return false;
  }
  // object.__getattribute__ is itself responsible for applying descriptors.
  // The VM normally performs this step after a raw attribute lookup, but a
  // Python override can call object.__getattribute__ (or a builtin base
  // implementation such as tuple.__getattribute__) directly.
  if (auto* property = value_as_property(out)) {
    if (property->fget.tag == ValueTag::None ||
        property->fget.tag == ValueTag::Invalid) {
      error = "unreadable attribute";
      runtime.raise_class_error("AttributeError", error);
      return false;
    }
    Value descriptor_result;
    if (!runtime_call_callable(
            runtime, property->fget, args, 1, descriptor_result, error)) {
      return false;
    }
    out = std::move(descriptor_result);
  }
  return true;
}

bool builtin_object_init_kw(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    const NativeKeywordArg* kwargs,
    uint32_t kwargc,
    Value& out,
    std::string& error,
    void* user_data) {
  if (kwargc == 0)
    return builtin_object_init(runtime, args, argc, out, error, user_data);
  if (argc == 0 || kwargs == nullptr || kwargs[0].value == nullptr) {
    error = "object.__init__ expected self";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  std::vector<Value> effective_args;
  effective_args.reserve(static_cast<size_t>(argc) + 1);
  for (uint32_t index = 0; index < argc; ++index)
    effective_args.push_back(args[index]);
  effective_args.push_back(*kwargs[0].value);
  return builtin_object_init(runtime, effective_args.data(),
                             static_cast<uint32_t>(effective_args.size()), out,
                             error, user_data);
}

bool builtin_object_setattr(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 3) {
    error = "object.__setattr__ expected 3 arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* name = value_as_string(args[1]);
  if (name == nullptr) {
    error = "attribute name must be string";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value target = args[0];
  Value descriptor;
  std::string descriptor_error;
  const bool descriptor_found = object_get_class_attr_for_instance(
      target, string_object_to_string(*name), descriptor, descriptor_error);
  if (descriptor_found) {
    Value setter;
    if (attribute_get(descriptor, "__set__", setter, descriptor_error)) {
      Value setter_args[2] = {target, args[2]};
      if (!runtime_call_callable(runtime, setter, setter_args, 2, out, error)) {
        return false;
      }
      value_set_none(out);
      return true;
    }
  }
  if (!object_set_attr(target, string_object_to_string(*name), args[2], error)) {
    error = "object.__setattr__ target " + value_to_string(args[0]) + ": " + error;
    runtime.raise_class_error("AttributeError", error);
    return false;
  }
  value_set_none(out);
  return true;
}

bool builtin_object_delattr(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2) {
    error = "object.__delattr__ expected 2 arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* name = value_as_string(args[1]);
  if (name == nullptr) {
    error = "attribute name must be string";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value target = args[0];
  Value descriptor;
  std::string descriptor_error;
  if (object_get_class_attr_for_instance(target, string_object_to_string(*name), descriptor, descriptor_error)) {
    Value deleter;
    if (attribute_get(descriptor, "__delete__", deleter, descriptor_error)) {
      if (!runtime_call_callable(runtime, deleter, &target, 1, out, error)) {
        return false;
      }
      value_set_none(out);
      return true;
    }
  }
  if (!object_delete_attr(target, string_object_to_string(*name), error)) {
    runtime.raise_class_error("AttributeError", error);
    return false;
  }
  value_set_none(out);
  return true;
}

bool builtin_generic_alias_new(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc == 4 && value_as_string(args[1]) != nullptr && value_as_tuple(args[2]) != nullptr &&
      type_new_namespace_dict(args[3]) != nullptr) {
    auto* bases = value_as_tuple(args[2]);
    std::vector<Value> resolved_bases;
    resolved_bases.reserve(bases->items.size());
    for (const auto& base : bases->items) {
      if (auto* alias = value_as_generic_alias(base)) {
        resolved_bases.push_back(alias->origin);
      } else {
        resolved_bases.push_back(base);
      }
    }
    Value metaclass;
    if (const auto* type_value = runtime.find_builtin("type")) {
      value_assign_fast(metaclass, *type_value);
    } else {
      value_assign_fast(metaclass, args[0]);
    }
    Value resolved_args[] = {metaclass, args[1], Value::tuple(std::move(resolved_bases)), args[3]};
    return builtin_type_new(runtime, resolved_args, 4, out, error, nullptr);
  }
  if (argc != 3) {
    error = "GenericAlias expected origin and args";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value alias_args;
  if (value_as_tuple(args[2]) != nullptr) {
    value_assign_fast(alias_args, args[2]);
  } else {
    alias_args = Value::tuple({args[2]});
  }
  out = Value::generic_alias(args[1], std::move(alias_args));
  if (auto* alias = value_as_generic_alias(out)) {
    if (auto* requested_class = value_as_class(args[0]);
        requested_class != nullptr && requested_class->name != "GenericAlias") {
      value_assign_fast(alias->klass, args[0]);
    }
  }
  return true;
}

bool builtin_async_generator_awaitable_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void* data) {
  const char* method_name = static_cast<const char*>(data);
  if (argc == 0 || value_as_async_generator_awaitable(args[0]) == nullptr) {
    error = std::string("async_generator_awaitable.") + method_name + " expected self";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value method;
  if (!generator_get_method(args[0], method_name, method)) {
    error = std::string("async_generator_awaitable has no method ") + method_name;
    runtime.raise_class_error("AttributeError", error);
    return false;
  }
  return runtime_call_callable(runtime, method, args + 1, argc - 1, out, error);
}

bool builtin_tuple_hash(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "tuple.__hash__ expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value tuple_value;
  if (value_as_tuple(args[0]) != nullptr) {
    tuple_value = args[0];
  } else if (!object_get_attr(args[0], "__xlang3_tuple_value__",
                              tuple_value, error) ||
             value_as_tuple(tuple_value) == nullptr) {
    error = "descriptor '__hash__' requires a 'tuple' object";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  size_t hash = 0;
  if (!runtime_value_hash_key(runtime, tuple_value, hash, error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::int64(static_cast<int64_t>(hash));
  return true;
}

bool builtin_str_hash(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "str.__hash__ expected no arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value string_value;
  if (value_as_string(args[0]) != nullptr) {
    string_value = args[0];
  } else if (!object_get_attr(args[0], "__xlang3_string_value__",
                              string_value, error) ||
             value_as_string(string_value) == nullptr) {
    error = "descriptor '__hash__' requires a 'str' object";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  size_t hash = 0;
  if (!value_hash_key(string_value, hash, error)) {
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = Value::int64(static_cast<int64_t>(hash));
  return true;
}

bool builtin_class_getitem(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 2 || value_as_class(args[0]) == nullptr) {
    error = "__class_getitem__ expects a class and one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value parameters;
  if (value_as_tuple(args[1]) != nullptr) {
    value_assign_fast(parameters, args[1]);
  } else {
    parameters = Value::tuple({args[1]});
  }
  out = Value::generic_alias(args[0], std::move(parameters));
  return true;
}

} // namespace

bool runtime_type_of_value(Runtime& runtime, const Value& value, Value& out) {
  switch (value.tag) {
    case ValueTag::None:
      if (const auto* type = find_builtin_type(runtime, "NoneType")) {
        value_assign_fast(out, *type);
        return true;
      }
      break;
    case ValueTag::Bool:
      if (const auto* type = find_builtin_type(runtime, "bool")) {
        value_assign_fast(out, *type);
        return true;
      }
      break;
    case ValueTag::Int64:
      if (const auto* type = find_builtin_type(runtime, "int")) {
        value_assign_fast(out, *type);
        return true;
      }
      break;
    case ValueTag::Double:
      if (const auto* type = find_builtin_type(runtime, "float")) {
        value_assign_fast(out, *type);
        return true;
      }
      break;
    case ValueTag::Object: {
      if (value.as.obj == nullptr) {
        break;
      }
      if (auto* instance = value_as_instance(value)) {
        value_assign_fast(out, instance->klass);
        return true;
      }
      if (auto* module = value_as_module(value);
          module != nullptr && value_as_class(module->klass) != nullptr) {
        value_assign_fast(out, module->klass);
        return true;
      }
      if (value.as.obj->kind == ObjectKind::File) {
        auto* file = reinterpret_cast<FileObject*>(value.as.obj);
        if (value_as_class(file->klass) != nullptr) {
          value_assign_fast(out, file->klass);
          return true;
        }
      }
      if (auto* alias = value_as_generic_alias(value); alias != nullptr && alias->is_union) {
        if (const auto* union_type = find_builtin_type(runtime, "Union")) {
          value_assign_fast(out, *union_type);
          return true;
        }
      }
      if (auto* alias = value_as_generic_alias(value);
          alias != nullptr && value_as_class(alias->klass) != nullptr) {
        value_assign_fast(out, alias->klass);
        return true;
      }
      if (auto* klass = value_as_class(value)) {
        if (klass->metaclass.tag != ValueTag::Invalid) {
          value_assign_fast(out, klass->metaclass);
          return true;
        }
      }
      const char* functional_iterator_type = nullptr;
      switch (value.as.obj->kind) {
        case ObjectKind::EnumerateIterator: functional_iterator_type = "__xlang3_enumerate_type__"; break;
        case ObjectKind::ZipIterator: functional_iterator_type = "__xlang3_zip_type__"; break;
        case ObjectKind::MapIterator: functional_iterator_type = "__xlang3_map_type__"; break;
        case ObjectKind::FilterIterator: functional_iterator_type = "__xlang3_filter_type__"; break;
        default: break;
      }
      if (functional_iterator_type != nullptr) {
        if (const auto* type = runtime.find_builtin(functional_iterator_type)) {
          value_assign_fast(out, *type);
          return true;
        }
      }
      if (value.as.obj->kind == ObjectKind::ProtocolIterator) {
        auto* iterator = reinterpret_cast<ProtocolIteratorObject*>(value.as.obj);
        if (auto* inner = value_as_instance(iterator->iterator)) {
          value_assign_fast(out, inner->klass);
          return true;
        }
      }
      const char* type_name = builtin_type_name_for_kind(value.as.obj->kind);
      if (auto* native = value_as_native_function(value)) {
        if (native->bind_as_descriptor) {
          const auto dot = native->name.rfind('.');
          const std::string_view method_name = dot == std::string::npos
              ? std::string_view(native->name)
              : std::string_view(native->name).substr(dot + 1);
          const bool wrapper_descriptor =
              method_name.size() >= 4 && method_name.substr(0, 2) == "__" &&
              method_name.substr(method_name.size() - 2) == "__" &&
              method_name != "__instancecheck__" && method_name != "__subclasscheck__";
          type_name = wrapper_descriptor
              ? "wrapper_descriptor"
              : "method_descriptor";
        } else {
          type_name = "builtin_function_or_method";
        }
      }
      if (auto* method = value_as_class_method(value)) {
        if (value_as_native_function(method->function) != nullptr) {
          type_name = "classmethod_descriptor";
        }
      }
      if (auto* bound = value_as_bound_method(value)) {
        if (auto* native = value_as_native_function(bound->function)) {
          const auto dot = native->name.rfind('.');
          const std::string_view method_name = dot == std::string::npos
              ? std::string_view(native->name)
              : std::string_view(native->name).substr(dot + 1);
          const bool method_wrapper =
              method_name.size() >= 4 && method_name.substr(0, 2) == "__" &&
              method_name.substr(method_name.size() - 2) == "__" &&
              method_name != "__instancecheck__" && method_name != "__subclasscheck__";
          type_name = method_wrapper
              ? "method-wrapper"
              : "builtin_function_or_method";
        }
      }
      if (auto* generator = value_as_generator(value)) {
        type_name = generator->is_coroutine ? "coroutine" : (generator->is_async ? "async_generator" : "generator");
      }
      if (value.as.obj->kind == ObjectKind::Set) {
        if (auto* set = value_as_set(value); set != nullptr && set->frozen) {
          type_name = "frozenset";
        }
      }
      if (const auto* type = find_builtin_type(runtime, type_name)) {
        if (value_as_class(*type) != nullptr) {
          value_assign_fast(out, *type);
          return true;
        }
      }
      break;
    }
    case ValueTag::Invalid:
      break;
  }
  if (const auto* object_type = find_builtin_type(runtime, "object")) {
    value_assign_fast(out, *object_type);
    return true;
  }
  return false;
}

bool builtin_function_descriptor_get(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc < 2 || argc > 3 || value_as_function(args[0]) == nullptr) {
    error = "descriptor '__get__' requires a function object";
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

bool builtin_native_descriptor_get(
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

bool builtin_descriptor_instance_payload(
    const Value& value,
    std::string_view builtin_base_name,
    Value& out) {
  auto* instance = value_as_instance(value);
  auto* klass = instance == nullptr ? nullptr : value_as_class(instance->klass);
  if (klass == nullptr || !class_has_builtin_base_name(klass, builtin_base_name)) {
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

bool builtin_numeric_repr(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1) {
    error = "numeric __repr__ expected one argument";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  Value numeric = args[0];
  if (value_as_instance(numeric) != nullptr) {
    Value stored;
    std::string ignored;
    if ((object_get_attr(numeric, "__xlang3_int_value__", stored, ignored) ||
         object_get_attr(numeric, "__xlang3_float_value__", stored, ignored) ||
         object_get_attr(numeric, "_value_", stored, ignored)) &&
        (stored.tag == ValueTag::Int64 || stored.tag == ValueTag::Double ||
         value_as_bigint(stored) != nullptr)) {
      numeric = std::move(stored);
    }
  }
  if (numeric.tag != ValueTag::Int64 && numeric.tag != ValueTag::Double &&
      value_as_bigint(numeric) == nullptr) {
    error = "numeric descriptor requires a number";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  out = noninterned_string_value(value_to_repr(numeric));
  return true;
}

bool builtin_descriptor_method_proxy(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void* user_data) {
  if (argc < 1 || user_data == nullptr) {
    error = "descriptor method requires a descriptor";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const std::string_view method_name(static_cast<const char*>(user_data));
  if (method_name == "__get__") {
    Value function;
    if (builtin_descriptor_instance_payload(args[0], "staticmethod", function)) {
      if (argc < 2 || argc > 3) {
        error = "staticmethod.__get__ expected an instance and optional owner";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      value_assign_fast(out, function);
      return true;
    }
    if (builtin_descriptor_instance_payload(args[0], "classmethod", function)) {
      if (argc < 2 || argc > 3) {
        error = "classmethod.__get__ expected an instance and optional owner";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      Value owner;
      if (argc == 3 && args[2].tag != ValueTag::None) {
        value_assign_fast(owner, args[2]);
      } else if (!runtime_type_of_value(runtime, args[1], owner)) {
        error = "classmethod.__get__ could not resolve owner";
        runtime.raise_class_error("TypeError", error);
        return false;
      }
      out = Value::bound_method(std::move(owner), std::move(function));
      return true;
    }
  }
  Value method;
  if (!object_get_attr(args[0], std::string(method_name), method, error)) {
    return false;
  }
  return runtime_call_callable(runtime, method, args + 1, argc - 1, out, error);
}

bool builtin_float_getformat(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1 || value_as_string(args[0]) == nullptr) {
    error = "float.__getformat__() argument 1 must be str";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  const std::string kind = string_object_to_string(*value_as_string(args[0]));
  if (kind != "double" && kind != "float") {
    error = "__getformat__() argument 1 must be 'double' or 'float'";
    runtime.raise_class_error("ValueError", error);
    return false;
  }
  out = Value::string("IEEE, little-endian");
  return true;
}

bool builtin_is_native_object_identity_compare(const NativeFunctionObject& native) noexcept {
  return native.callback == builtin_object_eq || native.callback == builtin_object_ne;
}


namespace {
struct FloatFromHexState {
  Value float_type;
  Value string_type;
};

bool builtin_float_fromhex(Runtime& runtime, const Value* args, uint32_t argc,
                           Value& out, std::string& error, void* data) {
  auto* state = static_cast<FloatFromHexState*>(data);
  auto fail = [&](const char* type, const char* message) {
    error = message;
    runtime.raise_class_error(type, error);
    return false;
  };
  auto* owner = argc > 0 ? value_as_class(args[0]) : nullptr;
  if (state == nullptr || argc != 2 || owner == nullptr ||
      !class_is_subclass(owner, value_as_class(state->float_type)))
    return fail("TypeError", "float.fromhex() requires one string argument");

  auto* text = value_as_string(args[1]);
  if (text == nullptr) {
    auto* instance = value_as_instance(args[1]);
    if (instance != nullptr && class_is_subclass(value_as_class(instance->klass),
                                                value_as_class(state->string_type))) {
      // A Unicode subclass contributes its stored string, without invoking
      // an overridden __str__ or __getattribute__ conversion hook.
      for (const auto& item : instance->attrs) {
        if (item.first == "__xlang3_string_value__") {
          text = value_as_string(item.second);
          break;
        }
      }
    }
  }
  if (text == nullptr) return fail("TypeError", "fromhex() argument must be str");
  std::string_view input = string_object_view(*text);
  auto whitespace = [](char ch) {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
  };
  while (!input.empty() && whitespace(input.front())) input.remove_prefix(1);
  while (!input.empty() && whitespace(input.back())) input.remove_suffix(1);
  size_t position = 0;
  const bool negative = !input.empty() && input.front() == '-';
  if (!input.empty() && (input.front() == '-' || input.front() == '+')) ++position;
  std::string special(input.substr(position));
  for (char& ch : special) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
  double number = 0.0;
  if (special == "inf" || special == "infinity") {
    number = std::copysign(std::numeric_limits<double>::infinity(), negative ? -1.0 : 1.0);
  } else if (special == "nan") {
    number = std::copysign(std::numeric_limits<double>::quiet_NaN(), negative ? -1.0 : 1.0);
  } else {
    if (position + 1 < input.size() && input[position] == '0' &&
        (input[position + 1] == 'x' || input[position + 1] == 'X')) position += 2;
    const size_t first_digit = position;
    auto hexadecimal = [](char ch) {
      return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
    };
    size_t digits = 0;
    while (position < input.size() && hexadecimal(input[position])) { ++position; ++digits; }
    if (position < input.size() && input[position] == '.') {
      ++position;
      while (position < input.size() && hexadecimal(input[position])) { ++position; ++digits; }
    }
    bool exponent = false;
    if (position < input.size() && (input[position] == 'p' || input[position] == 'P')) {
      exponent = true;
      ++position;
      if (position < input.size() && (input[position] == '+' || input[position] == '-')) ++position;
      const size_t start = position;
      while (position < input.size() && input[position] >= '0' && input[position] <= '9') ++position;
      if (position == start) return fail("ValueError", "invalid hexadecimal floating-point string");
    }
    if (digits == 0 || position != input.size())
      return fail("ValueError", "invalid hexadecimal floating-point string");
    std::string token = negative ? "-0x" : "0x";
    token.append(input.substr(first_digit));
    if (!exponent) token += "p0";
    char* end = nullptr;
    const int saved_errno = errno;
#ifdef _WIN32
    _locale_t locale = _create_locale(LC_NUMERIC, "C");
    if (locale == nullptr) return fail("MemoryError", "unable to create float conversion locale");
    number = _strtod_l(token.c_str(), &end, locale);
    _free_locale(locale);
#else
    locale_t locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
    if (locale == nullptr) return fail("MemoryError", "unable to create float conversion locale");
    number = strtod_l(token.c_str(), &end, locale);
    freelocale(locale);
#endif
    errno = saved_errno;
    if (end != token.c_str() + token.size())
      return fail("ValueError", "invalid hexadecimal floating-point string");
    if (std::isinf(number))
      return fail("OverflowError", "hexadecimal value too large to represent as a float");
  }
  Value parsed = Value::number(number);
  if (value_is(args[0], state->float_type)) {
    value_assign_fast(out, parsed);
    return true;
  }
  return runtime_call_callable(runtime, args[0], &parsed, 1, out, error);
}

bool builtin_float_fromhex_kw(Runtime& runtime, const Value* args, uint32_t argc,
                              const NativeKeywordArg*, uint32_t kwargc,
                              Value& out, std::string& error, void* data) {
  if (kwargc != 0) {
    error = "float.fromhex() takes no keyword arguments";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  return builtin_float_fromhex(runtime, args, argc, out, error, data);
}
} // namespace

void register_object_type_builtins(Runtime& runtime) {
  std::vector<std::pair<std::string, Value>> object_attrs;
  object_attrs.push_back({"__module__", Value::string("builtins")});
  object_attrs.push_back({"__qualname__", Value::string("object")});
  object_attrs.push_back({"__type_params__", Value::tuple({})});
  object_attrs.push_back({"__text_signature__", Value::string("()")});
  Value object_new = Value::native_function(
      0, "object.__new__", builtin_object_new, nullptr, nullptr,
      builtin_variadic_fast_adapter<builtin_object_new, 4>, false,
      builtin_object_new_kw);
  builtin_method_set_text_signature(object_new, "($type, *args, **kwargs)");
  object_attrs.push_back({"__new__", std::move(object_new)});
  Value object_init = runtime.make_native_function(
      "object.__init__", builtin_object_init, nullptr, nullptr,
      builtin_variadic_fast_adapter<builtin_object_init, 4>, false,
      builtin_object_init_kw);
  builtin_method_set_text_signature(object_init, "($self, /, *args, **kwargs)");
  object_attrs.push_back({"__init__", std::move(object_init)});
  object_attrs.push_back({"__init_subclass__", Value::class_method(runtime.make_native_function(
                                                "object.__init_subclass__",
                                                builtin_object_init_subclass,
                                                nullptr,
                                                nullptr,
                           nullptr,
                           false,
                                                builtin_object_init_subclass_kw))});
  object_attrs.push_back({"__subclasshook__", Value::class_method(Value::native_function(
                                               0, "object.__subclasshook__", builtin_object_subclasshook))});
  object_attrs.push_back({"__eq__", Value::native_function(0, "object.__eq__", builtin_object_eq)});
  object_attrs.push_back({"__ne__", Value::native_function(0, "object.__ne__", builtin_object_ne)});
  object_attrs.push_back({"__lt__", Value::native_function(0, "object.__lt__", builtin_object_order)});
  object_attrs.push_back({"__le__", Value::native_function(0, "object.__le__", builtin_object_order)});
  object_attrs.push_back({"__gt__", Value::native_function(0, "object.__gt__", builtin_object_order)});
  object_attrs.push_back({"__ge__", Value::native_function(0, "object.__ge__", builtin_object_order)});
  object_attrs.push_back({"__hash__", Value::native_function(0, "object.__hash__", builtin_object_hash)});
  object_attrs.push_back({"__repr__", Value::native_function(0, "object.__repr__", builtin_object_repr)});
  object_attrs.push_back({"__str__", Value::native_function(0, "object.__str__", builtin_object_str)});
  object_attrs.push_back({"__format__", Value::native_function(0, "object.__format__", builtin_object_format)});
  object_attrs.push_back({"__dir__", Value::native_function(0, "object.__dir__", builtin_object_dir)});
  object_attrs.push_back({"__reduce__", Value::native_function(0, "object.__reduce__", builtin_object_reduce)});
  object_attrs.push_back({"__reduce_ex__", Value::native_function(0, "object.__reduce_ex__", builtin_object_reduce_ex)});
  object_attrs.push_back({"__getstate__", Value::native_function(0, "object.__getstate__", builtin_object_getstate)});
  // inspect.getattr_static repeatedly calls object.__getattribute__(obj,
  // "__dict__"); keep this ordinary positional builtin call stack-backed.
  object_attrs.push_back({"__getattribute__", Value::native_function(
      0, "object.__getattribute__", builtin_object_getattribute, nullptr,
      nullptr, builtin_fast_adapter<builtin_object_getattribute, 2>)});
  object_attrs.push_back({"__setattr__", Value::native_function(
      0, "object.__setattr__", builtin_object_setattr, nullptr, nullptr,
      builtin_fast_adapter<builtin_object_setattr, 3>, true)});
  object_attrs.push_back({"__delattr__", Value::native_function(0, "object.__delattr__", builtin_object_delattr)});
  Value object_type = Value::class_object("object", std::move(object_attrs));
  runtime.register_builtin("object", object_type);

  Value type_mro_descriptor = slot_descriptor("type", "__mro__", 0);
  Value type_dict_descriptor = slot_descriptor("type", "__dict__", 1);
  Value type_annotations_descriptor = slot_descriptor("type", "__annotations__", 2);
  Value type_type = Value::class_object(
      "type",
      {
          {"__module__", Value::string("builtins")},
          {"__qualname__", Value::string("type")},
          {"__new__", Value::native_function(
                          0,
                          "type.__new__",
                          builtin_type_new,
                          nullptr,
                          nullptr,
                          builtin_fast_adapter<builtin_type_new, 4>,
                          false,
                          builtin_type_new_kw)},
          {"__init__", Value::native_function(
                             0,
                             "type.__init__",
                             builtin_type_init,
                             nullptr,
                             nullptr,
                              nullptr,
                              false,
                              builtin_type_init_kw)},
          {"__instancecheck__", Value::native_function(0, "type.__instancecheck__", builtin_type_instancecheck)},
          {"__subclasscheck__", Value::native_function(0, "type.__subclasscheck__", builtin_type_subclasscheck)},
          {"__subclasses__", Value::native_function(
                                0, "type.__subclasses__", builtin_object_subclasses,
                                nullptr, nullptr, nullptr, true)},
          {"__dir__", Value::native_function(0, "type.__dir__", builtin_object_dir)},
          {"mro", Value::native_function(0, "type.mro", builtin_type_mro)},
          {"__prepare__", Value::native_function(
                              0,
                              "type.__prepare__",
                              builtin_type_prepare,
                              nullptr,
                              nullptr,
                              builtin_fast_adapter<builtin_type_prepare, 3>,
                              true,
                              builtin_type_prepare_kw)},
          {"__mro__", type_mro_descriptor},
          {"__dict__", type_dict_descriptor},
          {"__annotations__", type_annotations_descriptor},
      },
      object_type);
  if (auto* object_class = value_as_class(object_type)) {
    value_assign_fast(object_class->metaclass, type_type);
  }
  if (auto* type_class = value_as_class(type_type)) {
    value_assign_fast(type_class->metaclass, type_type);
    Value type_or = Value::native_function(0, "type.__or__", builtin_type_or);
    builtin_method_set_text_signature(type_or, "($self, value, /)");
    type_class->attrs["__or__"] = std::move(type_or);
    Value type_ror = Value::native_function(0, "type.__ror__", builtin_type_or);
    builtin_method_set_text_signature(type_ror, "($self, value, /)");
    type_class->attrs["__ror__"] = std::move(type_ror);
    Value type_call = Value::native_function(
        0, "type.__call__", builtin_type_call, nullptr, nullptr, nullptr, false, builtin_type_call_kw);
    builtin_method_set_text_signature(type_call, "($self, /, *args, **kwargs)");
    type_class->attrs["__call__"] = std::move(type_call);
    builtin_method_set_text_signature(type_class->attrs["__subclasscheck__"], "($self, subclass, /)");
    slot_descriptor_set_owner_class(type_class->attrs["__mro__"], type_type);
    slot_descriptor_set_owner_class(type_class->attrs["__dict__"], type_type);
    slot_descriptor_set_owner_class(type_class->attrs["__annotations__"], type_type);
    // Any later write to type.__instancecheck__ or type.__subclasscheck__
    // advances the class version and returns generic hook dispatch to the
    // observable path. While unchanged, those exact builtin hooks are just
    // native MRO checks and need no repeated descriptor lookup/call.
    type_class->builtin_type_check_version = type_class->version;
  }
  runtime.register_builtin("type", type_type);
  // Keep keyword literals immediate in the VM, but expose their canonical
  // values for Python code that enumerates the builtin namespace (for example
  // AST template symbol maps). This adds no lookup to literal evaluation.
  runtime.register_builtin("None", Value::none());
  runtime.register_builtin("False", Value::boolean(false));
  runtime.register_builtin("True", Value::boolean(true));
  runtime.register_builtin("__debug__", Value::boolean(true));
  runtime.register_builtin(
      "__xlang3_build_class_from_namespace__",
      runtime.make_native_function(
          "__xlang3_build_class_from_namespace__",
          builtin_build_class_from_namespace,
          nullptr,
          nullptr,
          builtin_fast_adapter<builtin_build_class_from_namespace, 6>,
          true,
          builtin_build_class_from_namespace_kw));
  runtime.register_builtin(
      "__xlang3_resolve_bases__",
      runtime.make_native_function(
          "__xlang3_resolve_bases__",
          builtin_resolve_class_bases,
          nullptr,
          nullptr,
          builtin_fast_adapter<builtin_resolve_class_bases, 1>,
          true));
  runtime.register_builtin(
      "__xlang3_select_metaclass__",
      runtime.make_native_function(
          "__xlang3_select_metaclass__",
          builtin_select_metaclass,
          nullptr,
          nullptr,
          builtin_fast_adapter<builtin_select_metaclass, 1>,
          true));

  register_builtin_type(runtime, "NoneType", object_type);
  register_builtin_type(runtime, "int", object_type);
  if (const auto* int_value = runtime.find_builtin("int")) {
    if (auto* int_class = value_as_class(*int_value)) {
      int_class->allow_instance_dict = false;
      int_class->allow_weakref = false;
      int_class->attrs["__new__"] = Value::static_method(Value::native_function(
          0,
          "int.__new__",
          builtin_int_new,
          nullptr,
          nullptr,
          builtin_fast_adapter<builtin_int_new, 3>,
          true,
          builtin_int_new_kw));
      int_install_class_methods(runtime, *int_class);
      int_class->attrs["__repr__"] = Value::native_function(
          0, "int.__repr__", builtin_numeric_repr, nullptr, nullptr,
          builtin_fast_adapter<builtin_numeric_repr, 1>);
      int_class->attrs["__str__"] = Value::native_function(
          0, "int.__str__", builtin_numeric_repr, nullptr, nullptr,
          builtin_fast_adapter<builtin_numeric_repr, 1>);
      int_class->version = next_class_version_tag();
    }
  }
  const Value* int_type = runtime.find_builtin("int");
  register_builtin_type(runtime, "bool", int_type != nullptr ? *int_type : object_type);
  if (const auto* bool_value = runtime.find_builtin("bool")) {
    if (auto* bool_class = value_as_class(*bool_value)) {
      Value bool_new = Value::native_function(0, "bool.__new__", builtin_bool_new);
      builtin_method_set_text_signature(bool_new, "($type, object=False, /)");
      bool_class->attrs["__new__"] = Value::static_method(std::move(bool_new));
      bool_class->attrs["__text_signature__"] =
          Value::string("(object=False, /)");
      bool_class->attrs["__and__"] = Value::native_function(0, "bool.__and__", builtin_bool_and);
      bool_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "float", object_type);
  if (const auto* float_value = runtime.find_builtin("float")) {
    if (auto* float_class = value_as_class(*float_value)) {
      float_class->attrs["__text_signature__"] = Value::string("(x=0, /)");
      float_class->attrs["__getformat__"] = Value::native_function(0, "float.__getformat__", builtin_float_getformat);
      float_class->attrs["__repr__"] = Value::native_function(0, "float.__repr__", builtin_numeric_repr);
      float_class->attrs["__str__"] = Value::native_function(0, "float.__str__", builtin_numeric_repr);
      float_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "complex", object_type);
  if (const auto* complex_value = runtime.find_builtin("complex")) {
    if (auto* complex_class = value_as_class(*complex_value)) {
      complex_class->attrs["__new__"] = Value::static_method(
          Value::native_function(0, "complex.__new__", builtin_complex_new));
      complex_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "str", object_type);
  if (const auto* str_value = runtime.find_builtin("str")) {
    if (auto* str_class = value_as_class(*str_value)) {
      str_class->attrs["__new__"] = Value::native_function(0, "str.__new__", builtin_str_new);
      str_class->attrs["__getnewargs__"] =
          Value::native_function(0, "str.__getnewargs__", builtin_str_getnewargs);
      str_class->attrs["__hash__"] =
          Value::native_function(0, "str.__hash__", builtin_str_hash);
      string_install_class_methods(runtime, *str_class);
    }
  }
  register_builtin_type(runtime, "bytes", object_type);
  if (const auto* bytes_value = runtime.find_builtin("bytes")) {
    if (auto* bytes_class = value_as_class(*bytes_value)) {
      bytes_class->attrs["__new__"] = Value::native_function(
          0, "bytes.__new__", builtin_bytes_new);
      bytes_class->attrs["__repr__"] = Value::native_function(
          0, "bytes.__repr__", builtin_bytes_repr);
      bytes_class->attrs["__str__"] = Value::native_function(
          0, "bytes.__str__", builtin_bytes_repr);
      bytes_install_class_methods(runtime, *bytes_class);
    }
  }
  register_builtin_type(runtime, "bytearray", object_type);
  if (const auto* bytearray_value = runtime.find_builtin("bytearray")) {
    if (auto* bytearray_class = value_as_class(*bytearray_value)) {
      bytes_install_class_methods(runtime, *bytearray_class);
    }
  }
  register_builtin_type(runtime, "memoryview", object_type);
  register_builtin_type(runtime, "slice", object_type);
  register_builtin_type(runtime, "tuple", object_type);
  if (auto* tuple_class = value_as_class(*runtime.find_builtin("tuple"))) {
    tuple_class->attrs["__new__"] = Value::native_function(0, "tuple.__new__", builtin_tuple_new);
    tuple_class->attrs["__hash__"] = Value::native_function(0, "tuple.__hash__", builtin_tuple_hash);
    tuple_install_class_methods(runtime, *tuple_class);
  }
  register_builtin_type(runtime, "list", object_type);
  if (const auto* list_value = runtime.find_builtin("list")) {
    if (auto* list_class = value_as_class(*list_value)) {
      list_class->attrs["__text_signature__"] =
          Value::string("(iterable=(), /)");
      list_class->attrs["__init__"] = runtime.make_native_function("list.__init__", builtin_list_init);
      list_install_class_methods(runtime, *list_class);
    }
  }
  if (const auto* list_value = runtime.find_builtin("list")) {
    if (auto* list_class = value_as_class(*list_value)) {
      list_class->attrs["__hash__"] = Value::none();
      list_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "dict", object_type);
  if (const auto* dict_value = runtime.find_builtin("dict")) {
    if (auto* dict_class = value_as_class(*dict_value)) {
      dict_class->attrs["__init__"] =
          runtime.make_native_function(
              "dict.__init__", builtin_dict_init, nullptr, nullptr,
              builtin_variadic_fast_adapter<builtin_dict_init, 3>, false,
              builtin_dict_init_kw);
      dict_class->attrs["fromkeys"] = make_dict_fromkeys_classmethod();
      dict_class->attrs["__hash__"] = Value::none();
      dict_install_class_methods(runtime, *dict_class);
      dict_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "dict_keys", object_type);
  register_builtin_type(runtime, "dict_values", object_type);
  register_builtin_type(runtime, "dict_items", object_type);
  for (const char* name : {"dict_keys", "dict_items"}) {
    if (const auto* view_value = runtime.find_builtin(name)) {
      if (auto* view_class = value_as_class(*view_value)) {
        dict_install_view_class_methods(runtime, *view_class);
      }
    }
  }
  register_builtin_type(runtime, "mappingproxy", object_type);
  if (const auto* mappingproxy_value = runtime.find_builtin("mappingproxy")) {
    if (auto* mappingproxy_class = value_as_class(*mappingproxy_value)) {
      mappingproxy_class->attrs["__new__"] = Value::native_function(0, "mappingproxy.__new__", builtin_mappingproxy_new);
      mappingproxy_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "set", object_type);
  if (const auto* set_value = runtime.find_builtin("set")) {
    if (auto* set_class = value_as_class(*set_value)) {
      set_class->attrs["__hash__"] = Value::none();
      set_install_class_methods(runtime, *set_class);
      set_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "frozenset", object_type);
  if (const auto* frozenset_value = runtime.find_builtin("frozenset")) {
    if (auto* frozenset_class = value_as_class(*frozenset_value)) {
      frozenset_class->attrs["__new__"] = Value::native_function(
          0, "frozenset.__new__", builtin_frozenset_new);
      frozenset_install_class_methods(runtime, *frozenset_class);
    }
  }
  const auto install_concrete_repr = [&](const char* type_name) {
    const Value* type_value = runtime.find_builtin(type_name);
    auto* type_class = type_value == nullptr ? nullptr : value_as_class(*type_value);
    if (type_class == nullptr) return;
    // Native method tables already installed concrete slots such as str's
    // __repr__. Keep their payload-aware implementation: an object fallback
    // makes string-subclass keys produce invalid generated Python literals.
    // Decide once at bootstrap rather than adding checks to every repr call.
    if (type_class->attrs.find("__repr__") != type_class->attrs.end()) return;
    type_class->attrs["__repr__"] = Value::native_function(
        0, std::string(type_name) + ".__repr__", builtin_object_repr);
    type_class->version = next_class_version_tag();
  };
  for (const char* type_name : {
           "str", "bytearray", "tuple", "list", "dict",
           "mappingproxy", "set", "frozenset"}) {
    install_concrete_repr(type_name);
  }
  register_builtin_type(runtime, "range", object_type);
  register_builtin_type(runtime, "iterator", object_type);
  register_builtin_type(runtime, "enumerate", object_type);
  register_builtin_type(runtime, "zip", object_type);
  register_builtin_type(runtime, "map", object_type);
  register_builtin_type(runtime, "filter", object_type);
  for (const char* type_name : {"enumerate", "zip", "map", "filter"}) {
    if (const auto* type_value = runtime.find_builtin(type_name)) {
      runtime.register_builtin(std::string("__xlang3_") + type_name + "_type__", *type_value);
      if (auto* iterator_class = value_as_class(*type_value)) {
        iterator_class->attrs["__iter__"] = runtime.make_native_function(
            std::string(type_name) + ".__iter__", builtin_functional_iterator_iter);
        iterator_class->attrs["__next__"] = runtime.make_native_function(
            std::string(type_name) + ".__next__", builtin_functional_iterator_next);
        iterator_class->version = next_class_version_tag();
      }
    }
  }
  for (const char* name : {"list", "dict", "tuple", "set", "frozenset", "memoryview"}) {
    if (const auto* type_value = runtime.find_builtin(name)) {
      if (auto* type_class = value_as_class(*type_value)) {
        type_class->attrs["__class_getitem__"] = Value::class_method(
            Value::native_function(0, std::string(name) + ".__class_getitem__",
                                   builtin_class_getitem));
        type_class->version = next_class_version_tag();
      }
    }
  }
  register_builtin_type(runtime, "generator", object_type);
  register_builtin_type(runtime, "async_generator_awaitable", object_type);
  if (const auto* awaitable_value = runtime.find_builtin("async_generator_awaitable")) {
    if (auto* awaitable_class = value_as_class(*awaitable_value)) {
      awaitable_class->attrs["__await__"] =
          runtime.make_native_function("async_generator_awaitable.__await__", builtin_async_generator_awaitable_await);
      awaitable_class->attrs["__iter__"] =
          runtime.make_native_function("async_generator_awaitable.__iter__", builtin_async_generator_awaitable_await);
      for (const char* method_name : {"send", "throw", "close"}) {
        awaitable_class->attrs[method_name] = runtime.make_native_function(
            std::string("async_generator_awaitable.") + method_name,
            builtin_async_generator_awaitable_method,
            const_cast<char*>(method_name));
      }
      awaitable_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "module", object_type);
  if (const auto* module_value = runtime.find_builtin("module")) {
    if (auto* module_class = value_as_class(*module_value)) {
      module_class->attrs["__new__"] = Value::native_function(0, "module.__new__", builtin_module_new);
      module_class->attrs["__init__"] = Value::native_function(0, "module.__init__", builtin_module_init);
      module_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "function", object_type);
  if (const auto* function_value = runtime.find_builtin("function")) {
    if (auto* function_class = value_as_class(*function_value)) {
      function_class->attrs["__code__"] = slot_descriptor("function", "__code__", 0);
      function_class->attrs["__globals__"] = slot_descriptor("function", "__globals__", 1);
      function_class->attrs["__get__"] = Value::native_function(
          0, "function.__get__", builtin_function_descriptor_get,
          nullptr, nullptr, nullptr, false, nullptr, false);
      function_class->has_descriptors = true;
      function_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "builtin_function_or_method", object_type);
  register_builtin_type(runtime, "wrapper_descriptor", object_type);
  if (const auto* descriptor_value = runtime.find_builtin("wrapper_descriptor")) {
    if (auto* descriptor_class = value_as_class(*descriptor_value)) {
      descriptor_class->attrs["__get__"] = Value::native_function(
          0, "wrapper_descriptor.__get__", builtin_native_descriptor_get);
      descriptor_class->has_descriptors = true;
      descriptor_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "method_descriptor", object_type);
  if (const auto* descriptor_value = runtime.find_builtin("method_descriptor")) {
    if (auto* descriptor_class = value_as_class(*descriptor_value)) {
      descriptor_class->attrs["__get__"] = Value::native_function(
          0, "method_descriptor.__get__", builtin_native_descriptor_get);
      descriptor_class->has_descriptors = true;
      descriptor_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "classmethod_descriptor", object_type);
  if (const auto* descriptor_value = runtime.find_builtin("classmethod_descriptor")) {
    if (auto* descriptor_class = value_as_class(*descriptor_value)) {
      descriptor_class->attrs["__get__"] = runtime.make_native_function(
          "classmethod_descriptor.__get__", builtin_descriptor_method_proxy, const_cast<char*>("__get__"));
      descriptor_class->has_descriptors = true;
      descriptor_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "method-wrapper", object_type);
  register_builtin_type(runtime, "method", object_type);
  if (const auto* method_value = runtime.find_builtin("method")) {
    if (auto* method_class = value_as_class(*method_value)) {
      method_class->attrs["__new__"] = Value::native_function(0, "method.__new__", builtin_method_new);
      method_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "member_descriptor", object_type);
  if (const auto* descriptor_value = runtime.find_builtin("member_descriptor")) {
    if (auto* descriptor_class = value_as_class(*descriptor_value)) {
      descriptor_class->attrs["__get__"] = runtime.make_native_function(
          "member_descriptor.__get__", builtin_descriptor_method_proxy, const_cast<char*>("__get__"), nullptr,
          builtin_fast_adapter<builtin_descriptor_method_proxy, 3>, true);
      descriptor_class->attrs["__set__"] = runtime.make_native_function(
          "member_descriptor.__set__", builtin_descriptor_method_proxy, const_cast<char*>("__set__"), nullptr,
          builtin_fast_adapter<builtin_descriptor_method_proxy, 3>, true);
      descriptor_class->attrs["__delete__"] = runtime.make_native_function(
          "member_descriptor.__delete__", builtin_descriptor_method_proxy, const_cast<char*>("__delete__"), nullptr,
          builtin_fast_adapter<builtin_descriptor_method_proxy, 2>, true);
      descriptor_class->has_descriptors = true;
      descriptor_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "property", object_type);
  if (const auto* property_value = runtime.find_builtin("property")) {
    if (auto* property_class = value_as_class(*property_value)) {
      property_install_class_methods(runtime, *property_class);
    }
  }
  register_builtin_type(runtime, "classmethod", object_type);
  register_builtin_type(runtime, "staticmethod", object_type);
  if (const auto* classmethod_value = runtime.find_builtin("classmethod")) {
    if (auto* classmethod_class = value_as_class(*classmethod_value)) {
      classmethod_class->attrs["__text_signature__"] = Value::string("(function, /)");
      classmethod_class->attrs["__init__"] = runtime.make_native_function(
          "classmethod.__init__", builtin_classmethod_init, nullptr, nullptr, nullptr, false, builtin_classmethod_init_kw);
      classmethod_class->attrs["__get__"] = runtime.make_native_function(
          "classmethod.__get__", builtin_descriptor_method_proxy, const_cast<char*>("__get__"));
      classmethod_class->version = next_class_version_tag();
    }
  }
  if (const auto* staticmethod_value = runtime.find_builtin("staticmethod")) {
    if (auto* staticmethod_class = value_as_class(*staticmethod_value)) {
      staticmethod_class->attrs["__text_signature__"] = Value::string("(function, /)");
      staticmethod_class->attrs["__init__"] = runtime.make_native_function(
          "staticmethod.__init__", builtin_staticmethod_init, nullptr, nullptr, nullptr, false, builtin_staticmethod_init_kw);
      staticmethod_class->attrs["__get__"] = runtime.make_native_function(
          "staticmethod.__get__", builtin_descriptor_method_proxy, const_cast<char*>("__get__"));
      staticmethod_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "code", object_type);
  if (const auto* code_value = runtime.find_builtin("code")) {
    if (auto* code_class = value_as_class(*code_value)) {
      static constexpr const char* code_members[] = {
          "co_argcount", "co_posonlyargcount", "co_kwonlyargcount", "co_nlocals",
          "co_stacksize", "co_flags", "co_code", "co_consts", "co_names",
          "co_varnames", "co_filename", "co_name", "co_qualname", "co_firstlineno",
          "co_linetable", "co_exceptiontable", "co_freevars", "co_cellvars"};
      for (uint32_t i = 0; i < std::size(code_members); ++i) {
        code_class->attrs[code_members[i]] = slot_descriptor("code", code_members[i], i);
      }
      code_class->has_descriptors = true;
      code_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "frame", object_type);
  if (const auto* frame_value = runtime.find_builtin("frame")) {
    if (auto* frame_class = value_as_class(*frame_value)) {
      frame_class->attrs["f_locals"] = slot_descriptor("frame", "f_locals", 0);
      frame_class->attrs["f_globals"] = slot_descriptor("frame", "f_globals", 1);
      frame_class->attrs["f_code"] = slot_descriptor("frame", "f_code", 2);
      frame_class->attrs["f_back"] = slot_descriptor("frame", "f_back", 3);
      frame_class->has_descriptors = true;
      frame_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "coroutine", object_type);
  register_builtin_type(runtime, "async_generator", object_type);
  register_builtin_type(runtime, "traceback", object_type);
  if (const auto* traceback_value = runtime.find_builtin("traceback")) {
    if (auto* traceback_class = value_as_class(*traceback_value)) {
      traceback_class->attrs["__new__"] =
          Value::native_function(0, "traceback.__new__", builtin_traceback_new);
      traceback_class->attrs["__init__"] =
          Value::native_function(0, "traceback.__init__", builtin_traceback_init);
      traceback_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "cell", object_type);
  register_builtin_type(runtime, "file", object_type);
  if (const auto* file_value = runtime.find_builtin("file")) {
    if (auto* file_class = value_as_class(*file_value)) {
      file_class->attrs["name"] = slot_descriptor("file", "name", 0);
      file_class->attrs["mode"] = slot_descriptor("file", "mode", 1);
      file_class->attrs["closed"] = slot_descriptor("file", "closed", 2);
      file_class->attrs["encoding"] = slot_descriptor("file", "encoding", 3);
      file_class->attrs["errors"] = slot_descriptor("file", "errors", 4);
      file_class->attrs["newlines"] = slot_descriptor("file", "newlines", 5);
      for (auto& attr : file_class->attrs) {
        slot_descriptor_set_owner_class(attr.second, *file_value);
      }
      file_class->has_descriptors = true;
      file_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "GenericAlias", object_type);
  if (const auto* generic_alias_value = runtime.find_builtin("GenericAlias")) {
    if (auto* generic_alias_class = value_as_class(*generic_alias_value)) {
      generic_alias_class->attrs["__module__"] = Value::string("types");
      generic_alias_class->attrs["__new__"] = Value::native_function(0, "types.GenericAlias.__new__", builtin_generic_alias_new);
      generic_alias_class->version = next_class_version_tag();
    }
  }
  register_builtin_type(runtime, "type_parameter", object_type);
  register_builtin_type(runtime, "ellipsis", object_type);
  if (const auto* ellipsis_type = runtime.find_builtin("ellipsis")) {
    if (auto* ellipsis_class = value_as_class(*ellipsis_type)) {
      ellipsis_class->attrs["__reduce__"] = runtime.make_native_function(
          "ellipsis.__reduce__", builtin_singleton_reduce, const_cast<char*>("Ellipsis"));
      ellipsis_class->version = next_class_version_tag();
    }
    Value ellipsis = Value::instance(*ellipsis_type);
    std::string ignored;
    object_set_attr(ellipsis, "__xlang3_string_value__", Value::string("Ellipsis"), ignored);
    runtime.register_builtin("Ellipsis", std::move(ellipsis));
  }
  register_builtin_type(runtime, "NotImplementedType", object_type);
  if (const auto* not_implemented_type = runtime.find_builtin("NotImplementedType")) {
    if (auto* not_implemented_class = value_as_class(*not_implemented_type)) {
      not_implemented_class->attrs["__reduce__"] = runtime.make_native_function(
          "NotImplementedType.__reduce__",
          builtin_singleton_reduce,
          const_cast<char*>("NotImplemented"));
      not_implemented_class->version = next_class_version_tag();
    }
    Value not_implemented = Value::instance(*not_implemented_type);
    std::string ignored;
    object_set_attr(not_implemented, "__xlang3_string_value__", Value::string("NotImplemented"), ignored);
    runtime.register_builtin("NotImplemented", std::move(not_implemented));
  }

  // Retain canonical types for saved descriptors even if builtins are rebound.
  const Value* float_type = runtime.find_builtin("float");
  const Value* string_type = runtime.find_builtin("str");
  if (float_type != nullptr && string_type != nullptr) {
    if (auto* klass = value_as_class(*float_type)) {
      auto* state = new FloatFromHexState;
      value_assign_fast(state->float_type, *float_type);
      value_assign_fast(state->string_type, *string_type);
      runtime.register_native_package_cleanup(state, [](void* data) {
        delete static_cast<FloatFromHexState*>(data);
      });
      Value method = runtime.make_native_function("float.fromhex", builtin_float_fromhex, state,
          nullptr, nullptr, false, builtin_float_fromhex_kw);
      builtin_method_set_text_signature(method, "($type, string, /)");
      klass->attrs["fromhex"] = Value::class_method(std::move(method));
      klass->version = next_class_version_tag();
    }
  }

  runtime.register_native_builtin("id", builtin_id, builtin_fast_adapter<builtin_id, 1>);
  runtime.register_native_builtin(
      "isinstance", builtin_isinstance, builtin_class_check_fast<false>);
  runtime.register_native_builtin(
      "issubclass", builtin_issubclass, builtin_class_check_fast<true>);
  runtime.register_native_builtin("__xlang3_match_sequence__", builtin_match_sequence);
  runtime.register_native_builtin("__xlang3_match_mapping__", builtin_match_mapping);
}

} // namespace xlang3
