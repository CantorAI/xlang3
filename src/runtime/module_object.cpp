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
#include "xlang3/module_object.h"

#include "xlang3/perf_counters.h"
#include "xlang3/runtime.h"
#include "xlang3/functional_iterators.h"
#include "xlang3/attribute.h"
#include "xlang3/mapping.h"
#include "xlang3/object_model.h"
#include "xlang3/sequence.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <set>

#if !defined(XLANG3_EMBEDDED)
#include <filesystem>
#endif

namespace xlang3 {

namespace {

bool missing_lookup_diagnostics_enabled() {
  static const bool enabled = std::getenv("XLANG3_DIAG_MISSING_LOOKUPS") != nullptr;
  return enabled;
}

bool is_expected_import_probe_attr(const std::string& name) {
  return name == "__path__" || name == "__file__" || name == "__annotations__";
}

template <typename T>
T* allocate_module_object(ObjectKind kind) {
  auto* obj = new T();
  obj->header.kind = kind;
  obj->header.refcnt = 1;
  // A module gets a process-wide version before the collector can expose it.
  obj->version = next_class_version_tag();
  xlang_perf_count_object_alloc(kind);
  gc_track_object(&obj->header);
  return obj;
}

#if !defined(XLANG3_EMBEDDED)
std::filesystem::path module_relative_source_path(const std::string& name) {
  std::filesystem::path path;
  size_t start = 0;
  for (;;) {
    const size_t dot = name.find('.', start);
    const auto part = name.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
    if (!part.empty()) {
      path /= part;
    }
    if (dot == std::string::npos) {
      break;
    }
    start = dot + 1;
  }
  path += ".py";
  return path;
}

std::string native_module_source_file(Runtime& runtime, const std::string& name) {
  const auto relative_file = module_relative_source_path(name);
  for (const auto& root : runtime.import_roots()) {
    const auto candidate = root / relative_file;
    std::error_code ec;
    if (std::filesystem::is_regular_file(candidate, ec)) {
      return candidate.generic_string();
    }
    auto package_path = root;
    size_t start = 0;
    for (;;) {
      const size_t dot = name.find('.', start);
      const auto part = name.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
      if (!part.empty()) {
        package_path /= part;
      }
      if (dot == std::string::npos) {
        break;
      }
      start = dot + 1;
    }
    const auto package_init = package_path / "__init__.py";
    if (std::filesystem::is_regular_file(package_init, ec)) {
      return package_init.generic_string();
    }
  }
  return {};
}
#endif

std::string module_package_name(const std::string& name) {
  const size_t dot = name.rfind('.');
  return dot == std::string::npos ? std::string() : name.substr(0, dot);
}

bool module_dir_method(
    Runtime& runtime,
    const Value* args,
    uint32_t argc,
    Value& out,
    std::string& error,
    void*) {
  if (argc != 1 || value_as_module(args[0]) == nullptr) {
    error = "module.__dir__ expected a module";
    runtime.raise_class_error("TypeError", error);
    return false;
  }
  auto* module = value_as_module(args[0]);
  std::set<std::string> names{"__name__"};
  for (const auto& attr : module->name_to_slot) {
    if (attr.second < module->slots.size() && module->slots[attr.second].tag != ValueTag::Invalid) {
      names.insert(attr.first);
    }
  }
  std::vector<Value> values;
  values.reserve(names.size());
  for (const auto& name : names) {
    values.push_back(Value::string(name));
  }
  out = Value::list(std::move(values));
  return true;
}

} // namespace

Value Value::module(std::string name) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_module_object<ModuleObject>(ObjectKind::Module);
  obj->name = std::move(name);
  v.as.obj = &obj->header;
  return v;
}

void module_sync_namespace_dict(ModuleObject& module) {
  auto* dict = value_as_dict(module.namespace_dict);
  if (dict == nullptr) return;
  for (auto& entry : dict->entries) {
    value_set_invalid(entry.first);
    value_set_invalid(entry.second);
  }
  dict->entries.clear();
  dict->entries.reserve(module.name_to_slot.size() + module.extra_globals.size() + 1);
  const auto name_slot = module.name_to_slot.find("__name__");
  if (module.implicit_name || (name_slot != module.name_to_slot.end() &&
      name_slot->second < module.slots.size() && module.slots[name_slot->second].tag != ValueTag::Invalid)) {
    dict->entries.push_back({Value::string("__name__"), Value::string(module.name)});
  }
  std::vector<std::pair<std::string, uint32_t>> names;
  names.reserve(module.name_to_slot.size());
  for (const auto& item : module.name_to_slot) {
    if (item.first != "__name__" && !item.first.empty() && item.first[0] != '#' &&
        item.second < module.slots.size() && module.slots[item.second].tag != ValueTag::Invalid) {
      names.push_back(item);
    }
  }
  std::sort(names.begin(), names.end(), [](const auto& lhs, const auto& rhs) { return lhs.second < rhs.second; });
  for (const auto& item : names) {
    dict->entries.push_back({Value::string(item.first), module.slots[item.second]});
  }
  for (const auto& entry : module.extra_globals) dict->entries.push_back(entry);
  dict->integer_index.clear();
  dict->string_index.clear();
  dict->indexed_entry_count = static_cast<size_t>(-1);
  dict->index_has_other_keys = false;
  dict->index_has_non_string_keys = false;
}

Value module_namespace_dict(const Value& object) {
  auto* module = value_as_module(object);
  if (module == nullptr) {
    // Dynamic code frames retain a dict directly. Exposing their namespace
    // must preserve identity rather than manufacture an empty module dict.
    if (mapping_is_dict(object)) return object;
    return Value::dict({});
  }
  if (value_as_dict(module->namespace_dict) == nullptr) {
    module->namespace_dict = Value::dict({});
    value_as_dict(module->namespace_dict)->backing_module = module;
    module_sync_namespace_dict(*module);
  }
  Value result;
  value_assign_fast(result, module->namespace_dict);
  return result;
}

namespace {

void module_update_namespace_entry(
    ModuleObject& module,
    const std::string& name,
    const Value& value) {
  auto* dict = value_as_dict(module.namespace_dict);
  if (dict == nullptr) return;
  dict->backing_module = nullptr;
  Value key = Value::string(name);
  std::string ignored;
  (void)mapping_set_item(module.namespace_dict, key, value, ignored);
  dict->backing_module = &module;
}

void module_delete_namespace_entry(ModuleObject& module, const std::string& name) {
  auto* dict = value_as_dict(module.namespace_dict);
  if (dict == nullptr) return;
  dict->backing_module = nullptr;
  Value key = Value::string(name);
  std::string ignored;
  (void)mapping_delete_item(module.namespace_dict, key, ignored);
  dict->backing_module = &module;
}

} // namespace

void module_release_object(Object* object) {
  if (object->kind == ObjectKind::Module) {
    auto* module = reinterpret_cast<ModuleObject*>(object);
    if (auto* dict = value_as_dict(module->namespace_dict)) dict->backing_module = nullptr;
    delete module;
  }
}

std::string module_to_string(const Value& value) {
  auto* module = value_as_module(value);
  if (module == nullptr) {
    return "<module>";
  }
  Value file;
  std::string ignored;
  if (module_get_attr(value, "__file__", file, ignored)) {
    if (auto* text = value_as_string(file)) {
      return "<module '" + module->name + "' from '" + string_object_to_string(*text) + "'>";
    }
    if (file.tag == ValueTag::None) {
      Value path;
      if (module_get_attr(value, "__path__", path, ignored) && value_as_list(path) != nullptr) {
        return "<module '" + module->name + "' (namespace) from " + value_to_string(path) + ">";
      }
    }
  }
  return "<module '" + module->name + "'>";
}

bool module_get_attr(const Value& object, const std::string& name, Value& out, std::string& error) {
  auto* module = value_as_module(object);
  if (module == nullptr) {
    error = "object has no attributes";
    return false;
  }
  if (name == "__class__" && module->runtime != nullptr) {
    if (value_as_class(module->klass) != nullptr) {
      value_assign_fast(out, module->klass);
      return true;
    }
    if (const auto* base = module->runtime->find_builtin("module")) {
      value_assign_fast(out, *base);
      return true;
    }
  }
  if (name == "__name__") {
    const auto name_slot = module->name_to_slot.find(name);
    if (!module->implicit_name && (name_slot == module->name_to_slot.end() ||
        name_slot->second >= module->slots.size() || module->slots[name_slot->second].tag == ValueTag::Invalid)) {
      error = "module '" + module->name + "' has no attribute '__name__'";
      return false;
    }
    out = Value::string(module->name);
    return true;
  }
  if (name == "__dict__") {
    out = module_namespace_dict(object);
    return true;
  }
  if (name == "__dir__") {
    out = Value::bound_method(
        object,
        Value::native_function(0, "module.__dir__", module_dir_method));
    return true;
  }
  if (name == "__spec__") {
    auto spec_it = module->name_to_slot.find(name);
    if (spec_it != module->name_to_slot.end() && spec_it->second < module->slots.size()) {
      value_assign_fast(out, module->slots[spec_it->second]);
      return true;
    }
    value_set_none(out);
    return true;
  }
  auto it = module->name_to_slot.find(name);
  if (it == module->name_to_slot.end() || it->second >= module->slots.size() ||
      module->slots[it->second].tag == ValueTag::Invalid) {
    if (module->runtime != nullptr && value_as_class(module->klass) != nullptr) {
      Value descriptor;
      std::string descriptor_error;
      if (object_lookup_class_attr(module->klass, name, descriptor, descriptor_error)) {
        if (object_value_has_descriptor_get(descriptor)) {
          Value get_method;
          if (attribute_get(descriptor, "__get__", get_method, descriptor_error)) {
            Value get_args[2] = {object, module->klass};
            if (runtime_call_callable(
                    *module->runtime, get_method, get_args, 2, out,
                    descriptor_error)) {
              return true;
            }
            error = std::move(descriptor_error);
            return false;
          }
        } else if (value_as_function(descriptor) != nullptr ||
                   value_as_native_function(descriptor) != nullptr) {
          out = Value::bound_method(object, descriptor);
          return true;
        } else {
          value_assign_fast(out, descriptor);
          return true;
        }
      }
      if (name != "__getattr__") {
        Value fallback;
        if (object_lookup_class_attr(module->klass, "__getattr__", fallback,
                                     descriptor_error)) {
          Value callable = Value::bound_method(object, fallback);
          Value argument = Value::string(name);
          if (runtime_call_callable(*module->runtime, callable, &argument, 1,
                                    out, error)) {
            return true;
          }
          Value pending;
          if (module->runtime->take_pending_exception(pending)) {
            auto* exception_class = value_as_class(
                module->runtime->exception_type(pending));
            if (exception_class == nullptr ||
                (exception_class->name != "AttributeError" &&
                 !class_has_builtin_base_name(exception_class, "AttributeError"))) {
              module->runtime->set_pending_exception(std::move(pending));
            } else {
              // A module subclass's __getattr__ signals a missing attribute
              // by raising AttributeError. Preserve its Python message; the
              // generic value renderer would turn it into an object address.
              const Value* str_function = module->runtime->find_builtin("str");
              Value rendered;
              std::string str_error;
              if (str_function != nullptr && runtime_call_callable(
                      *module->runtime, *str_function, &pending, 1, rendered,
                      str_error)) {
                if (const auto* text = value_as_string(rendered)) {
                  error = string_object_to_string(*text);
                } else {
                  error = value_to_string(pending);
                }
              } else {
                error = value_to_string(pending);
              }
            }
          }
          return false;
        }
      }
    }
    error = "module '" + module->name + "' has no attribute '" + name + "'";
    if (missing_lookup_diagnostics_enabled() && !is_expected_import_probe_attr(name)) {
      std::cerr << "XLANG3_MISSING_ATTR kind=\"module\" object=\"" << module->name
                << "\" attr=\"" << name << "\"\n";
    }
    return false;
  }
  if (auto* property = value_as_property(module->slots[it->second]); property && property->native_module_runtime) {
    const Value descriptor = module->slots[it->second];
    return runtime_call_callable(*property->native_module_runtime, property->fget, &object, 1, out, error);
  }
  value_assign_fast(out, module->slots[it->second]);
  return true;
}

bool module_set_attr(Value& object, const std::string& name, const Value& value, std::string& error) {
  auto* module = value_as_module(object);
  if (module == nullptr) {
    error = "object does not support attribute assignment";
    return false;
  }
  if (name == "__class__") {
    auto* candidate = value_as_class(value);
    const auto* base_value = module->runtime != nullptr
        ? module->runtime->find_builtin("module") : nullptr;
    auto* base = base_value != nullptr ? value_as_class(*base_value) : nullptr;
    if (candidate == nullptr) {
      error = "__class__ must be set to a class";
      return false;
    }
    if (base == nullptr || !class_is_subclass(candidate, base)) {
      error = "__class__ assignment requires a module subclass";
      return false;
    }
    if (candidate->instance_slot_names != base->instance_slot_names) {
      error = "__class__ assignment: object layout differs";
      return false;
    }
    value_assign_fast(module->klass, value);
    module->version = next_class_version_tag();
    return true;
  }
  if (name == "__name__" && value_as_string(value) != nullptr) {
    module->name = string_object_to_string(*value_as_string(value));
  }
  auto it = module->name_to_slot.find(name);
  if (it != module->name_to_slot.end() && it->second < module->slots.size()) {
    if (auto* property = value_as_property(module->slots[it->second]); property && property->native_module_runtime) {
      const Value descriptor = module->slots[it->second];
      if (value.tag == ValueTag::Invalid) {
        error = "native module property cannot be deleted: " + name;
        return false;
      }
      if (property->fset.tag == ValueTag::None) {
        error = "module property '" + name + "' is read-only";
        return false;
      }
      const Value args[] = {object, value};
      Value result;
      return runtime_call_callable(*property->native_module_runtime, property->fset, args, 2, result, error);
    }
    if ((value.flags & kXlangValueBorrowedRefFlag) != 0) {
      value_assign_fast(module->slots[it->second], value);
    } else {
      module->slots[it->second] = value;
    }
  } else {
    const auto slot = static_cast<uint32_t>(module->slots.size());
    module->name_to_slot[name] = slot;
    if ((value.flags & kXlangValueBorrowedRefFlag) != 0) {
      Value stored;
      value_assign_fast(stored, value);
      module->slots.push_back(std::move(stored));
    } else {
      module->slots.push_back(value);
    }
  }
  module->version = next_class_version_tag();
  if (name == "__builtins__") ++module->builtins_version;
  module_update_namespace_entry(*module, name, value);
  return true;
}

bool module_delete_attr(Value& object, const std::string& name, std::string& error) {
  auto* module = value_as_module(object);
  if (module == nullptr) {
    error = "object does not support attribute deletion";
    return false;
  }
  auto it = module->name_to_slot.find(name);
  if (name == "__name__") {
    module->name.clear();
    if (it != module->name_to_slot.end() && it->second < module->slots.size()) {
      value_set_invalid(module->slots[it->second]);
    }
    module->name_to_slot.erase(name);
  } else {
    if (it == module->name_to_slot.end() || it->second >= module->slots.size() ||
        module->slots[it->second].tag == ValueTag::Invalid) {
      error = "module '" + module->name + "' has no attribute '" + name + "'";
      return false;
    }
    if (auto* property = value_as_property(module->slots[it->second]); property && property->native_module_runtime) {
      error = "native module property cannot be deleted: " + name;
      return false;
    }
    value_set_invalid(module->slots[it->second]);
    module->name_to_slot.erase(it);
  }
  module->version = next_class_version_tag();
  if (name == "__builtins__") ++module->builtins_version;
  module_delete_namespace_entry(*module, name);
  return true;
}

bool module_find_attr_slot(const Value& object, const std::string& name, uint32_t& slot, std::string& error) {
  auto* module = value_as_module(object);
  if (module == nullptr) {
    error = "object has no attributes";
    return false;
  }
  auto it = module->name_to_slot.find(name);
  if (it == module->name_to_slot.end() || it->second >= module->slots.size() ||
      module->slots[it->second].tag == ValueTag::Invalid) {
    error = "module '" + module->name + "' has no attribute '" + name + "'";
    return false;
  }
  slot = it->second;
  return true;
}

NativeModuleBuilder::NativeModuleBuilder(Runtime& runtime, std::string name)
    : runtime_(runtime), name_(std::move(name)), module_(Value::module(name_)) {
  value_as_module(module_)->runtime = &runtime;
  std::string error;
  module_set_attr(module_, "__package__", Value::string(module_package_name(name_)), error);
#if !defined(XLANG3_EMBEDDED)
  const auto source_file = native_module_source_file(runtime_, name_);
  if (!source_file.empty()) {
    module_set_attr(module_, "__file__", Value::string(source_file), error);
  }
#endif
}

NativeModuleBuilder& NativeModuleBuilder::value(std::string name, Value value) {
  std::string error;
  module_set_attr(module_, name, value, error);
  return *this;
}

NativeModuleBuilder& NativeModuleBuilder::function(
    std::string name,
    NativeFunctionCallback callback,
    NativeFastCallCallback fast_callback,
    bool fast_releases_vm_lock,
    NativeKeywordFunctionCallback keyword_callback) {
  auto full_name = name_ + "." + name;
  value(
      std::move(name),
      runtime_.make_native_function(
          std::move(full_name),
          callback,
          nullptr,
          nullptr,
          fast_callback,
          fast_releases_vm_lock,
          keyword_callback,
          false));
  return *this;
}

Value NativeModuleBuilder::finish() {
  return std::move(module_);
}

} // namespace xlang3
