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
#include "xlang3/mapping.h"
#include "runtime/memory/object_cache_lifetime.h"

#include "xlang3/functional_iterators.h"
#include "xlang3/builtin_methods.h"
#include "xlang3/module_object.h"
#include "xlang3/object_model.h"
#include "xlang3/perf_counters.h"
#include "xlang3/runtime.h"
#include "xlang3/value_hash.h"

#include <algorithm>
#include <vector>

namespace xlang3 {

namespace {

struct DictObjectFreeList {
  ~DictObjectFreeList() {
    memory::object_caches_alive = false;
    for (auto* object : items) {
      delete object;
    }
  }

  std::vector<DictObject*> items;
};

struct DictIteratorObjectFreeList {
  ~DictIteratorObjectFreeList() {
    memory::object_caches_alive = false;
    for (auto* object : items) {
      delete object;
    }
  }

  std::vector<DictIteratorObject*> items;
};

struct DictViewObjectFreeList {
  ~DictViewObjectFreeList() {
    memory::object_caches_alive = false;
    for (auto* object : items) {
      delete object;
    }
  }

  std::vector<DictViewObject*> items;
};

struct MappingProxyObjectFreeList {
  ~MappingProxyObjectFreeList() {
    memory::object_caches_alive = false;
    for (auto* object : items) {
      delete object;
    }
  }

  std::vector<MappingProxyObject*> items;
};

thread_local DictObjectFreeList dict_object_free_list;
thread_local DictIteratorObjectFreeList dict_iterator_object_free_list;
thread_local DictViewObjectFreeList dict_view_object_free_list;
thread_local MappingProxyObjectFreeList mapping_proxy_object_free_list;

DictObject* allocate_dict_object() {
  xlang_perf_count_object_alloc(ObjectKind::Dict);
  if (memory::object_caches_alive && !dict_object_free_list.items.empty()) {
    auto* obj = dict_object_free_list.items.back();
    dict_object_free_list.items.pop_back();
    obj->header.kind = ObjectKind::Dict;
    obj->header.refcnt = 1;
    obj->backing_module = nullptr;
    gc_track_object(&obj->header);
    return obj;
  }
  auto* obj = new DictObject();
  obj->header.kind = ObjectKind::Dict;
  obj->header.refcnt = 1;
  gc_track_object(&obj->header);
  return obj;
}

DictIteratorObject* allocate_dict_iterator_object() {
  xlang_perf_count_object_alloc(ObjectKind::DictIterator);
  if (memory::object_caches_alive && !dict_iterator_object_free_list.items.empty()) {
    auto* obj = dict_iterator_object_free_list.items.back();
    dict_iterator_object_free_list.items.pop_back();
    obj->header.kind = ObjectKind::DictIterator;
    obj->header.refcnt = 1;
    gc_track_object(&obj->header);
    return obj;
  }
  auto* obj = new DictIteratorObject();
  obj->header.kind = ObjectKind::DictIterator;
  obj->header.refcnt = 1;
  gc_track_object(&obj->header);
  return obj;
}

DictViewObject* allocate_dict_view_object(ObjectKind kind) {
  xlang_perf_count_object_alloc(kind);
  if (memory::object_caches_alive && !dict_view_object_free_list.items.empty()) {
    auto* obj = dict_view_object_free_list.items.back();
    dict_view_object_free_list.items.pop_back();
    obj->header.kind = kind;
    obj->header.refcnt = 1;
    gc_track_object(&obj->header);
    return obj;
  }
  auto* obj = new DictViewObject();
  obj->header.kind = kind;
  obj->header.refcnt = 1;
  gc_track_object(&obj->header);
  return obj;
}

MappingProxyObject* allocate_mapping_proxy_object() {
  xlang_perf_count_object_alloc(ObjectKind::MappingProxy);
  if (memory::object_caches_alive && !mapping_proxy_object_free_list.items.empty()) {
    auto* obj = mapping_proxy_object_free_list.items.back();
    mapping_proxy_object_free_list.items.pop_back();
    obj->header.kind = ObjectKind::MappingProxy;
    obj->header.refcnt = 1;
    gc_track_object(&obj->header);
    return obj;
  }
  auto* obj = new MappingProxyObject();
  obj->header.kind = ObjectKind::MappingProxy;
  obj->header.refcnt = 1;
  gc_track_object(&obj->header);
  return obj;
}

void recycle_dict_object(DictObject* object) {
  for (auto& entry : object->entries) {
    value_set_invalid(entry.first);
    value_set_invalid(entry.second);
  }
  object->entries.clear();
  object->backing_module = nullptr;
  object->integer_index.clear();
  object->runtime_hash_index.clear();
  object->runtime_hash_indexed_entry_count = static_cast<size_t>(-1);
  object->intrinsic_hash_checked_entry_count = static_cast<size_t>(-1);
  object->intrinsic_hash_keys_only = false;
  object->string_index.clear();
  object->indexed_entry_count = static_cast<size_t>(-1);
  object->index_has_other_keys = false;
  object->index_has_non_string_keys = false;
  if (memory::object_caches_alive && dict_object_free_list.items.size() < 4096) {
    dict_object_free_list.items.push_back(object);
    return;
  }
  delete object;
}

void recycle_dict_iterator_object(DictIteratorObject* object) {
  value_set_invalid(object->source);
  object->kind = DictIterationKind::Keys;
  if (memory::object_caches_alive && dict_iterator_object_free_list.items.size() < 4096) {
    dict_iterator_object_free_list.items.push_back(object);
    return;
  }
  delete object;
}

void recycle_dict_view_object(DictViewObject* object) {
  value_set_invalid(object->source);
  object->kind = DictIterationKind::Keys;
  if (memory::object_caches_alive && dict_view_object_free_list.items.size() < 4096) {
    dict_view_object_free_list.items.push_back(object);
    return;
  }
  delete object;
}

void recycle_mapping_proxy_object(MappingProxyObject* object) {
  value_set_invalid(object->source);
  if (memory::object_caches_alive && mapping_proxy_object_free_list.items.size() < 4096) {
    mapping_proxy_object_free_list.items.push_back(object);
    return;
  }
  delete object;
}

bool ensure_hashable(const Value& key, std::string& error) {
  size_t ignored = 0;
  return value_hash_key(key, ignored, error);
}

bool runtime_mapping_hash(Runtime& runtime, const Value& value, int64_t& hash, std::string& error) {
  size_t raw = 0;
  if (!runtime_value_hash_key(runtime, value, raw, error)) return false;
  hash = static_cast<int64_t>(raw);
  return true;
}

bool intrinsic_index_key(const Value& key, unsigned depth = 0) {
  if (key.tag == ValueTag::None || key.tag == ValueTag::Bool ||
      key.tag == ValueTag::Int64) return true;
  if (key.tag != ValueTag::Object || key.as.obj == nullptr) return false;
  switch (key.as.obj->kind) {
    case ObjectKind::String:
    case ObjectKind::Bytes:
    case ObjectKind::BigInt:
      return true;
    case ObjectKind::Tuple: {
      if (depth >= 64) return false;
      for (const auto& item : value_as_tuple(key)->items)
        if (!intrinsic_index_key(item, depth + 1)) return false;
      return true;
    }
    default:
      // Subclasses, user objects, buffers and other key protocols retain the
      // original path. Do not bypass __hash__/__eq__ or buffer lifetime rules.
      return false;
  }
}

bool ensure_intrinsic_hash_index(DictObject& dict) {
  if (dict.intrinsic_hash_checked_entry_count == dict.entries.size()) {
    if (!dict.intrinsic_hash_keys_only) return false;
    if (dict.runtime_hash_indexed_entry_count == dict.entries.size()) return true;
  }
  std::unordered_map<int64_t, std::vector<size_t>> rebuilt;
  rebuilt.reserve(dict.entries.size());
  for (size_t index = 0; index < dict.entries.size(); ++index) {
    const auto& key = dict.entries[index].first;
    size_t hash = 0;
    std::string ignored;
    if (!intrinsic_index_key(key) || !value_hash_key(key, hash, ignored)) {
      dict.intrinsic_hash_checked_entry_count = dict.entries.size();
      dict.intrinsic_hash_keys_only = false;
      return false;
    }
    rebuilt[static_cast<int64_t>(hash)].push_back(index);
  }
  dict.runtime_hash_index = std::move(rebuilt);
  dict.runtime_hash_indexed_entry_count = dict.entries.size();
  dict.intrinsic_hash_checked_entry_count = dict.entries.size();
  dict.intrinsic_hash_keys_only = true;
  return true;
}

bool ensure_runtime_hash_index(Runtime& runtime, DictObject& dict,
                               std::string& error) {
  if (dict.runtime_hash_indexed_entry_count == dict.entries.size()) return true;
  std::unordered_map<int64_t, std::vector<size_t>> rebuilt;
  rebuilt.reserve(dict.entries.size());
  bool intrinsic_keys_only = true;
  for (size_t index = 0; index < dict.entries.size(); ++index) {
    intrinsic_keys_only = intrinsic_keys_only && intrinsic_index_key(dict.entries[index].first);
    int64_t hash = 0;
    if (!runtime_mapping_hash(runtime, dict.entries[index].first, hash, error))
      return false;
    rebuilt[hash].push_back(index);
  }
  dict.runtime_hash_index = std::move(rebuilt);
  dict.runtime_hash_indexed_entry_count = dict.entries.size();
  dict.intrinsic_hash_checked_entry_count = dict.entries.size();
  dict.intrinsic_hash_keys_only = intrinsic_keys_only;
  return true;
}

struct DictScalarAppendIndexes {
  bool runtime_was_fresh;
  bool intrinsic_was_checked;
  bool intrinsic_keys_only;

  DictScalarAppendIndexes(DictObject& dict, bool exact_native_key,
                         bool callback_free_flat_growth = true)
      : runtime_was_fresh(exact_native_key && callback_free_flat_growth &&
            dict.runtime_hash_indexed_entry_count == dict.entries.size()),
        intrinsic_was_checked(exact_native_key &&
            dict.intrinsic_hash_checked_entry_count == dict.entries.size()),
        intrinsic_keys_only(dict.intrinsic_hash_keys_only) {
    // Scalar append/get loops otherwise rebuild every runtime bucket after
    // every append. Extend only an already-complete table, without rescanning
    // keys or promoting an unknown/mixed table to intrinsic eligibility.
    // Invalidate before any allocation/publication: an allocation failure may
    // leave an authoritative entry or partial bucket, never a fresh certificate.
    dict.runtime_hash_indexed_entry_count = static_cast<size_t>(-1);
    dict.intrinsic_hash_checked_entry_count = static_cast<size_t>(-1);
    dict.intrinsic_hash_keys_only = false;
    dict.indexed_entry_count = static_cast<size_t>(-1);
  }

  void append_runtime_bucket(DictObject& dict, size_t hash) const {
    if (runtime_was_fresh)
      dict.runtime_hash_index[static_cast<int64_t>(hash)].push_back(dict.entries.size() - 1);
  }

  void publish(DictObject& dict) const {
    // Entries and both indexes are complete before either count is restored.
    // A current negative whole-key-set proof is extended just like a positive
    // one; retaining false avoids repeating callback-key classification.
    if (runtime_was_fresh)
      dict.runtime_hash_indexed_entry_count = dict.entries.size();
    if (intrinsic_was_checked) {
      dict.intrinsic_hash_keys_only = intrinsic_keys_only;
      dict.intrinsic_hash_checked_entry_count = dict.entries.size();
    }
  }
};

ObjectKind dict_view_kind(DictIterationKind kind) {
  switch (kind) {
    case DictIterationKind::Keys:
      return ObjectKind::DictKeysView;
    case DictIterationKind::Values:
      return ObjectKind::DictValuesView;
    case DictIterationKind::Items:
      return ObjectKind::DictItemsView;
  }
  return ObjectKind::DictKeysView;
}

const char* dict_view_name(DictIterationKind kind) {
  switch (kind) {
    case DictIterationKind::Keys:
      return "dict_keys";
    case DictIterationKind::Values:
      return "dict_values";
    case DictIterationKind::Items:
      return "dict_items";
  }
  return "dict_keys";
}

DictObject* dict_storage_from_value(const Value& value) {
  if (auto* dict = value_as_dict(value)) {
    return dict;
  }
  if (auto* instance = value_as_instance(value)) {
    auto* klass = value_as_class(instance->klass);
    if (klass != nullptr && class_has_builtin_base_name(klass, "dict"))
      return value_as_dict(instance->mapping_storage);
  }
  return nullptr;
}

const Value* mapping_proxy_source(const Value& value) {
  auto* proxy = value_as_mapping_proxy(value);
  return proxy == nullptr ? nullptr : &proxy->source;
}

DictObject* dict_source_from_view_or_dict(const Value& value, DictIterationKind& kind) {
  if (const Value* source = mapping_proxy_source(value)) {
    return dict_source_from_view_or_dict(*source, kind);
  }
  if (auto* dict = dict_storage_from_value(value)) {
    kind = DictIterationKind::Keys;
    return dict;
  }
  if (auto* view = value_as_dict_view(value)) {
    kind = view->kind;
    if (const Value* source = mapping_proxy_source(view->source)) {
      return dict_storage_from_value(*source);
    }
    return dict_storage_from_value(view->source);
  }
  return nullptr;
}

bool module_visible_name(const std::string& name) {
  return !name.empty() && name[0] != '#';
}

bool module_slot_visible(const ModuleObject& module, const std::string& name, uint32_t slot) {
  return module_visible_name(name) && slot < module.slots.size() && module.slots[slot].tag != ValueTag::Invalid;
}

std::vector<std::pair<Value, Value>> module_entries(const ModuleObject& module) {
  std::vector<std::pair<Value, Value>> entries;
  entries.reserve(module.name_to_slot.size() + module.extra_globals.size() + 1);
  const auto name_slot = module.name_to_slot.find("__name__");
  if (module.implicit_name || (name_slot != module.name_to_slot.end() &&
      name_slot->second < module.slots.size() && module.slots[name_slot->second].tag != ValueTag::Invalid)) {
    entries.push_back({Value::string("__name__"), Value::string(module.name)});
  }
  std::vector<std::pair<std::string, uint32_t>> names;
  names.reserve(module.name_to_slot.size());
  for (const auto& item : module.name_to_slot) {
    if (item.first == "__name__" || !module_slot_visible(module, item.first, item.second)) {
      continue;
    }
    names.push_back(item);
  }
  std::sort(names.begin(), names.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.second < rhs.second;
  });
  for (const auto& item : names) {
    entries.push_back({Value::string(item.first), module.slots[item.second]});
  }
  entries.insert(entries.end(), module.extra_globals.begin(), module.extra_globals.end());
  return entries;
}

bool module_entry_at(const ModuleObject& module, uint64_t index, std::pair<Value, Value>& out) {
  const auto name_slot = module.name_to_slot.find("__name__");
  const bool has_name = module.implicit_name || (name_slot != module.name_to_slot.end() &&
      name_slot->second < module.slots.size() && module.slots[name_slot->second].tag != ValueTag::Invalid);
  if (has_name && index == 0) {
    out = {Value::string("__name__"), Value::string(module.name)};
    return true;
  }
  uint64_t visible = has_name ? 1 : 0;
  std::vector<std::pair<std::string, uint32_t>> names;
  names.reserve(module.name_to_slot.size());
  for (const auto& item : module.name_to_slot) {
    if (item.first == "__name__" || !module_slot_visible(module, item.first, item.second)) {
      continue;
    }
    names.push_back(item);
  }
  std::sort(names.begin(), names.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.second < rhs.second;
  });
  for (const auto& item : names) {
    if (visible == index) {
      out = {Value::string(item.first), module.slots[item.second]};
      return true;
    }
    ++visible;
  }
  const uint64_t extra_index = index - visible;
  if (index >= visible && extra_index < module.extra_globals.size()) {
    out = module.extra_globals[static_cast<size_t>(extra_index)];
    return true;
  }
  return false;
}

bool class_visible_name(const std::string& name) {
  return !name.empty() && name[0] != '#' && name != "__qualname__" &&
      name.rfind("__xlang3_abc_", 0) != 0;
}

std::vector<std::pair<Value, Value>> class_entries(const ClassObject& klass) {
  std::vector<std::pair<Value, Value>> entries;
  entries.reserve(klass.attrs.size());
  for (const auto& name : klass.definition_attr_order) {
    auto item = klass.attrs.find(name);
    if (item != klass.attrs.end() && class_visible_name(name)) {
      entries.push_back({Value::string(name), item->second});
    }
  }
  for (const auto& item : klass.attrs) {
    if (class_visible_name(item.first) &&
        std::find(klass.definition_attr_order.begin(), klass.definition_attr_order.end(), item.first) == klass.definition_attr_order.end()) {
      entries.push_back({Value::string(item.first), item.second});
    }
  }
  return entries;
}

bool class_entry_at(const ClassObject& klass, uint64_t index, std::pair<Value, Value>& out) {
  uint64_t visible = 0;
  for (const auto& name : klass.definition_attr_order) {
    auto item = klass.attrs.find(name);
    if (item == klass.attrs.end() || !class_visible_name(name)) continue;
    if (visible++ == index) {
      out = {Value::string(name), item->second};
      return true;
    }
  }
  for (const auto& item : klass.attrs) {
    if (!class_visible_name(item.first) ||
        std::find(klass.definition_attr_order.begin(), klass.definition_attr_order.end(), item.first) != klass.definition_attr_order.end()) {
      continue;
    }
    if (visible == index) {
      out = {Value::string(item.first), item.second};
      return true;
    }
    ++visible;
  }
  return false;
}

} // namespace

Value Value::dict(std::vector<std::pair<Value, Value>> entries) {
  Value v = Value::dict_reserved(entries.size());
  for (auto& entry : entries) {
    std::string error;
    (void)mapping_set_item(v, entry.first, entry.second, error);
  }
  return v;
}

Value Value::dict_reserved(size_t capacity) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_dict_object();
  obj->entries.reserve(capacity);
  v.as.obj = &obj->header;
  return v;
}

static Value make_dict_view(Value source, DictIterationKind kind) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_dict_view_object(dict_view_kind(kind));
  obj->source = std::move(source);
  obj->kind = kind;
  v.as.obj = &obj->header;
  return v;
}

static Value make_dict_iterator(Value source, uint64_t index, DictIterationKind kind) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_dict_iterator_object();
  obj->source = std::move(source);
  obj->index = index;
  obj->kind = kind;
  v.as.obj = &obj->header;
  return v;
}

Value mapping_keys_view(Value source) {
  return make_dict_view(std::move(source), DictIterationKind::Keys);
}

Value mapping_values_view(Value source) {
  return make_dict_view(std::move(source), DictIterationKind::Values);
}

Value mapping_items_view(Value source) {
  return make_dict_view(std::move(source), DictIterationKind::Items);
}

Value mapping_proxy(Value source) {
  Value v;
  v.tag = ValueTag::Object;
  auto* obj = allocate_mapping_proxy_object();
  obj->source = std::move(source);
  v.as.obj = &obj->header;
  return v;
}

void mapping_release_object(Object* object) {
  switch (object->kind) {
    case ObjectKind::Dict:
      recycle_dict_object(reinterpret_cast<DictObject*>(object));
      break;
    case ObjectKind::DictKeysView:
    case ObjectKind::DictValuesView:
    case ObjectKind::DictItemsView:
      recycle_dict_view_object(reinterpret_cast<DictViewObject*>(object));
      break;
    case ObjectKind::DictIterator:
      recycle_dict_iterator_object(reinterpret_cast<DictIteratorObject*>(object));
      break;
    case ObjectKind::MappingProxy:
      recycle_mapping_proxy_object(reinterpret_cast<MappingProxyObject*>(object));
      break;
    default:
      break;
  }
}

std::string mapping_to_string(const Value& value) {
  if (auto* dict = value_as_dict(value)) {
    std::string text = "{";
    for (size_t i = 0; i < dict->entries.size(); ++i) {
      if (i != 0) {
        text += ", ";
      }
      text += value_to_repr(dict->entries[i].first);
      text += ": ";
      text += value_to_repr(dict->entries[i].second);
    }
    text += "}";
    return text;
  }
  if (value_as_dict_iterator(value) != nullptr) {
    return "<dict_keyiterator>";
  }
  if (auto* view = value_as_dict_view(value)) {
    auto* dict = value_as_dict(view->source);
    if (dict == nullptr) {
      return std::string(dict_view_name(view->kind)) + "([])";
    }
    std::string text = dict_view_name(view->kind);
    text += "([";
    for (size_t i = 0; i < dict->entries.size(); ++i) {
      if (i != 0) {
        text += ", ";
      }
      switch (view->kind) {
        case DictIterationKind::Keys:
          text += value_to_repr(dict->entries[i].first);
          break;
        case DictIterationKind::Values:
          text += value_to_repr(dict->entries[i].second);
          break;
        case DictIterationKind::Items:
          text += "(";
          text += value_to_repr(dict->entries[i].first);
          text += ", ";
          text += value_to_repr(dict->entries[i].second);
          text += ")";
          break;
      }
    }
    text += "])";
    return text;
  }
  if (auto* proxy = value_as_mapping_proxy(value)) {
    return "mappingproxy(" + value_to_repr(proxy->source) + ")";
  }
  return "<dict>";
}

bool mapping_truthy(const Value& value) {
  if (auto* dict = value_as_dict(value)) {
    return !dict->entries.empty();
  }
  if (value_as_dict_iterator(value) != nullptr) {
    return true;
  }
  if (auto* view = value_as_dict_view(value)) {
    if (auto* dict = value_as_dict(view->source)) {
      return !dict->entries.empty();
    }
    if (auto* module = value_as_module(view->source)) {
      return !module_entries(*module).empty();
    }
    return false;
  }
  if (auto* module = value_as_module(value)) {
    return !module_entries(*module).empty();
  }
  if (const Value* source = mapping_proxy_source(value)) {
    return mapping_truthy(*source);
  }
  return true;
}

bool mapping_is_mapping(const Value& value) {
  return dict_storage_from_value(value) != nullptr || value_as_module(value) != nullptr || value_as_mapping_proxy(value) != nullptr;
}

bool dict_integer_key(const Value& key, int64_t& out) {
  return value_int_like_to_i64(key, out);
}

size_t dict_integer_slot(int64_t key, size_t mask) {
  uint64_t hash = static_cast<uint64_t>(key);
  hash ^= hash >> 30;
  hash *= 0xbf58476d1ce4e5b9ULL;
  hash ^= hash >> 27;
  hash *= 0x94d049bb133111ebULL;
  hash ^= hash >> 31;
  if constexpr (sizeof(size_t) < sizeof(hash)) hash ^= hash >> 32;
  return static_cast<size_t>(hash) & mask;
}

void dict_integer_index_insert_raw(
    const DictObject& dict, int64_t key, size_t entry_index) {
  const size_t mask = dict.integer_index.size() - 1;
  size_t slot = dict_integer_slot(key, mask);
  while (dict.integer_index[slot] != 0) slot = (slot + 1) & mask;
  dict.integer_index[slot] = entry_index + 1;
}

bool dict_find_integer_index(
    const DictObject& dict, int64_t key, size_t& index) {
  if (dict.integer_index.empty()) return false;
  const size_t mask = dict.integer_index.size() - 1;
  size_t slot = dict_integer_slot(key, mask);
  for (size_t probes = 0; probes < dict.integer_index.size(); ++probes) {
    const size_t encoded = dict.integer_index[slot];
    if (encoded == 0) return false;
    const size_t candidate = encoded - 1;
    if (candidate < dict.entries.size()) {
      int64_t stored_key = 0;
      if (dict_integer_key(dict.entries[candidate].first, stored_key) &&
          stored_key == key) {
        index = candidate;
        return true;
      }
    }
    slot = (slot + 1) & mask;
  }
  return false;
}

size_t dict_string_slot(size_t hash, size_t mask) {
  if constexpr (sizeof(size_t) > 4) hash ^= hash >> 32;
  return hash & mask;
}

void dict_string_index_insert_raw(const DictObject& dict, size_t hash, size_t entry_index) {
  const size_t mask = dict.string_index.size() - 1;
  size_t slot = dict_string_slot(hash, mask);
  while (dict.string_index[slot] != 0) slot = (slot + 1) & mask;
  dict.string_index[slot] = entry_index + 1;
}

void ensure_key_indexes(const DictObject& dict) {
  if (dict.indexed_entry_count == dict.entries.size()) return;
  size_t integer_capacity = 8;
  while (integer_capacity < dict.entries.size() * 2) integer_capacity *= 2;
  dict.integer_index.assign(integer_capacity, 0);
  size_t string_capacity = 8;
  while (string_capacity < dict.entries.size() * 2) string_capacity *= 2;
  dict.string_index.assign(string_capacity, 0);
  dict.index_has_other_keys = false;
  dict.index_has_non_string_keys = false;
  for (size_t i = 0; i < dict.entries.size(); ++i) {
    int64_t numeric_key = 0;
    if (dict_integer_key(dict.entries[i].first, numeric_key)) {
      dict_integer_index_insert_raw(dict, numeric_key, i);
    } else {
      dict.index_has_other_keys = true;
    }
    if (auto* string_key = value_as_string(dict.entries[i].first)) {
      dict_string_index_insert_raw(dict, string_object_hash(*string_key), i);
    } else {
      dict.index_has_non_string_keys = true;
    }
  }
  dict.indexed_entry_count = dict.entries.size();
}

void dict_integer_index_insert(
    DictObject& dict, int64_t key, size_t entry_index) {
  if (dict.integer_index.empty() || dict.entries.size() * 2 > dict.integer_index.size()) {
    dict.indexed_entry_count = static_cast<size_t>(-1);
    ensure_key_indexes(dict);
    return;
  }
  dict_integer_index_insert_raw(dict, key, entry_index);
}

void dict_string_index_insert(DictObject& dict, size_t hash, size_t entry_index) {
  if (dict.string_index.empty() || dict.entries.size() * 2 > dict.string_index.size()) {
    dict.indexed_entry_count = static_cast<size_t>(-1);
    ensure_key_indexes(dict);
    return;
  }
  dict_string_index_insert_raw(dict, hash, entry_index);
}

bool dict_find_string_index(
    const DictObject& dict, std::string_view key, size_t key_hash,
    size_t& index) {
  ensure_key_indexes(dict);
  const size_t mask = dict.string_index.size() - 1;
  size_t slot = dict_string_slot(key_hash, mask);
  for (size_t probes = 0; probes < dict.string_index.size(); ++probes) {
    const size_t encoded = dict.string_index[slot];
    if (encoded == 0) return false;
    const size_t candidate = encoded - 1;
    if (candidate < dict.entries.size()) {
      auto* stored = value_as_string(dict.entries[candidate].first);
      if (stored != nullptr && string_object_hash(*stored) == key_hash &&
          string_object_view(*stored) == key) {
        index = candidate;
        return true;
      }
    }
    slot = (slot + 1) & mask;
  }
  return false;
}

void erase_dict_entry(DictObject& dict, size_t index) {
  // Detach before decref: a removed value's finalizer may reenter this dict.
  // All entry locations must already describe the post-removal dictionary.
  auto removed = std::move(dict.entries[index]);
  dict.entries.erase(dict.entries.begin() + static_cast<std::ptrdiff_t>(index));
  dict.indexed_entry_count = static_cast<size_t>(-1);
  dict.runtime_hash_indexed_entry_count = static_cast<size_t>(-1);
  dict.intrinsic_hash_checked_entry_count = static_cast<size_t>(-1);
}

bool mapping_get_item(const Value& object, const Value& key, Value& out, std::string& error) {
  if (const Value* source = mapping_proxy_source(object)) {
    return mapping_get_item(*source, key, out, error);
  }
  auto* dict = dict_storage_from_value(object);
  if (dict != nullptr) {
    if (auto* string_key = value_as_string(key)) {
      size_t found = 0;
      if (dict_find_string_index(
              *dict, string_object_view(*string_key),
              string_object_hash(*string_key), found)) {
        value_assign_fast(out, dict->entries[found].second);
        return true;
      }
      if (!dict->index_has_non_string_keys) {
        error = "key not found";
        return false;
      }
      for (const auto& entry : dict->entries) {
        if (value_as_string(entry.first) == nullptr && value_key_equal(entry.first, key)) {
          value_assign_fast(out, entry.second);
          return true;
        }
      }
      error = "key not found";
      return false;
    }
  }
  if (!ensure_hashable(key, error)) {
    return false;
  }
  if (dict != nullptr) {
    int64_t numeric_key = 0;
    if (dict_integer_key(key, numeric_key)) {
      ensure_key_indexes(*dict);
      size_t found = 0;
      if (dict_find_integer_index(*dict, numeric_key, found)) {
        value_assign_fast(out, dict->entries[found].second);
        return true;
      }
      if (!dict->index_has_other_keys) {
        error = "key not found";
        return false;
      }
    }
    for (const auto& entry : dict->entries) {
      if (value_key_equal(entry.first, key)) {
        value_assign_fast(out, entry.second);
        return true;
      }
    }
    error = "key not found";
    return false;
  }
  if (auto* module = value_as_module(object)) {
    if (auto* string = value_as_string(key)) {
      const auto name = string_object_to_string(*string);
      Value module_value = object;
      if (module_get_attr(module_value, name, out, error) && out.tag != ValueTag::Invalid) {
        return true;
      }
      error = "key not found";
      return false;
    }
    for (const auto& entry : module->extra_globals) {
      if (value_key_equal(entry.first, key)) {
        value_assign_fast(out, entry.second);
        return true;
      }
    }
    error = "key not found";
    return false;
  }
  if (auto* klass = value_as_class(object)) {
    if (auto* string = value_as_string(key)) {
      const auto name = string_object_to_string(*string);
      if (!class_visible_name(name)) {
        error = "key not found";
        return false;
      }
      auto it = klass->attrs.find(name);
      if (it != klass->attrs.end()) {
        value_assign_fast(out, it->second);
        return true;
      }
      error = "key not found";
      return false;
    }
    error = "class dictionary keys must be strings";
    return false;
  }
  error = "object is not a dict: " + value_to_repr(object);
  return false;
}

bool mapping_get_integer_item_if_present(
    const Value& object, int64_t key, Value& out) {
  auto* dict = value_as_dict(object);
  if (dict == nullptr) return false;
  // A successful integer-index hit is definitive: equal Python dict keys
  // cannot coexist. Misses deliberately fall through to runtime hashing and
  // equality because non-integer user keys can compare equal to this integer.
  ensure_key_indexes(*dict);
  size_t found = 0;
  if (!dict_find_integer_index(*dict, key, found)) return false;
  value_assign_fast(out, dict->entries[found].second);
  return true;
}

bool mapping_get_item_identity_key(
    const Value& object, const Value& key, Value& out, std::string& error) {
  // Classes and ordinary instances use stable identity hashes in this dict
  // path. Do not skip hash computation for content-hashed objects such as
  // tuples, whose hash can depend on the current contents of their members.
  if ((value_as_class(key) != nullptr || value_as_instance(key) != nullptr) &&
      value_as_mapping_proxy(object) == nullptr) {
    auto* dict = value_as_dict(object);
    if (dict != nullptr && dict->backing_module == nullptr) {
      for (const auto& entry : dict->entries) {
        if (entry.first.tag == ValueTag::Object && entry.first.as.obj == key.as.obj) {
          value_assign_fast(out, entry.second);
          return true;
        }
      }
    }
  }
  return mapping_get_item(object, key, out, error);
}

DictObject* mapping_dict_storage(const Value& value) {
  return dict_storage_from_value(value);
}

bool mapping_is_dict(const Value& value) {
  return mapping_dict_storage(value) != nullptr;
}

bool mapping_get_string_item(
    const Value& object,
    std::string_view key,
    Value& out,
    std::string& error,
    size_t* found_index) {
  if (const Value* source = mapping_proxy_source(object)) {
    return mapping_get_string_item(*source, key, out, error, found_index);
  }
  if (auto* dict = dict_storage_from_value(object)) {
    size_t found = 0;
    if (dict_find_string_index(
            *dict, key, string_view_hash(key), found)) {
      if (found_index != nullptr) *found_index = found;
      value_assign_fast(out, dict->entries[found].second);
      return true;
    }
    if (!dict->index_has_non_string_keys) {
      error = "key not found";
      return false;
    }
    return mapping_get_item(object, Value::string(std::string(key)), out, error);
  }
  if (value_as_module(object) != nullptr || value_as_class(object) != nullptr) {
    return mapping_get_item(object, Value::string(std::string(key)), out, error);
  }
  error = "object is not a dict: " + value_to_repr(object);
  return false;
}

bool mapping_get_intrinsic_item_if_present(
    const Value& object, const Value& key, Value& out) {
  auto* dict = dict_storage_from_value(object);
  if (dict == nullptr || dict->backing_module != nullptr ||
      !dict->intrinsic_hash_keys_only ||
      dict->intrinsic_hash_checked_entry_count != dict->entries.size() ||
      dict->runtime_hash_indexed_entry_count != dict->entries.size() ||
      !intrinsic_index_key(key)) return false;
  if (value_as_instance(object) != nullptr) {
    // Guard current type lookup, including inherited-method replacement. Do
    // not allocate a BoundMethod or trust the native method's display name.
    Value method;
    std::string error;
    if (!object_get_class_attr_for_instance(object, "__getitem__", method, error)) return false;
    const auto* native = value_as_native_function(method);
    if (native == nullptr || !dict_is_canonical_getitem(*native)) return false;
  }
  size_t hash = 0;
  std::string error;
  if (!value_hash_key(key, hash, error)) return false;
  const auto bucket = dict->runtime_hash_index.find(static_cast<int64_t>(hash));
  if (bucket == dict->runtime_hash_index.end()) return false;
  for (size_t index : bucket->second) {
    if (value_key_equal(dict->entries[index].first, key)) {
      // Query AND stored keys are callback-free. Own the result before out
      // can release a finalizer, and do not touch borrowed dict/key afterward.
      Value result = dict->entries[index].second;
      value_assign_fast(out, result);
      return true;
    }
  }
  return false;
}

bool mapping_call_missing(
    Runtime& runtime, const Value& object, const Value& key,
    Value& out, std::string& error) {
  auto* instance = value_as_instance(object);
  if (instance == nullptr) {
    error = "key not found";
    return false;
  }
  Value method;
  error.clear();
  if (!object_get_class_attr_for_instance(object, "__missing__", method, error)) {
    if (error.empty()) error = "key not found";
    return false;
  }
  // CPython dict_subscript uses type lookup: instance attributes and custom
  // __getattribute__ cannot replace this protocol. Ordinary Python methods
  // (including Counter.__missing__) need no allocated BoundMethod or argument
  // vector. Own method/self/key across callbacks and retain generic Python
  // entry so code replacement, tracing, errors and nontrivial bodies work.
  const auto* native = value_as_native_function(method);
  if (value_as_function(method) != nullptr ||
      (native != nullptr && native->bind_as_descriptor)) {
    const Value args[2] = {object, key};
    return runtime_call_callable(runtime, method, args, 2, out, error);
  }
  // Static/class methods and user descriptors keep the existing class-based
  // binding path. A binding exception is a failure, never a missing key.
  const Value owner = instance->klass;
  Value bound;
  if (!class_get_bound_attr(runtime, owner, object, "__missing__", bound, error)) {
    return false;
  }
  const Value argument = key;
  return runtime_call_callable(runtime, bound, &argument, 1, out, error);
}

bool mapping_get_item_runtime(
    Runtime& runtime,
    const Value& object,
    const Value& key,
    Value& out,
    std::string& error,
    bool dispatch_override) {
  auto* dict = dict_storage_from_value(object);
  if (dict != nullptr && dict->backing_module != nullptr) {
    return mapping_get_item(object, key, out, error);
  }
  if (dispatch_override && value_as_instance(object) != nullptr) {
    Value getitem;
    std::string attr_error;
    if (object_get_attr(object, "__getitem__", getitem, attr_error)) {
      auto* bound = value_as_bound_method(getitem);
      auto* native = bound == nullptr ? nullptr : value_as_native_function(bound->function);
      const bool inherited_builtin = native != nullptr && native->name == "dict.__getitem__";
      if (!inherited_builtin) {
        return runtime_call_callable(runtime, getitem, &key, 1, out, error);
      }
    }
  }
  if (dict == nullptr) {
    Value getitem;
    std::string attr_error;
    if (object_get_attr(object, "__getitem__", getitem, attr_error)) {
      return runtime_call_callable(runtime, getitem, &key, 1, out, error);
    }
    return mapping_get_item(object, key, out, error);
  }
  const bool intrinsic_lookup = dict->intrinsic_hash_keys_only &&
      dict->intrinsic_hash_checked_entry_count == dict->entries.size() &&
      dict->runtime_hash_indexed_entry_count == dict->entries.size() &&
      intrinsic_index_key(key);
  // Counter's read/modify/write loop needs one hash and an intrinsic equality
  // check, not a validation hash followed by Python comparison dispatch. Both
  // the query AND every stored key must be callback-free; mixed dictionaries
  // retain the runtime path. Subclass overrides above and __missing__ below
  // still run. Invalidated indices are rebuilt through the original path.
  if (!intrinsic_lookup && !ensure_hashable(key, error)) return false;
  if (auto* string_key = value_as_string(key)) {
    size_t found = 0;
    if (dict_find_string_index(
            *dict, string_object_view(*string_key),
            string_object_hash(*string_key), found)) {
      value_assign_fast(out, dict->entries[found].second);
      return true;
    }
    if (!dict->index_has_non_string_keys) {
      if (dispatch_override && value_as_instance(object) != nullptr) {
        return mapping_call_missing(runtime, object, key, out, error);
      }
      error = "key not found";
      return false;
    }
  }
  if (intrinsic_lookup) {
    size_t hash = 0;
    if (!value_hash_key(key, hash, error)) return false;
    const auto candidates = dict->runtime_hash_index.find(static_cast<int64_t>(hash));
    if (candidates != dict->runtime_hash_index.end()) {
      for (size_t index : candidates->second) {
        if (value_key_equal(dict->entries[index].first, key)) {
          // Replacing out can release a finalizer that mutates this dictionary.
          // Own the result before releasing out and never reuse entry references.
          Value candidate_value = dict->entries[index].second;
          value_assign_fast(out, candidate_value);
          return true;
        }
      }
    }
  } else {
    int64_t key_hash = 0;
    if (!runtime_mapping_hash(runtime, key, key_hash, error)) return false;
    if (!ensure_runtime_hash_index(runtime, *dict, error)) return false;
    const auto candidates = dict->runtime_hash_index.find(key_hash);
    if (candidates != dict->runtime_hash_index.end()) {
      for (size_t index : candidates->second) {
        Value candidate_key = dict->entries[index].first;
        Value candidate_value = dict->entries[index].second;
        if (value_is(candidate_key, key)) {
          value_assign_fast(out, candidate_value);
          return true;
        }
        Value equal;
        if (!runtime_value_compare(runtime, "==", candidate_key, key, equal, error)) return false;
        bool is_equal = false;
        if (!runtime_truthy(runtime, equal, is_equal, error)) return false;
        if (is_equal) {
          value_assign_fast(out, candidate_value);
          return true;
        }
      }
    }
  }
  if (dispatch_override && value_as_instance(object) != nullptr) {
    return mapping_call_missing(runtime, object, key, out, error);
  }
  error = "key not found";
  return false;
}

bool mapping_delete_item_runtime(Runtime& runtime, Value& object, const Value& key, std::string& error) {
  auto* dict = dict_storage_from_value(object);
  if (dict != nullptr && dict->backing_module != nullptr) {
    return mapping_delete_item(object, key, error);
  }
  if (dict == nullptr) return mapping_delete_item(object, key, error);
  if (!ensure_hashable(key, error)) return false;
  if (auto* string_key = value_as_string(key)) {
    size_t found = 0;
    if (dict_find_string_index(
            *dict, string_object_view(*string_key),
            string_object_hash(*string_key), found)) {
      erase_dict_entry(*dict, found);
      return true;
    }
    if (!dict->index_has_non_string_keys) {
      error = "key not found";
      return false;
    }
  }
  int64_t key_hash = 0;
  if (!runtime_mapping_hash(runtime, key, key_hash, error)) return false;
  if (!ensure_runtime_hash_index(runtime, *dict, error)) return false;
  const auto candidates = dict->runtime_hash_index.find(key_hash);
  if (candidates != dict->runtime_hash_index.end()) {
    for (size_t index : candidates->second) {
      Value candidate_key = dict->entries[index].first;
      bool matches = value_is(candidate_key, key);
      if (!matches) {
        Value equal;
        if (!runtime_value_compare(runtime, "==", candidate_key, key, equal, error)) return false;
        if (!runtime_truthy(runtime, equal, matches, error)) return false;
      }
      if (!matches) continue;
      erase_dict_entry(*dict, index);
      return true;
    }
  }
  error = "key not found";
  return false;
}

bool mapping_set_item(Value& object, const Value& key, const Value& item, std::string& error) {
  if (value_as_mapping_proxy(object) != nullptr) {
    error = "'mappingproxy' object does not support item assignment";
    return false;
  }
  auto* dict = dict_storage_from_value(object);
  if (dict != nullptr && dict->backing_module != nullptr) {
    Value module_value;
    module_value.tag = ValueTag::Object;
    module_value.flags = kXlangValueBorrowedRefFlag;
    module_value.as.obj = &dict->backing_module->header;
    return mapping_set_item(module_value, key, item, error);
  }
  if (dict != nullptr) {
    const auto* indexed_string = value_as_string(key);
    const bool has_indexed_string_key = indexed_string != nullptr;
    size_t indexed_string_hash = 0;
    if (has_indexed_string_key) {
      const auto indexed_string_key = string_object_view(*indexed_string);
      indexed_string_hash = string_object_hash(*indexed_string);
      size_t found = 0;
      if (dict_find_string_index(
              *dict, indexed_string_key, indexed_string_hash, found)) {
        value_assign_fast(dict->entries[found].second, item);
        return true;
      }
      if (!dict->index_has_non_string_keys) {
        DictScalarAppendIndexes indexes(*dict, true);
        // Copy constructors acquire ownership even for borrowed entry aliases.
        // Keep the container and inputs alive through all index allocations;
        // no entry/bucket reference survives their cleanup on return/unwind.
        Value owned_container(object);
        Value owned_key(key);
        Value owned_item(item);
        dict->entries.emplace_back(std::move(owned_key), std::move(owned_item));
        indexes.append_runtime_bucket(*dict, indexed_string_hash);
        dict_string_index_insert(*dict, indexed_string_hash, dict->entries.size() - 1);
        dict->index_has_other_keys = true;
        dict->indexed_entry_count = dict->entries.size();
        indexes.publish(*dict);
        return true;
      }
    }
    int64_t numeric_key = 0;
    const bool indexed_numeric_key = dict_integer_key(key, numeric_key);
    if (indexed_numeric_key) {
      ensure_key_indexes(*dict);
      size_t found = 0;
      if (dict_find_integer_index(*dict, numeric_key, found)) {
        value_assign_fast(dict->entries[found].second, item);
        return true;
      }
      if (!dict->index_has_other_keys) {
        // The existing integer-like probe admits more than physical Int64.
        // Only physical values can extend buckets with a callback-free hash;
        // subclass/payload writes keep the existing stale-index fallback.
        // Flat growth inspects stored integer-like payloads, which can invoke
        // native attribute hooks on Instances. Across that existing callback
        // boundary keep runtime buckets stale unless the current whole-key-set
        // proof excludes such keys. No-growth appends still extend mixed tables.
        const bool integer_flat_growth = dict->integer_index.empty() ||
            dict->entries.size() >= dict->integer_index.size() / 2;
        const bool callback_free_flat_growth = !integer_flat_growth ||
            (dict->intrinsic_hash_checked_entry_count == dict->entries.size() &&
             dict->intrinsic_hash_keys_only);
        DictScalarAppendIndexes indexes(*dict, key.tag == ValueTag::Int64,
                                       callback_free_flat_growth);
        Value owned_container(object);
        Value owned_key(key);
        Value owned_item(item);
        size_t hash = 0;
        if (indexes.runtime_was_fresh && !value_hash_key(owned_key, hash, error)) return false;
        dict->entries.emplace_back(std::move(owned_key), std::move(owned_item));
        indexes.append_runtime_bucket(*dict, hash);
        dict_integer_index_insert(*dict, numeric_key, dict->entries.size() - 1);
        dict->index_has_non_string_keys = true;
        dict->indexed_entry_count = dict->entries.size();
        indexes.publish(*dict);
        return true;
      }
    }
    // Tuple/bytes-heavy Python loops (including Counter updates) used to scan
    // every entry on every write, making construction and updates quadratic.
    // Keep strings/integers on their existing fast paths; reuse the read hash
    // buckets for other intrinsic keys, with entries as the sole value owners.
    // The whole-key-set guard proves that probing cannot reenter Python while
    // holding bucket/entry references. Mixed or callback-bearing keys fall back.
    if (!has_indexed_string_key && !indexed_numeric_key &&
        intrinsic_index_key(key) && ensure_intrinsic_hash_index(*dict)) {
      size_t raw_hash = 0;
      if (!value_hash_key(key, raw_hash, error)) return false;
      const auto hash = static_cast<int64_t>(raw_hash);
      const auto candidates = dict->runtime_hash_index.find(hash);
      if (candidates != dict->runtime_hash_index.end()) {
        for (const size_t index : candidates->second) {
          if (value_key_equal(dict->entries[index].first, key)) {
            if (dict->entries[index].second.tag == ValueTag::Object) {
              // Publish before releasing the old owner: its finalizer may clear
              // or grow this dictionary. Retain aliased items first, detach the
              // old value, then assign into an invalid slot without callbacks.
              Value owned_item = item;
              Value replaced = std::move(dict->entries[index].second);
              dict->entries[index].second = std::move(owned_item);
              return true;
            }
            value_assign_fast(dict->entries[index].second, item);
            return true;
          }
        }
      }
      Value owned_key;
      Value owned_item;
      value_assign_fast(owned_key, key);
      value_assign_fast(owned_item, item);
      dict->entries.emplace_back(std::move(owned_key), std::move(owned_item));
      dict->runtime_hash_index[hash].push_back(dict->entries.size() - 1);
      dict->runtime_hash_indexed_entry_count = dict->entries.size();
      dict->intrinsic_hash_checked_entry_count = dict->entries.size();
      dict->indexed_entry_count = static_cast<size_t>(-1);
      return true;
    }
    if (!has_indexed_string_key && !indexed_numeric_key && !ensure_hashable(key, error)) {
      return false;
    }
    for (auto& entry : dict->entries) {
      if (value_key_equal(entry.first, key)) {
        value_assign_fast(entry.second, item);
        return true;
      }
    }
    Value owned_key;
    Value owned_item;
    value_assign_fast(owned_key, key);
    value_assign_fast(owned_item, item);
    dict->entries.push_back(std::make_pair(std::move(owned_key), std::move(owned_item)));
    if (dict->indexed_entry_count + 1 == dict->entries.size()) {
      if (indexed_numeric_key) {
        dict_integer_index_insert(*dict, numeric_key, dict->entries.size() - 1);
      } else {
        dict->index_has_other_keys = true;
      }
      if (has_indexed_string_key) {
        dict_string_index_insert(*dict, indexed_string_hash, dict->entries.size() - 1);
      } else {
        dict->index_has_non_string_keys = true;
      }
      dict->indexed_entry_count = dict->entries.size();
    }
    return true;
  }
  if (!ensure_hashable(key, error)) {
    return false;
  }
  if (value_as_module(object) != nullptr) {
    auto* module = value_as_module(object);
    auto* string = value_as_string(key);
    if (string == nullptr) {
      for (auto& entry : module->extra_globals) {
        if (value_key_equal(entry.first, key)) {
          value_assign_fast(entry.second, item);
          module->version = next_class_version_tag();
          module_sync_namespace_dict(*module);
          return true;
        }
      }
      Value owned_key;
      Value owned_item;
      value_assign_fast(owned_key, key);
      value_assign_fast(owned_item, item);
      module->extra_globals.push_back({std::move(owned_key), std::move(owned_item)});
      module->version = next_class_version_tag();
      module_sync_namespace_dict(*module);
      return true;
    }
    return module_set_attr(object, string_object_to_string(*string), item, error);
  }
  error = "object does not support item assignment";
  return false;
}

bool mapping_set_item_identity_key(Value& object, const Value& key,
                                   const Value& item, std::string& error) {
  // Identity-hashed class/instance keys can update their existing entry
  // directly. Decimal signal classes are the new hot use: avoid running the
  // generic key equality path for Rounded and Inexact without changing how
  // content-hashed dictionary keys are handled.
  if ((value_as_class(key) != nullptr || value_as_instance(key) != nullptr) &&
      value_as_mapping_proxy(object) == nullptr) {
    auto* dict = value_as_dict(object);
    if (dict != nullptr && dict->backing_module == nullptr) {
      for (auto& entry : dict->entries) {
        if (entry.first.tag == key.tag && entry.first.as.obj == key.as.obj) {
          value_assign_fast(entry.second, item);
          return true;
        }
      }
    }
  }
  return mapping_set_item(object, key, item, error);
}

bool mapping_set_item_runtime(
    Runtime& runtime,
    Value& object,
    const Value& key,
    const Value& item,
    std::string& error) {
  if (value_as_instance(key) == nullptr) {
    return mapping_set_item(object, key, item, error);
  }
  if (value_as_mapping_proxy(object) != nullptr) {
    error = "'mappingproxy' object does not support item assignment";
    return false;
  }
  auto* dict = dict_storage_from_value(object);
  if (dict == nullptr || dict->backing_module != nullptr) {
    return mapping_set_item(object, key, item, error);
  }

  int64_t key_hash = 0;
  if (!runtime_mapping_hash(runtime, key, key_hash, error)) return false;
  if (!ensure_runtime_hash_index(runtime, *dict, error)) return false;
  const auto candidates = dict->runtime_hash_index.find(key_hash);
  if (candidates != dict->runtime_hash_index.end()) {
    for (size_t index : candidates->second) {
      auto& entry = dict->entries[index];
      if (value_is(entry.first, key)) {
        value_assign_fast(entry.second, item);
        return true;
      }
      Value equal;
      if (!runtime_value_compare(runtime, "==", entry.first, key, equal, error)) return false;
      bool is_equal = false;
      if (!runtime_truthy(runtime, equal, is_equal, error)) return false;
      if (is_equal) {
        value_assign_fast(entry.second, item);
        return true;
      }
    }
  }

  Value owned_key;
  Value owned_item;
  value_assign_fast(owned_key, key);
  value_assign_fast(owned_item, item);
  dict->entries.push_back(std::make_pair(std::move(owned_key), std::move(owned_item)));
  dict->indexed_entry_count = static_cast<size_t>(-1);
  dict->runtime_hash_index[key_hash].push_back(dict->entries.size() - 1);
  dict->runtime_hash_indexed_entry_count = dict->entries.size();
  return true;
}

bool mapping_delete_item(Value& object, const Value& key, std::string& error) {
  if (value_as_mapping_proxy(object) != nullptr) {
    error = "'mappingproxy' object does not support item deletion";
    return false;
  }
  auto* dict = dict_storage_from_value(object);
  if (!ensure_hashable(key, error)) {
    return false;
  }
  if (dict != nullptr && dict->backing_module != nullptr) {
    Value module_value;
    module_value.tag = ValueTag::Object;
    module_value.flags = kXlangValueBorrowedRefFlag;
    module_value.as.obj = &dict->backing_module->header;
    return mapping_delete_item(module_value, key, error);
  }
  if (dict != nullptr) {
    if (auto* string_key = value_as_string(key)) {
      size_t found = 0;
      if (dict_find_string_index(
              *dict, string_object_view(*string_key),
              string_object_hash(*string_key), found)) {
        erase_dict_entry(*dict, found);
        return true;
      }
      if (!dict->index_has_non_string_keys) {
        error = "key not found";
        return false;
      }
    }
    for (auto it = dict->entries.begin(); it != dict->entries.end(); ++it) {
      if (value_key_equal(it->first, key)) {
        erase_dict_entry(*dict, static_cast<size_t>(it - dict->entries.begin()));
        return true;
      }
    }
    error = "key not found";
    return false;
  }
  if (auto* module = value_as_module(object)) {
    auto* string = value_as_string(key);
    if (string == nullptr) {
      for (auto it = module->extra_globals.begin(); it != module->extra_globals.end(); ++it) {
        if (value_key_equal(it->first, key)) {
          module->extra_globals.erase(it);
          module->version = next_class_version_tag();
          module_sync_namespace_dict(*module);
          return true;
        }
      }
      error = "key not found";
      return false;
    }
    if (!module_delete_attr(object, string_object_to_string(*string), error)) {
      if (error.find("has no attribute") != std::string::npos) error = "key not found";
      return false;
    }
    return true;
  }
  error = "object does not support item deletion";
  return false;
}

bool mapping_delete_item_identity_key(Value& object, const Value& key,
                                      std::string& error) {
  // An existing instance key compares equal to itself by identity in the
  // runtime's dict path. Preserve generic handling for misses and other maps.
  if (value_as_instance(key) != nullptr && value_as_mapping_proxy(object) == nullptr) {
    auto* dict = value_as_dict(object);
    if (dict != nullptr && dict->backing_module == nullptr) {
      for (size_t index = 0; index < dict->entries.size(); ++index) {
        const auto& stored = dict->entries[index].first;
        if (stored.tag == key.tag && stored.as.obj == key.as.obj) {
          erase_dict_entry(*dict, index);
          return true;
        }
      }
    }
  }
  return mapping_delete_item(object, key, error);
}

bool mapping_get_iter(const Value& object, Value& out, std::string& error) {
  if (const Value* source = mapping_proxy_source(object)) {
    return mapping_get_iter(*source, out, error);
  }
  DictIterationKind kind = DictIterationKind::Keys;
  auto* view = value_as_dict_view(object);
  const Value* view_source = view == nullptr ? nullptr : &view->source;
  if (view_source != nullptr) {
    if (const Value* source = mapping_proxy_source(*view_source)) {
      view_source = source;
    }
  }
  if (dict_source_from_view_or_dict(object, kind) == nullptr &&
      value_as_module(object) == nullptr &&
      value_as_class(object) == nullptr &&
      (view_source == nullptr || (value_as_module(*view_source) == nullptr && value_as_class(*view_source) == nullptr))) {
    error = "object is not a dict: " + value_to_repr(object);
    return false;
  }
  if (view != nullptr) {
    if (view_source != nullptr) {
      out = make_dict_iterator(*view_source, 0, kind);
    } else {
      out = make_dict_iterator(view->source, 0, kind);
    }
  } else {
    out = make_dict_iterator(object, 0, kind);
  }
  return true;
}

bool mapping_iter_next(Value& iterator, bool& done, Value& out, std::string& error) {
  auto* it = value_as_dict_iterator(iterator);
  if (it == nullptr) {
    error = "invalid dict iterator";
    return false;
  }
  if (it->source.tag == ValueTag::Invalid) {
    done = true;
    value_set_none(out);
    return true;
  }
  if (const Value* source = mapping_proxy_source(it->source)) {
    value_assign_fast(it->source, *source);
  }
  auto* dict = dict_storage_from_value(it->source);
  const auto finish = [&]() {
    // Invalidate the iterator's source before replacing out: out may be the
    // iterator's sole owner. Moving the source keeps teardown after the old
    // output is released, without retaining another reference on exhaustion.
    Value source = std::move(it->source);
    done = true;
    value_set_none(out);
    return true;
  };
  if (dict != nullptr) {
    if (it->index >= dict->entries.size()) return finish();
    const auto& entry = dict->entries[static_cast<size_t>(it->index)];
    Value yielded;
    // Key/value iteration must not copy the whole entry. Graph traversals
    // yield keys while values are owning objects; copying that unused value
    // adds an atomic retain/release pair per edge. Retain only the selected
    // result, then move it so borrowed/same-object outputs acquire ownership.
    switch (it->kind) {
      case DictIterationKind::Keys:
        value_assign_fast(yielded, entry.first);
        break;
      case DictIterationKind::Values:
        value_assign_fast(yielded, entry.second);
        break;
      case DictIterationKind::Items:
        yielded = Value::tuple({entry.first, entry.second});
        break;
    }
    // The destination can destroy the source or iterator. Advance before that
    // assignment, and keep the result owning its data rather than borrowing
    // an entry whose storage can disappear during destination cleanup.
    ++it->index;
    done = false;
    value_move_assign_fast(out, yielded);
    return true;
  }
  auto* module = value_as_module(it->source);
  auto* klass = value_as_class(it->source);
  if (module == nullptr && klass == nullptr) {
    error = "dict iterator source is invalid";
    return false;
  }
  std::pair<Value, Value> entry;
  if (module != nullptr) {
    if (!module_entry_at(*module, it->index, entry)) return finish();
  } else if (!class_entry_at(*klass, it->index, entry)) {
    return finish();
  }
  Value yielded;
  switch (it->kind) {
    case DictIterationKind::Keys:
      value_move_assign_fast(yielded, entry.first);
      break;
    case DictIterationKind::Values:
      value_move_assign_fast(yielded, entry.second);
      break;
    case DictIterationKind::Items:
      yielded = Value::tuple({entry.first, entry.second});
      break;
  }
  ++it->index;
  done = false;
  value_move_assign_fast(out, yielded);
  return true;
}

bool mapping_len(const Value& value, Value& out, std::string& error) {
  if (const Value* source = mapping_proxy_source(value)) {
    return mapping_len(*source, out, error);
  }
  DictIterationKind kind = DictIterationKind::Keys;
  auto* dict = dict_source_from_view_or_dict(value, kind);
  if (dict != nullptr) {
    value_set_int64(out, static_cast<int64_t>(dict->entries.size()));
    return true;
  }
  if (auto* view = value_as_dict_view(value)) {
    if (auto* module = value_as_module(view->source)) {
      value_set_int64(out, static_cast<int64_t>(module_entries(*module).size()));
      return true;
    }
  }
  if (auto* module = value_as_module(value)) {
    value_set_int64(out, static_cast<int64_t>(module_entries(*module).size()));
    return true;
  }
  if (auto* klass = value_as_class(value)) {
    value_set_int64(out, static_cast<int64_t>(class_entries(*klass).size()));
    return true;
  }
  error = "object has no len()";
  return false;
}

bool mapping_contains(const Value& container, const Value& item, bool& out, std::string& error) {
  if (const Value* source = mapping_proxy_source(container)) {
    return mapping_contains(*source, item, out, error);
  }
  if (auto* klass = value_as_class(container)) {
    if (auto* string = value_as_string(item)) {
      // Class mapping proxies are probed repeatedly by inspect.getattr_static
      // and runtime Protocol checks. Avoid materializing every class entry
      // just to test one string key; retain the general path below for
      // non-string keys.
      const std::string name = string_object_to_string(*string);
      out = class_visible_name(name) && klass->attrs.find(name) != klass->attrs.end();
      return true;
    }
  }
  out = false;
  DictIterationKind kind = DictIterationKind::Keys;
  auto* dict = dict_source_from_view_or_dict(container, kind);
  std::vector<std::pair<Value, Value>> module_entries_storage;
  if (dict == nullptr) {
    ModuleObject* module = nullptr;
    if (auto* view = value_as_dict_view(container)) {
      module = value_as_module(view->source);
    } else {
      module = value_as_module(container);
    }
    if (module != nullptr) {
      module_entries_storage = module_entries(*module);
    } else if (auto* klass = value_as_class(container)) {
      module_entries_storage = class_entries(*klass);
    } else {
      error = "object is not a dict view";
      return false;
    }
  }
  const auto entry_count = dict != nullptr ? dict->entries.size() : module_entries_storage.size();
  auto entry_at = [&](size_t index) -> const std::pair<Value, Value>& {
    return dict != nullptr ? dict->entries[index] : module_entries_storage[index];
  };
  if (dict == nullptr && module_entries_storage.empty()) {
    error = "object is not a dict view";
    return false;
  }
  if (dict != nullptr && kind == DictIterationKind::Keys) {
    if (auto* string_key = value_as_string(item)) {
      size_t found = 0;
      if (dict_find_string_index(
              *dict, string_object_view(*string_key),
              string_object_hash(*string_key), found)) {
        out = true;
        return true;
      }
      if (!dict->index_has_non_string_keys) return true;
    }
    int64_t numeric_key = 0;
    if (dict_integer_key(item, numeric_key)) {
      ensure_key_indexes(*dict);
      size_t found = 0;
      if (dict_find_integer_index(*dict, numeric_key, found)) {
        out = true;
        return true;
      }
      if (!dict->index_has_other_keys) return true;
    }
  }
  if (kind == DictIterationKind::Items) {
    if (item.tag != ValueTag::Object || item.as.obj == nullptr || item.as.obj->kind != ObjectKind::Tuple) {
      return true;
    }
    auto* tuple = reinterpret_cast<TupleObject*>(item.as.obj);
    if (tuple->items.size() != 2) {
      return true;
    }
    for (size_t i = 0; i < entry_count; ++i) {
      const auto& entry = entry_at(i);
      if (value_key_equal(entry.first, tuple->items[0]) && value_key_equal(entry.second, tuple->items[1])) {
        out = true;
        return true;
      }
    }
    return true;
  }
  for (size_t i = 0; i < entry_count; ++i) {
    const auto& entry = entry_at(i);
    const Value& candidate = kind == DictIterationKind::Keys ? entry.first : entry.second;
    if (value_key_equal(candidate, item)) {
      out = true;
      return true;
    }
  }
  return true;
}

bool mapping_clear(Value& value, std::string& error) {
  if (value_as_mapping_proxy(value) != nullptr) {
    error = "'mappingproxy' object does not support clear";
    return false;
  }
  if (auto* dict = dict_storage_from_value(value)) {
    if (dict->backing_module != nullptr) {
      Value module_value;
      module_value.tag = ValueTag::Object;
      module_value.flags = kXlangValueBorrowedRefFlag;
      module_value.as.obj = &dict->backing_module->header;
      return mapping_clear(module_value, error);
    }
    // Publish the empty dictionary before releasing values that can finalize
    // and insert new entries. Their writes must survive clear() and see fresh
    // indices, rather than a vector partway through destroying its contents.
    auto removed = std::move(dict->entries);
    dict->integer_index.clear();
    dict->runtime_hash_index.clear();
    dict->runtime_hash_indexed_entry_count = 0;
    dict->intrinsic_hash_checked_entry_count = 0;
    dict->intrinsic_hash_keys_only = true;
    dict->string_index.clear();
    dict->indexed_entry_count = 0;
    dict->index_has_other_keys = false;
    dict->index_has_non_string_keys = false;
    removed.clear();
    // Ordinary clear/reuse loops should keep their entry capacity. Restore it
    // only if finalizers did not leave new entries in the published dictionary.
    if (dict->entries.empty()) dict->entries.swap(removed);
    return true;
  }
  if (auto* module = value_as_module(value)) {
    for (const auto& slot : module->slots) {
      auto* property = value_as_property(slot);
      if (property && property->native_module_runtime) {
        error = "cannot clear a module containing native properties";
        return false;
      }
    }
    for (auto& slot : module->slots) {
      value_set_invalid(slot);
    }
    module->name_to_slot.clear();
    // Extra globals can release Values that reenter compiled global lookup.
    module->version = next_class_version_tag();
    module->extra_globals.clear();
    module->name.clear();
    module->version = next_class_version_tag();
    module_sync_namespace_dict(*module);
    return true;
  }
  error = "object does not support clear";
  return false;
}

bool mapping_popitem(Value& value, Value& out, std::string& error) {
  if (auto* dict = value_as_dict(value)) {
    if (dict->backing_module != nullptr) {
      Value module_value;
      module_value.tag = ValueTag::Object;
      module_value.flags = kXlangValueBorrowedRefFlag;
      module_value.as.obj = &dict->backing_module->header;
      return mapping_popitem(module_value, out, error);
    }
    if (dict->entries.empty()) {
      error = "popitem(): dictionary is empty";
      return false;
    }
    auto entry = dict->entries.back();
    dict->entries.pop_back();
    dict->indexed_entry_count = static_cast<size_t>(-1);
    dict->runtime_hash_indexed_entry_count = static_cast<size_t>(-1);
    dict->intrinsic_hash_checked_entry_count = static_cast<size_t>(-1);
    out = Value::tuple({entry.first, entry.second});
    return true;
  }
  if (auto* module = value_as_module(value)) {
    auto entries = module_entries(*module);
    if (entries.empty()) {
      error = "popitem(): dictionary is empty";
      return false;
    }
    auto entry = entries.back();
    if (!mapping_delete_item(value, entry.first, error)) {
      return false;
    }
    out = Value::tuple({entry.first, entry.second});
    return true;
  }
  error = "object does not support popitem";
  return false;
}

Value mapping_copy(const Value& value) {
  if (const Value* source = mapping_proxy_source(value)) {
    return mapping_copy(*source);
  }
  if (auto* dict = value_as_dict(value)) {
    if (dict->backing_module != nullptr) {
      Value module_value;
      module_value.tag = ValueTag::Object;
      module_value.flags = kXlangValueBorrowedRefFlag;
      module_value.as.obj = &dict->backing_module->header;
      return mapping_copy(module_value);
    }
    return Value::dict(dict->entries);
  }
  if (auto* module = value_as_module(value)) {
    return Value::dict(module_entries(*module));
  }
  if (auto* klass = value_as_class(value)) {
    return Value::dict(class_entries(*klass));
  }
  if (auto* view = value_as_dict_view(value)) {
    if (auto* dict = value_as_dict(view->source)) {
      return Value::dict(dict->entries);
    }
    if (auto* module = value_as_module(view->source)) {
      return Value::dict(module_entries(*module));
    }
  }
  return Value::dict({});
}

} // namespace xlang3
