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

/*
One row per converted IR opcode. This file is included inside switch(in.op).
*/

XLANG3_VM_FLOW_TRACKED(LoadConst, xlang3::xlang_vm::ops::load_const(in, fn, regs, result, raise_runtime_error))
XLANG3_VM_FAST_TRACKED(Move, xlang3::xlang_vm::ops::move(in, regs))
XLANG3_VM_FAST_TRACKED(CaptureExpressions, xlang3::xlang_vm::ops::capture_expressions(in, regs))
XLANG3_VM_FLOW_TRACKED(LoadLocal, xlang3::xlang_vm::ops::load_local(in, fn, regs, locals, result, raise_unbound_local_error))
XLANG3_VM_FLOW_TRACKED_PAIR(LoadLocalPair, xlang3::xlang_vm::ops::load_local_pair(in, fn, regs, locals, result, raise_unbound_local_error))
XLANG3_VM_FLOW_TRACKED_PAIR(LoadLocalConst, xlang3::xlang_vm::ops::load_local_const(in, fn, regs, locals, result, raise_unbound_local_error))
XLANG3_VM_FLOW_TRACKED_PAIR(LoadConstPair, xlang3::xlang_vm::ops::load_const_pair(in, fn, regs, result, raise_runtime_error))
XLANG3_VM_FAST(StoreLocal, xlang3::xlang_vm::ops::store_local(in, regs, locals, frame.execution_metadata->register_last_use, ip))
XLANG3_VM_FAST(StoreLocalPair, xlang3::xlang_vm::ops::store_local_pair(in, regs, locals, frame.execution_metadata->register_last_use, ip))
XLANG3_VM_FLOW_TRACKED_B(StoreLocalLoadLocal, xlang3::xlang_vm::ops::store_local_load_local(in, fn, regs, locals, frame.execution_metadata->register_last_use, ip, result, raise_unbound_local_error))
XLANG3_VM_FLOW(MoveLocal, xlang3::xlang_vm::ops::move_local(in, fn, locals, result, ip, !debug_poll_active && !frame_observability_active))
XLANG3_VM_FLOW(AddLocalConst, xlang3::xlang_vm::ops::add_local_const(in, fn, frame, locals, result, ip, !debug_poll_active && !frame_observability_active, raise_runtime_error))
XLANG3_VM_FLOW(AddLocalLocal, xlang3::xlang_vm::ops::add_local_local(in, fn, frame, locals, result, ip, !debug_poll_active && !frame_observability_active, raise_runtime_error))
XLANG3_VM_FLOW(GuardedLocalNumericExpr, xlang3::xlang_vm::ops::guarded_local_numeric_expr(in, fn, frame, locals, result, ip, !debug_poll_active && !frame_observability_active))
XLANG3_VM_FLOW(InplaceAddLocalConst, xlang3::xlang_vm::ops::inplace_add_local_const(in, fn, runtime_, locals, result, raise_unbound_local_error, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(InplaceAddLocalLocal, xlang3::xlang_vm::ops::inplace_add_local_local(in, fn, runtime_, locals, result, raise_unbound_local_error, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(LoadCell, xlang3::xlang_vm::ops::load_cell(in, fn, regs, cells, result, raise_unbound_local_error))
XLANG3_VM_FLOW(StoreCell, xlang3::xlang_vm::ops::store_cell(in, fn, regs, locals, cells, native_call_args, frame.execution_metadata->register_last_use, frame.execution_metadata->register_loop_carried, ip, result, raise_runtime_error))
XLANG3_VM_FAST_TRACKED(LoadCellObject, xlang3::xlang_vm::ops::load_cell_object(in, regs, cells))
XLANG3_VM_FLOW_TRACKED(LoadFree, xlang3::xlang_vm::ops::load_free(in, fn, regs, fn_obj_closure, result, raise_name_error))
XLANG3_VM_FLOW(StoreFree, xlang3::xlang_vm::ops::store_free(in, regs, fn_obj_closure, result, raise_runtime_error))
XLANG3_VM_FAST_TRACKED(LoadFreeObject, xlang3::xlang_vm::ops::load_free_object(in, regs, fn_obj_closure))
XLANG3_VM_FLOW_TRACKED(LoadModuleSlot, xlang3::xlang_vm::ops::load_module_slot(in, module, runtime_, regs, globals_module, globals_, instr_cache[ip], result, raise_name_error, raise_exception_value))
XLANG3_VM_FLOW(StoreModuleSlot, xlang3::xlang_vm::ops::store_module_slot(in, module, runtime_, regs, globals_module, globals_, globals_version_, result))
XLANG3_VM_FLOW_TRACKED(LoadGlobal, xlang3::xlang_vm::ops::load_global(in, fn, runtime_, regs, globals_module, globals_, globals_version_, instr_cache[ip], result, raise_name_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED_PAIR(LoadLocalGlobal, xlang3::xlang_vm::ops::load_local_global(in, fn, runtime_, regs, locals, globals_module, globals_, globals_version_, instr_cache[ip], result, raise_unbound_local_error, raise_name_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED_PAIR(LoadGlobalLocal, xlang3::xlang_vm::ops::load_global_local(in, fn, runtime_, regs, locals, globals_module, globals_, globals_version_, instr_cache[ip], result, raise_unbound_local_error, raise_name_error, raise_exception_value))
XLANG3_VM_FLOW(StoreGlobal, xlang3::xlang_vm::ops::store_global(in, fn, runtime_, regs, globals_module, globals_, globals_version_, instr_cache[ip], result))
XLANG3_VM_FAST(DeleteLocal, xlang3::xlang_vm::ops::delete_local(in, regs, locals, native_call_args, frame.execution_metadata->register_last_use, frame.execution_metadata->register_loop_carried, ip))
XLANG3_VM_FAST(DeleteGlobal, xlang3::xlang_vm::ops::delete_global(in, fn, globals_, globals_version_, regs, native_call_args, instr_cache, frame.execution_metadata->register_last_use, frame.execution_metadata->register_loop_carried, ip))
XLANG3_VM_FLOW(DeleteModuleSlot, xlang3::xlang_vm::ops::delete_module_slot(in, module, globals_module, regs, native_call_args, instr_cache, frame.execution_metadata->register_last_use, frame.execution_metadata->register_loop_carried, ip, result, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED(LoadAttr, xlang3::xlang_vm::ops::load_attr(in, fn, module, module_owner, runtime_, regs, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(LoadLocalAttr, xlang3::xlang_vm::ops::load_local_attr(in, fn, module, module_owner, runtime_, regs, locals, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value, raise_unbound_local_error))
XLANG3_VM_FLOW_TRACKED(LoadModuleAttr, xlang3::xlang_vm::ops::load_module_attr(in, fn, module, module_owner, runtime_, regs, globals_module, globals_, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_name_error, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(StoreAttr, xlang3::xlang_vm::ops::store_attr(in, fn, module, module_owner, runtime_, regs, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(DeleteAttr, xlang3::xlang_vm::ops::delete_attr(in, fn, module, module_owner, runtime_, regs, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(LoadInstanceSlot, xlang3::xlang_vm::ops::load_instance_slot(in, runtime_, regs, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(StoreInstanceSlot, xlang3::xlang_vm::ops::store_instance_slot(in, regs, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED(LoadLocalInstanceSlot, xlang3::xlang_vm::ops::load_local_instance_slot(in, fn, runtime_, regs, locals, raise_unbound_local_error, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(LoadInstanceSlotLocal, xlang3::xlang_vm::ops::load_instance_slot_local(in, fn, runtime_, regs, locals, raise_unbound_local_error, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(StoreLocalInstanceSlot, xlang3::xlang_vm::ops::store_local_instance_slot(in, fn, regs, locals, raise_unbound_local_error, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED_REFRESH_MONITORING(Call, xlang3::xlang_vm::ops::call(in, fn, module, module_owner, runtime_, regs, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, call_builtin_type_constructor, analyze_arg_binary_function, execute_arg_binary_function, analyze_slot_constructor, execute_slot_constructor, raise_runtime_error, raise_exception_value, &locals, generator == nullptr && !resuming_pause))
XLANG3_VM_FLOW_TRACKED_REFRESH_MONITORING(CallLocal, xlang3::xlang_vm::ops::call_local(in, fn, module, module_owner, runtime_, regs, locals, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, call_builtin_type_constructor, analyze_arg_binary_function, execute_arg_binary_function, analyze_slot_constructor, execute_slot_constructor, raise_runtime_error, raise_exception_value, raise_unbound_local_error))
XLANG3_VM_FLOW_TRACKED_REFRESH_MONITORING(CallGlobal, xlang3::xlang_vm::ops::call_global(in, fn, module, module_owner, runtime_, regs, globals_module, globals_, globals_version_, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, call_builtin_type_constructor, analyze_arg_binary_function, execute_arg_binary_function, analyze_slot_constructor, execute_slot_constructor, raise_runtime_error, raise_exception_value, raise_name_error))
XLANG3_VM_FLOW_TRACKED_REFRESH_MONITORING(CallEx, xlang3::xlang_vm::ops::call_ex(in, fn, module, module_owner, frame.monitoring_code, runtime_, regs, frames, frame_count, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, call_builtin_type_constructor, raise_runtime_error, raise_exception_value, generator == nullptr && !resuming_pause))
XLANG3_VM_FLOW_TRACKED_REFRESH_MONITORING(CallMethod, xlang3::xlang_vm::ops::call_method(in, fn, module, module_owner, runtime_, regs, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, call_builtin_type_constructor, analyze_const_method, analyze_self_binary_method, execute_self_binary_method, analyze_self_slot_method, execute_self_slot_method, analyze_self_slot_const_sum_method, execute_self_slot_const_sum_method, raise_runtime_error, raise_exception_value, &frame.monitoring_code, frame_count))
XLANG3_VM_FLOW_TRACKED_REFRESH_MONITORING(CallMethodEx, xlang3::xlang_vm::ops::call_method_ex(in, fn, module, module_owner, frame.monitoring_code, runtime_, regs, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED_REFRESH_MONITORING(CallLocalMethod, xlang3::xlang_vm::ops::call_local_method(in, fn, module, module_owner, runtime_, regs, locals, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, call_builtin_type_constructor, analyze_const_method, analyze_self_binary_method, execute_self_binary_method, analyze_self_slot_method, execute_self_slot_method, analyze_self_slot_const_sum_method, execute_self_slot_const_sum_method, raise_runtime_error, raise_exception_value, raise_unbound_local_error, &frame.monitoring_code, frame_count))
XLANG3_VM_FLOW_TRACKED_REFRESH_MONITORING(CallModuleMethod, xlang3::xlang_vm::ops::call_module_method(in, fn, module, module_owner, frame.monitoring_code, runtime_, regs, globals_module, instr_cache, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(ImportModule, xlang3::xlang_vm::ops::import_module(in, fn, runtime_, regs, result, raise_import_error))
XLANG3_VM_FLOW_TRACKED(ImportModuleThru, xlang3::xlang_vm::ops::import_module_thru(in, fn, runtime_, regs, result, raise_import_error))
XLANG3_VM_FLOW_TRACKED(ImportFrom, xlang3::xlang_vm::ops::import_from(in, fn, runtime_, regs, globals_module, result, raise_import_error))
XLANG3_VM_FLOW(ImportStar, xlang3::xlang_vm::ops::import_star(in, fn, runtime_, globals_module, result, raise_import_error))
XLANG3_VM_FLOW(RawBlock, xlang3::xlang_vm::ops::raw_block(in, fn, runtime_, locals, fn_obj_closure, globals_module, globals_, globals_version_, result, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED(MakeClass, xlang3::xlang_vm::ops::make_class(in, fn, runtime_, regs, globals_module, result))
XLANG3_VM_FLOW_TRACKED(MakeFunction, xlang3::xlang_vm::ops::make_function(in, fn, runtime_, frame, ip, !debug_poll_active && !frame_observability_active, regs, globals_module, module_owner, result))
XLANG3_VM_FLOW(SetFunctionAnnotations, xlang3::xlang_vm::ops::set_function_annotations(in, fn, regs, result))
XLANG3_VM_FLOW(SetFunctionKwDefaults, xlang3::xlang_vm::ops::set_function_kwdefaults(in, fn, regs, result))
XLANG3_VM_FLOW(SetClassBase, xlang3::xlang_vm::ops::set_class_base(in, runtime_, regs, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED(MakeTuple, xlang3::xlang_vm::ops::make_tuple(in, fn, regs, result))
XLANG3_VM_FLOW_TRACKED(MakeList, xlang3::xlang_vm::ops::make_list(in, fn, regs, result))
XLANG3_VM_FLOW_TRACKED(MakeDict, xlang3::xlang_vm::ops::make_dict(in, fn, regs, result, runtime_, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(MakeSet, xlang3::xlang_vm::ops::make_set(in, fn, regs, result, runtime_, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(MakeSlice, xlang3::xlang_vm::ops::make_slice(in, regs, result))
XLANG3_VM_FLOW(ListAppend, xlang3::xlang_vm::ops::list_append(in, regs, raise_runtime_error))
XLANG3_VM_FLOW(ListExtend, xlang3::xlang_vm::ops::list_extend(in, regs, runtime_, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(DictSet, xlang3::xlang_vm::ops::dict_set(in, regs, runtime_, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(DictSetConst, xlang3::xlang_vm::ops::dict_set_const(in, fn, regs, result, runtime_, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(SetAdd, xlang3::xlang_vm::ops::set_add_op(in, regs, runtime_, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(SetUpdate, xlang3::xlang_vm::ops::set_update(in, regs, runtime_, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(TupleFromList, xlang3::xlang_vm::ops::tuple_from_list(in, regs, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED(Len, xlang3::xlang_vm::ops::len(in, runtime_, regs, instr_cache[ip], raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(GetItem, xlang3::xlang_vm::ops::get_item(in, module, module_owner, runtime_, regs, instr_cache[ip], ip, result, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(LoadLocalGetItem, xlang3::xlang_vm::ops::load_local_get_item(in, fn, module, module_owner, runtime_, regs, locals, instr_cache[ip], ip, result, make_generator_if_needed, push_frame, raise_unbound_local_error, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(GetItemConst, xlang3::xlang_vm::ops::get_item_const(in, fn, module, module_owner, runtime_, regs, instr_cache[ip], ip, result, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(GuardedLocalListGetItem, xlang3::xlang_vm::ops::guarded_local_list_get_item(in, fn, frame, regs, locals, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(GuardedLocalListAugmentConst, xlang3::xlang_vm::ops::guarded_local_list_augment_const(in, fn, frame, locals, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(WhileReversePrefixCount, xlang3::xlang_vm::ops::while_reverse_prefix_count(in, fn, frame, locals, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(ListPopFrontInsert, xlang3::xlang_vm::ops::list_pop_front_insert(in, fn, frame, locals, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(WhileResetCount, xlang3::xlang_vm::ops::while_reset_count(in, fn, frame, locals, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(GuardedLocalListCompare, xlang3::xlang_vm::ops::guarded_local_list_compare(in, fn, regs, frame, locals, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(WhileListPermutationAdvance, xlang3::xlang_vm::ops::while_list_permutation_advance(in, fn, frame, locals, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(SetItem, xlang3::xlang_vm::ops::set_item(in, module, module_owner, runtime_, regs, instr_cache, ip, result, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(ReversePrefixSliceAssign, xlang3::xlang_vm::ops::reverse_prefix_slice_assign(in, fn, frame, locals, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(DeleteItem, xlang3::xlang_vm::ops::delete_item(in, runtime_, regs, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(UnpackSequence, xlang3::xlang_vm::ops::unpack_sequence_or_local_pair(in, fn, regs, locals, runtime_, result, ip, !frame_observability_active, frame.execution_metadata->register_last_use, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(GetIter, xlang3::xlang_vm::ops::get_iter(in, runtime_, regs, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(IterNext, xlang3::xlang_vm::ops::iter_next(in, runtime_, regs, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(IterNextLocal, xlang3::xlang_vm::ops::iter_next_local(in, runtime_, regs, locals, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(ForRangeConstLocalNext, xlang3::xlang_vm::ops::for_range_const_local_next(in, fn, locals, cells, ip, result))
XLANG3_VM_FLOW_TRACKED(Add, xlang3::xlang_vm::ops::add(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(InplaceAdd, xlang3::xlang_vm::ops::inplace_add(in, runtime_, regs, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Sub, xlang3::xlang_vm::ops::sub(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Mul, xlang3::xlang_vm::ops::mul(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(MatMul, xlang3::xlang_vm::ops::matmul(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Div, xlang3::xlang_vm::ops::div(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(FloorDiv, xlang3::xlang_vm::ops::floor_div(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Mod, xlang3::xlang_vm::ops::mod(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(ModConst, xlang3::xlang_vm::ops::mod_const(in, fn, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Pow, xlang3::xlang_vm::ops::pow(in, regs, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED(BitAnd, xlang3::xlang_vm::ops::bit_and(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(BitOr, xlang3::xlang_vm::ops::bit_or(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(BitXor, xlang3::xlang_vm::ops::bit_xor(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Shl, xlang3::xlang_vm::ops::shl(in, regs, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED(Shr, xlang3::xlang_vm::ops::shr(in, regs, raise_runtime_error))
XLANG3_VM_FLOW_TRACKED(BoolAnd, xlang3::xlang_vm::ops::truth_op(in, runtime_, regs, 0, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(BoolOr, xlang3::xlang_vm::ops::truth_op(in, runtime_, regs, 1, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Compare, xlang3::xlang_vm::ops::compare(in, runtime_, regs, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(CompareJumpIfFalse, xlang3::xlang_vm::ops::compare_jump_if_false(in, runtime_, regs, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value))
XLANG3_VM_FAST_TRACKED(Is, xlang3::xlang_vm::ops::is_op(in, frame, ip, [&]() { refresh_monitoring_configuration(frame); }))
XLANG3_VM_FLOW(IsJumpIfFalse, xlang3::xlang_vm::ops::is_jump_if_false(in, frame, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, [&]() { refresh_monitoring_configuration(frame); }))
XLANG3_VM_FLOW(IsNoneJumpIfFalse, xlang3::xlang_vm::ops::is_jump_if_false(in, frame, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, [&]() { refresh_monitoring_configuration(frame); }, true))
XLANG3_VM_FLOW(IsLocalConstJumpIfFalse, xlang3::xlang_vm::ops::is_local_const_jump_if_false(in, fn, locals, ip, result, raise_unbound_local_error, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
XLANG3_VM_FLOW_TRACKED(Contains, xlang3::xlang_vm::ops::contains_dynamic(in, module, module_owner, runtime_, regs, frames, frame_count, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Not, xlang3::xlang_vm::ops::truth_op(in, runtime_, regs, 2, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(NotJumpIfFalse, xlang3::xlang_vm::ops::not_jump_if_false(in, runtime_, regs, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Neg, xlang3::xlang_vm::ops::neg(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(Invert, xlang3::xlang_vm::ops::invert(in, module, module_owner, runtime_, regs, native_call_args, ip, result, execution_lock, make_generator_if_needed, push_frame, raise_runtime_error, raise_exception_value))
#if XLANG3_INDEXED_REDUCTION_ENABLED
case ir::Op::Jump: {
  uint32_t forwarded_events = 0;
  if (in.c == indexed_reduction::kBackedgeHint && !debug_poll_active &&
      !frame_observability_active && !count_opcode_dispatches && frame.monitoring_events == 0 &&
      pending_events == 0 && indexed_reduction::enabled() &&
      indexed_reduction::try_execute(runtime_, frame, execution_lock_ticks, active_dispatch_ip,
                                     forwarded_events)) {
    if (forwarded_events != 0) {
      pending_events = forwarded_events;
      goto indexed_reduction_dispatch_polled;
    }
    continue;
  }
  const XlangVMOpFlow flow = xlang3::xlang_vm::ops::jump(
      in, fn, runtime_, regs, locals, ip,
      !frame_observability_active && (frame.monitoring_events & kSysMonitoringEventJump) == 0,
      [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); },
      raise_runtime_error, raise_exception_value);
  if (flow == XlangVMOpFlow::ContinueLoop) continue;
  if (flow == XlangVMOpFlow::ReturnResult) {
    save_generator_exception_context();
    return result;
  }
  if (flow != XlangVMOpFlow::Next) goto switch_frame;
  break;
}
#else
XLANG3_VM_FLOW(Jump, xlang3::xlang_vm::ops::jump(in, fn, runtime_, regs, locals, ip, !frame_observability_active && (frame.monitoring_events & kSysMonitoringEventJump) == 0, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value))
#endif
XLANG3_VM_FLOW(JumpIfFalse, xlang3::xlang_vm::ops::jump_if_false(in, runtime_, regs, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(MoveJumpIfFalse, xlang3::xlang_vm::ops::move_jump_if_false(in, runtime_, regs, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(MoveJumpIfTrue, xlang3::xlang_vm::ops::move_jump_if_true(in, runtime_, regs, ip, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW_TRACKED(JumpIfFalseLoadLocal, xlang3::xlang_vm::ops::jump_if_false_load_local(in, fn, runtime_, regs, locals, ip, result, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }, raise_runtime_error, raise_exception_value, raise_unbound_local_error))
XLANG3_VM_FLOW(JumpIfLocalConstFalse, xlang3::xlang_vm::ops::jump_if_local_const_false(in, fn, runtime_, locals, ip, result, raise_runtime_error, raise_exception_value, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
XLANG3_VM_FLOW(JumpIfLocalLocalFalse, xlang3::xlang_vm::ops::jump_if_local_local_false(in, fn, runtime_, locals, ip, result, raise_unbound_local_error, raise_runtime_error, raise_exception_value, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
XLANG3_VM_FAST(SetupExcept, xlang3::xlang_vm::ops::setup_except(in, exception_handlers))
XLANG3_VM_FAST(SetupWith, xlang3::xlang_vm::ops::setup_with(in, exception_handlers))
XLANG3_VM_FLOW(PopExcept, xlang3::xlang_vm::ops::pop_except(exception_handlers, result))
XLANG3_VM_FLOW(Raise, xlang3::xlang_vm::ops::raise_op(in, regs, pending_exception_cause, pending_exception_explicit_cause, current_exception, result, raise_exception_value, normalize_exception))
XLANG3_VM_FLOW(SetExceptionCause, xlang3::xlang_vm::ops::set_exception_cause(in, regs, pending_exception_cause, pending_exception_explicit_cause, result, normalize_exception))
XLANG3_VM_FLOW(Reraise, xlang3::xlang_vm::ops::reraise(current_exception, reraise_exception_value, raise_runtime_error, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
XLANG3_VM_FAST(ClearException, xlang3::xlang_vm::ops::clear_exception(runtime_, current_exception, previous_exceptions, active_exception_handler_depths, active_exception_handler_frames))
XLANG3_VM_FAST_TRACKED(LoadException, xlang3::xlang_vm::ops::load_exception(in, regs, current_exception))
XLANG3_VM_FAST_TRACKED(LoadExceptionType, xlang3::xlang_vm::ops::load_exception_type(in, runtime_, regs, current_exception))
XLANG3_VM_FAST_TRACKED(MatchException, xlang3::xlang_vm::ops::match_exception(in, regs, exception_matches))
XLANG3_VM_FAST(SetException, xlang3::xlang_vm::ops::set_exception(in, runtime_, regs, current_exception))
XLANG3_VM_FLOW(Yield, xlang3::xlang_vm::ops::yield_op(in, runtime_, regs, ip, frame, frames, frame_count, generator, result, emit_monitoring_event, emit_trace_event, emit_profile_event, raise_runtime_error))
XLANG3_VM_FLOW(Return, xlang3::xlang_vm::ops::return_op(in, regs, generator, result, finish_frame))
XLANG3_VM_FLOW(ReturnConst, xlang3::xlang_vm::ops::return_const(in, fn, generator, result, finish_frame))
XLANG3_VM_FLOW(ReturnLocal, xlang3::xlang_vm::ops::return_local(in, fn, locals, generator, result, finish_frame, raise_unbound_local_error))
XLANG3_VM_FLOW_TRACKED(Await, xlang3::xlang_vm::ops::await_op(in, runtime_, regs, ip, frame, frames, frame_count, generator, push_frame, result, emit_monitoring_event, emit_trace_event, emit_profile_event, raise_runtime_error, raise_exception_value))
XLANG3_VM_FLOW(YieldFrom, xlang3::xlang_vm::ops::yield_from(in, runtime_, regs, frame, frames, frame_count, generator, result, emit_monitoring_event, emit_trace_event, emit_profile_event, raise_runtime_error, raise_exception_value))
XLANG3_VM_FAST(Pop, xlang3::xlang_vm::ops::pop())
XLANG3_VM_FLOW(ForRangeConstLocalSum, xlang3::xlang_vm::ops::for_range_const_local_sum(in, fn, frame, locals, cells, ip, !debug_poll_active && !frame_observability_active, result))
XLANG3_VM_FLOW(ForLocalMoveAddLoop, xlang3::xlang_vm::ops::for_local_move_add_loop(in, fn, frame, runtime_, regs, locals, instr_cache, ip, !debug_poll_active && !frame_observability_active, result, raise_runtime_error, raise_exception_value, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
XLANG3_VM_FLOW(ForCallAccumulateLoop, xlang3::xlang_vm::ops::for_call_accumulate_loop(in, fn, frame, runtime_, regs, locals, instr_cache, ip, !debug_poll_active && !frame_observability_active, result, raise_runtime_error, raise_exception_value, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
XLANG3_VM_FLOW(ForConstructMethodAccumulateLoop, xlang3::xlang_vm::ops::for_construct_method_accumulate_loop(in, module, fn, frame, runtime_, regs, locals, instr_cache, ip, !debug_poll_active && !frame_observability_active, result, raise_runtime_error, raise_exception_value, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
XLANG3_VM_FLOW(ForScalarArithmeticLoop, xlang3::xlang_vm::ops::for_scalar_arithmetic_loop(in, fn, frame, runtime_, locals, ip, !debug_poll_active && !frame_observability_active, result, raise_runtime_error, raise_exception_value, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
XLANG3_VM_FLOW(ForPropertyAccessLoop, xlang3::xlang_vm::ops::for_property_access_loop(in, fn, frame, runtime_, locals, instr_cache, ip, !debug_poll_active && !frame_observability_active, result, raise_runtime_error, raise_exception_value, [&](int64_t event, const Value* arg) { return emit_monitoring_event(frame, event, arg); }))
