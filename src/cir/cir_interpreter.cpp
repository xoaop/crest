#include "cir_interpreter.hpp"
#include "common.hpp"
#include "compile.hpp"

#include <memory>

#include "context.hpp"

#include "type.hpp"

#include "package.hpp"
#include "scope.hpp"
#include "symbol.hpp"

#include "value_ops.hpp"
#include "type_check.hpp"

#include "analyser.hpp"
#include "cir_builder.hpp"
#include "path.hpp"

#include <string>
#include <filesystem>

#include "print.hpp"
#include "xoaop.h"

//
//
//

Interpreter::Interpreter(xpAllocator allocator, PackageRef pkg_ref, EvalInstance inst)
    : pkg_ref(pkg_ref),
      pkg(get_cir_package(pkg_ref)),
      eval_instance(std::move(inst)) {
    frames = make_array<BlockFrame>(allocator);
}

Interpreter::~Interpreter() {
    array_free(&frames);
    EvalInstance::free(&eval_instance);
}

//
// 分析入口
//
void analyze_package(PackageRef pkg, xpAllocator allocator) {
    DEBUG_TRACE("start analyzing package {}", get_global_string(pkg->path));

    context()->lcir_modules.get_or_insert(pkg, [&]() {
        return lcir::Module::init(permanent_allocator());
    });

    // 根 interp 跑包的顶层块
    Interpreter root(allocator, pkg, EvalInstance::make(get_cir_package(pkg), 0, allocator));
    root.analyze_block(get_cir_package(pkg)->top_blk);
    root.collect_lcir_globals();
}

//
// 顶层变量登记进 lcir 工作表
//
void Interpreter::collect_lcir_globals() {
    auto& mod = context()->lcir_modules.get_or_insert(pkg->package_ref, [&]() {
        return lcir::Module::init(permanent_allocator());
    });

    for (auto ref : pkg->block(pkg->top_blk)) {
        if (pkg->inst(ref).op != CIROperator::GlobalVariableDecl) {
            continue;
        }

        auto& gvd = pkg->inst(ref).info<CIROperator::GlobalVariableDecl>();

        if (gvd.value_inst == INVALID_INST || result_context().has_result_val(gvd.value_inst)) {
            auto key = CIRInstResultRef::init(ref);
            auto init_key = gvd.value_inst == INVALID_INST ? CIRInstResultRef::INVALID_REF
                                                           : CIRInstResultRef::init(gvd.value_inst);

            mod.globals.get_or_insert(key, [&]() {
                return lcir::GlobalVariableDecl{
                    .raw_name = lcir::mangle_name(
                        key,
                        std::optional<xpString>(get_global_string(gvd.name)),
                        false,
                        pkg->package_ref
                    ),
                    .init_result = init_key,
                    .decl_result = key,
                };
            });
        }
    }
}

static Array<CIRInstructionRef> deps_of(const CIRInstruction *inst, xpAllocator alloc);
static Array<CIRInstructionRef> targets_of(const CIRInstruction *inst, xpAllocator alloc);

void Interpreter::run() {
    run_until(0);
}

void Interpreter::run_until(isize depth) {
    while (frames.count > depth) {
        const BlockFrame& frame = frames.back();
        const CIRInstructionRef blk_key(frame.blk, pkg);

        // 块本身已有值（嵌套 return 已递送）时扫描也结束
        const bool frame_done = frame.pc.inst_index >= frame.end
                                || (frame.mark_done && result_context().has_result_val(blk_key))
                                || frame.done;

        if (frame_done) {
            // 跑完的块还没有任何结果时补一个 void 类型，作为“已分析完”标记
            if (frame.mark_done) {
                const CIRInstResult *blk_res =
                    result_context().result_ptr_in_curr_instance_and_pkg(blk_key);
                if (blk_res == nullptr || blk_res->state == CIRResultState::NothingYet) {
                    apply_result(blk_key, ResultDesc::make_type_only(easy_type(Type_void)));
                }
            }

            frames.pop_back();
            continue;
        }

        analyze_instruction();
    }
}

bool Interpreter::analyze_instruction(
    std::optional<CIROperator> expected_op, AnalyzeParams params
) {
    ASSERT_MSG(frames.count > 0, "analyze_instruction with empty frame stack");

    const CIRInstructionRef pc = frames.back().pc;
    CIRInstruction& inst = pkg->inst_mut(pc);

    DEBUG_TRACE(
        "curr pc: {}, inst: {}, src_loc: {}, evalmode: {}",
        pc,
        inst.to_string(),
        inst.src_loc,
        (int)curr_eval_mode()
    );

    if (expected_op.has_value()) {
        if (inst.op != expected_op.value()) {
            DEBUG_PANIC(
                "Expected instruction {} at pc {}, but got {}",
                to_string(expected_op.value()),
                pc,
                to_string(inst.op)
            );
        }
    }

    if (result_context().has_error(pc)) {
        frames.back().pc.advance();
        return false;
    }

    auto dep_arr = deps_of(&inst, pkg_ref->stage_allocator);

    // 自动 deps 错误传播
    for (const auto& dependent_inst_ref : dep_arr) {
        if (dependent_inst_ref == INVALID_INST) {
            continue;
        }

        if (result_context().has_error(dependent_inst_ref)) {
            Set_ResultError(pc);

            auto tmp = xpAutoArenaRestore(temp_allocator());

            auto tgt = targets_of(&inst, temp_allocator());
            for (auto& target_inst : tgt) {
                if (target_inst != INVALID_INST) {
                    Set_ResultError(target_inst);
                }
            }

            frames.back().pc.advance();
            return false;
        }
    }

    auto analyze_lambda = [&]() -> AnalyzeResult {
#define X(name)                                                                                    \
    if (inst.op == CIROperator::name) {                                                            \
        return analyze_##name(inst.info<CIROperator::name>(), pc, params);                         \
    };                                                                                             \
    /**/
        CIR_OPERATORS

#undef X
        UNREACHABLE();
    };

    AnalyzeResult r = analyze_lambda();

    apply_result(r);

    frames.back().pc.advance();

    if (r.has_error()) {
        return false;
    } else {
        return true;
    }
}

void Interpreter::analyze_instruction_at(CIRInstructionRef at_ref, std::optional<EvalMode> mode) {
    BlockFrame frame = {
        .blk = at_ref.block_ref,
        .pc = at_ref,
        .end = at_ref.inst_index + 1,
        .mode = mode.value_or(curr_eval_mode()),
        .ctx_override = frames.count > 0 ? frames.back().ctx_override : std::nullopt,
        .mark_done = false,
    };
    const isize depth = frames.count;
    frames.push_back(frame);
    run_until(depth);
}

void Interpreter::analyze_block(CIRBlockRef blk, std::optional<EvalMode> force_eval_mode) {
    const CIRInstResult *res =
        result_context().result_ptr_in_curr_instance_and_pkg(CIRInstructionRef(blk, pkg));
    if (res != nullptr && res->state >= CIRResultState::OnlyType) {
        return;
    }

    auto& block_info = pkg->block(blk);

    EvalMode mode = block_info.immediate_eval ? EvalMode::FullEval : curr_eval_mode();
    if (force_eval_mode.has_value()) {
        mode = force_eval_mode.value();
    }

    BlockFrame frame = {
        .blk = blk,
        .pc = CIRInstructionRef{blk, 0, pkg},
        .end = block_info.insts.count(),
        .mode = mode,
        .ctx_override = frames.count > 0 ? frames.back().ctx_override : std::nullopt,
        .mark_done = true,
    };

    DEBUG_TRACE(
        "analyze_block: blk={}, immediate_eval={}, forced={}, mode={}, frame_depth={}",
        blk,
        block_info.immediate_eval,
        force_eval_mode.has_value() ? (int)force_eval_mode.value() : -1,
        (int)frame.mode,
        frames.count
    );

    const isize depth = frames.count;
    frames.push_back(frame);
    run_until(depth);
}

void Interpreter::analyze_loop(CIRBlockRef blk) {
    // TODO: 实现编译期循环
    if (curr_eval_mode() == EvalMode::FullEval) {
        context()->reporter.report_error(
            pkg->inst(CIRInstructionRef{blk, 0, pkg}).src_loc,
            "compile-time loop evaluation is not yet implemented"
        );
    } else {
        analyze_block(blk, EvalMode::TypeOnly);
    }
}

Value Interpreter::eval_GetOrInitStruct(CIRInstructionRef ref) {
    ASSERT(pkg->inst(ref).op == CIROperator::GetOrInitStruct);

    auto& info = pkg->inst(ref).info<CIROperator::GetOrInitStruct>();

    TypeRef st;
    if (info.symbol != SymbolInfoRef::INVALID_REF) {
        st = unfinished_struct_type(info.decl_ast, info.symbol->name);
    } else {
        st = unfinished_anonymous_struct_type(info.decl_ast);
    }

    TypeRef tt = type_type();
    Value v = make_value(tt);
    v.type_val(st);

    return v;
}

//
// utils
//

//
// 错误传递
//
bool Interpreter::propagate_error(std::initializer_list<CIRInstructionRef> refs) {
    for (auto ref : refs) {
        if (result_context().has_error(ref)) {
            DEBUG_TRACE("propagate_error: ref: {}", ref);
            Set_ResultError(frames.back().pc);
            return true;
        }
    }
    return false;
}

bool Interpreter::propagate_error(Array<CIRInstructionRef>& refs) {
    FOR(refs) {
        if (result_context().has_error(it)) {
            Set_ResultError(frames.back().pc);
            return true;
        }
    }
    return false;
}

bool Interpreter::has_instance() const {
    return eval_instance.ctx.in_call();
}

std::optional<FuncCallKey> Interpreter::curr_cache_key() const {
    if (eval_instance.ctx.in_call()) {
        return eval_instance.ctx.call_key();
    }
    return std::nullopt;
}

const CIRResultContext& Interpreter::result_context() const {
    if (frames.count > 0 && frames.back().ctx_override.has_value()) {
        return frames.back().ctx_override.value();
    }
    return eval_instance.ctx;
}

EvalInstance *Interpreter::curr_instance() {
    return has_instance() ? &eval_instance : nullptr;
}

void Interpreter::Set_ResultError(CIRInstructionRef ref) {
    DEBUG_TRACE("Set_ResultError: ref: {}", ref);

    auto& res = result_context().result_of(ref);
    if (res.state == CIRResultState::Error) {
        return;
    }

    res.state = CIRResultState::Error;

    // 裸块句柄 {blk,-1} 的 target 就是它自己
    if (ref.is_block()) {
        return;
    }

    auto tmp = xpAutoArenaRestore(temp_allocator());
    auto tgt = targets_of(&pkg->inst(ref), temp_allocator());
    FOR(tgt) {
        if (it != INVALID_INST) {
            Set_ResultError(it);
        }
    }
}

//
// EvalMode 处理
//

EvalMode Interpreter::curr_eval_mode() const {
    if (frames.count > 0) {
        return frames.back().mode;
    }

    // 空栈 = 顶层上下文，默认类型推导
    return EvalMode::TypeOnly;
}

//
// LValue 处理
//

//
//
//

EvalInstance EvalInstance::make(CIRPackageRef callee_pkg, isize var_count, xpAllocator allocator) {
    EvalInstance inst{};
    inst.ctx = CIRResultContext::create(callee_pkg);
    inst.var_ptrs = make_array_count<Pointer>(allocator, var_count);
    for (auto&& it : inst.var_ptrs) {
        it = Pointer::make_null();
    }

    return inst;
}

void EvalInstance::free(EvalInstance *inst) {
    // var_ptrs 当前都由 arena 分配，arena 的 free 是空操作；保留统一入口
    array_free(&inst->var_ptrs);
}

// 数据流声明：委托给各 payload 的 refs()/targets()（字段枚举归结构体自己）

// 模板里 if constexpr 才真正丢弃分支：有 refs() 用，没有返回空
template <typename T> static Array<CIRInstructionRef> deps_of_info(T& payload, xpAllocator alloc) {
    if constexpr (HasRefs<T>) {
        return payload.refs(alloc);
    } else {
        return make_array<CIRInstructionRef>(alloc);
    }
}

static Array<CIRInstructionRef> deps_of(const CIRInstruction *inst, xpAllocator alloc) {
    switch (inst->op) {
#define X(name)                                                                                    \
    case CIROperator::name:                                                                        \
        return deps_of_info(inst->info<CIROperator::name>(), alloc);
        CIR_OPERATORS
#undef X
        default:
            return make_array<CIRInstructionRef>(alloc);
    }
}

// 模板里 if constexpr 才真正丢弃分支：有 targets() 用，没有返回空
template <typename T>
static Array<CIRInstructionRef> targets_of_info(T& payload, xpAllocator alloc) {
    if constexpr (HasTargets<T>) {
        return payload.targets(alloc);
    } else {
        return make_array<CIRInstructionRef>(alloc);
    }
}

static Array<CIRInstructionRef> targets_of(const CIRInstruction *inst, xpAllocator alloc) {
    switch (inst->op) {
#define X(name)                                                                                    \
    case CIROperator::name:                                                                        \
        return targets_of_info(inst->info<CIROperator::name>(), alloc);
        CIR_OPERATORS
#undef X
        default:
            return make_array<CIRInstructionRef>(alloc);
    }
}

// 把一个被引用的函数值登记进 lcir 工作表：owner 包发定义，跨包引用在调用方补声明。
// 纯编译期函数、编译期调用里顺带重分析的函数都不发运行期符号。
void Interpreter::capture_lcir_function(CIRInstResultRef fk) {
    // 编译期执行（FullEval）里顺带重分析的函数不是运行期单态，跳过。
    // TypeOnly 分析的是运行期函数体（含编译期函数返回的闭包体），其中引用的
    // 函数必须登记，否则 phase1 不会在调用方模块声明它，phase2 生成调用时崩溃。
    // 真 $T 实例 is_generic_instance=true 无论哪种模式都收。
    if (has_instance() && curr_eval_mode() == EvalMode::FullEval
        && !curr_cache_key()->is_generic_instance) {
        return;
    }

    const auto& finst = fk.inst_ref.pkg->inst(fk.inst_ref);
    if (finst.op != CIROperator::FunctionDecl) {
        return;
    }
    const auto& fdecl = finst.info<CIROperator::FunctionDecl>();

    auto ctx = CIRResultContext::create(fk.inst_ref.pkg);
    if (fk.result_instance != CIRResultInstanceRef::INVALID_REF) {
        ctx.enter_call_instance(fk.result_instance);
    }
    if (is_pure_comptime_func(fdecl, ctx)) {
        return;
    }

    const bool has_symbol = fdecl.symbol != SymbolInfoRef::INVALID_REF;
    const xpString nm = lcir::mangle_name(
        fk,
        has_symbol ? std::optional<xpString>(get_global_string(fdecl.symbol->name)) : std::nullopt,
        fdecl.is_extern_c,
        fk.inst_ref.pkg->package_ref
    );

    const auto owner = fk.inst_ref.pkg->package_ref;
    const auto caller = pkg->package_ref;
    const bool is_instance = fk.result_instance != CIRResultInstanceRef::INVALID_REF;

    // owner 侧：由 owner 发定义。extern_c/builtin 只声明；实例/匿名走 COMDAT；具名普通定义
    {
        auto& owner_mod = context()->lcir_modules.get_or_insert(owner, [&]() {
            return lcir::Module::init(permanent_allocator());
        });

        owner_mod.functions.get_or_insert(fk, [&]() {
            // 文件作用域（#under_is_file_scope）下的 extern_C 定义包外不可见，
            // 符号按内部链接发，两个包各写一个同名函数不会在链接期冲突。
            const bool is_internal = fdecl.is_extern_c && has_symbol
                                     && fdecl.symbol.scope != ScopeRef::INVALID_REF
                                     && fdecl.symbol.scope->scope_type == ScopeType::File;

            // 纯声明（extern_C/builtin 无体、跨包引用）不生成代码；
            // 带体就是定义，extern_C 的定义同样要发出去给 C 链接。
            lcir::FunctionDecl::Linkage linkage;
            if (fdecl.body_inst == INVALID_INST) {
                linkage = lcir::FunctionDecl::Linkage::PureDeclaration;
            } else if (is_internal) {
                // 文件作用域下的 extern_C 定义：符号不出包
                linkage = lcir::FunctionDecl::Linkage::InternalDefinition;
            } else if (is_instance || !has_symbol) {
                linkage = lcir::FunctionDecl::Linkage::MergableDefinition;
            } else {
                linkage = lcir::FunctionDecl::Linkage::Definition;
            }

            return lcir::FunctionDecl{
                .linkage = linkage,
                .raw_name = nm,
                .decl_result = fk,
            };
        });
    }

    // 调用方侧：跨包引用补一条声明，本模块 phase1 才能声明它
    if (owner != caller) {
        auto& caller_mod = context()->lcir_modules.get_or_insert(caller, [&]() {
            return lcir::Module::init(permanent_allocator());
        });

        caller_mod.functions.get_or_insert(fk, [&]() {
            return lcir::FunctionDecl{
                .linkage = lcir::FunctionDecl::Linkage::PureDeclaration,
                .raw_name = nm,
                .decl_result = fk,
            };
        });
    }
}

void Interpreter::apply_result(CIRInstructionRef ref, const ResultDesc& result) {
    if (result.state == CIRResultState::Error) {
        Set_ResultError(ref); // 自动标记 targets
        return;
    }
    auto& res = result_context().result_of(ref);
    if (result.state == CIRResultState::OnlyType) {
        ASSERT_MSG(result.type() != nullptr, "cannot set result type to null");
        res.set_type(result.type());
        res.set_actual_type(
            result.actual_type()
        ); // 传播实际类型（IdentRef/Deref 仅 type 时仍需 *logical 供 codegen）
        res.value_kind = result.value_kind;
        if (result.implicit_type.has_value()) {
            res.implicit_type = result.implicit_type;
        }
        return;
    } else if (result.state == CIRResultState::WholeValue) {
        ASSERT_MSG(result.type() != nullptr, "cannot set result type to null");

        res.set_type(result.type());
        res.set_val(result.val_ref());
        res.value_kind = result.value_kind;
        if (result.implicit_type.has_value()) {
            res.implicit_type = result.implicit_type;
        }

        return;
    }
}

void Interpreter::apply_result(const AnalyzeResult& result) {
    for (auto& w : result.writes) {
        apply_result(w.ref, w.result);

        // 可达性捕获：被引用的函数值进 lcir 工作表（与 apply_result 平级，不塞进它内部）
        if (w.result.state == CIRResultState::WholeValue
            && is_function_type(w.result.val_ref().type)) {
            capture_lcir_function(w.result.val_ref().func_val().func_key);
        }
    }
}

// 报错辅助：report_error + 返回 make_error()
template <typename... Args>
ResultDesc inst_error(CIRInstructionRef pc_ref, std::format_string<Args...> fmt, Args&&...args) {
    context()->reporter.report_error(inst(pc_ref).src_loc, fmt, std::forward<Args>(args)...);
    return ResultDesc::make_error();
}

AnalyzeResult::AnalyzeResult()
    : writes(make_array<ResultWrite>(permanent_allocator())) {
}

AnalyzeResult::AnalyzeResult(ResultDesc result, CIRInstructionRef ref) {
    writes = make_array<ResultWrite>(permanent_allocator());
    writes.push_back({ref, result});
}

// 便捷：构造单个结果写入的 AnalyzeResult（写到指定指令）
static AnalyzeResult make_result(CIRInstructionRef ref, ResultDesc result) {
    AnalyzeResult r;
    r.writes = make_array<ResultWrite>(permanent_allocator());
    r.writes.push_back({ref, result});
    return r;
}

// 便捷：构造多个结果写入的 AnalyzeResult（{ref, result} 列表，单/多结果统一入口）
static AnalyzeResult make_result(std::initializer_list<ResultWrite> writes) {
    AnalyzeResult r;
    r.writes = make_array<ResultWrite>(permanent_allocator());
    for (auto& w : writes) {
        r.writes.push_back(w);
    }
    return r;
}

// handler: ConstantValue
AnalyzeResult Interpreter::analyze_ConstantValue(
    const CIRConstantValueInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    Value val = info.value;
    return make_result(pc_ref, ResultDesc::make_value(val.type, val));
}

// handler: StringLiteral
AnalyzeResult Interpreter::analyze_StringLiteral(
    const CIRStringLiteralInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    // 从 IdentVal 依赖获取 string 类型（由 std/builtin/string.cst 注册并解析）
    const auto string_val =
        result_context().result_value_opt(info.string_type_inst).value_or(make_value());
    if (!string_val) {
        return {};
    }

    TypeRef string_type = string_val.type_val();
    if (string_type == nullptr) {
        return make_result(pc_ref, ResultDesc::make_error());
    }

    Value v = make_value(string_type);
    Array<Value> field_values = make_array<Value>(permanent_allocator());

    // 字面量字节就是普通的 comptime 值：permanent 的 [count+1]u8（末尾补 0），data 指向它
    const TypeRef char_type = string_type->struct_info.struct_fields[0].type->pointed_type;
    Array<Value> bytes = make_array<Value>(permanent_allocator());
    FOR_0_TO(info.count) {
        Value b = make_value(char_type);
        b.integer_val(cast(u8) get_global_string(info.str)[it]);
        bytes.push_back(b);
    }
    Value terminator = make_value(char_type);
    terminator.integer_val(0);
    bytes.push_back(terminator);

    const auto byte_array =
        context()->static_values.alloc_value(array_type(char_type, info.count + 1));
    byte_array->array_element_values(bytes);

    Value data_field = make_value(string_type->struct_info.struct_fields[0].type);
    data_field.pointer_val(Pointer::make_slot(byte_array));
    field_values.push_back(data_field);

    Value count_field = make_value(string_type->struct_info.struct_fields[1].type);
    count_field.integer_val(info.count);
    field_values.push_back(count_field);

    v.struct_fields_val(field_values);

    return make_result(pc_ref, ResultDesc::make_value(string_type, v));
}

// handler: PointerType
AnalyzeResult Interpreter::analyze_PointerType(
    const CIRPointerTypeInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef pointed_inst = info.pointed_type_inst;

    TypeRef pointed_type = result_context().result_type_opt(pointed_inst).value_or(INVALID_TYPE);
    if (!pointed_type) {
        return {};
    }

    if (!is_type_type(pointed_type)) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref, "指针类型需要一个类型参数，但收到 '{}'", pkg->inst(pointed_inst).to_string()
            )
        );
    }

    if (result_context().should_eval_for_lazy_eval({pointed_inst})) {
        TypeRef pointed = result_context().result_value_opt(pointed_inst).value().type_val();
        if (pointed == nullptr) {
            return make_result(pc_ref, inst_error(pc_ref, "指针类型需要一个具体的类型参数"));
        }

        Value result = make_value(type_type());
        result.type_val(pointer_type(pointed));
        return make_result(pc_ref, ResultDesc::make_value(result));
    }

    return make_result(pc_ref, ResultDesc::make_type_only(type_type()));
}

// handler: LoadLValToRVal
AnalyzeResult Interpreter::analyze_LoadLValToRVal(
    const CIRLoadLValToRValInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef ptr_inst = info.ptr_inst;

    if (result_context().is_lvalue(ptr_inst)) {
        TypeRef loaded_type = result_context().result_type_opt(ptr_inst).value_or(INVALID_TYPE);
        if (!loaded_type) {
            return {};
        }

        if (has_instance() && result_context().should_eval_for_lazy_eval({ptr_inst})) {
            Pointer ptr = result_context().result_value_opt(ptr_inst).value().pointer_val();
            if (ptr.is_null()) {
                return make_result(pc_ref, inst_error(pc_ref, "解引用空指针"));
            }
            // 深拷一份：结果自己持有数据，不跟槽里的数组共享
            Value val = clone_value(ptr.load(loaded_type), permanent_allocator());
            return make_result(pc_ref, ResultDesc::make_value(loaded_type, val));
        }
        return make_result(pc_ref, ResultDesc::make_type_only(loaded_type));
    }

    DEBUG_PANIC("LoadLValToRVal 的操作数只可能是 lvalue");
    return {};
}

AnalyzeResult Interpreter::analyze_Deref(
    const CIRDerefInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef ptr_inst = info.operand_inst;

    const auto ptr_type = result_context().result_type_opt(ptr_inst).value_or(INVALID_TYPE);
    if (!ptr_type) {
        return {};
    }
    if (!is_pointer_type(ptr_type)) {
        return make_result(
            pc_ref, inst_error(pc_ref, "不能解引用非指针类型，实际类型 '{}'", ptr_type->name())
        );
    }

    // NOTE: 隐式约定, 既然已经保证了是指针类型, 那么就可以保证 pointed_type 不为 null
    // 且actual_type 一定是 *ptr_type, 所以也可以保证 actual_pointed 不为 null
    TypeRef pointed = ptr_type->pointed_type;
    TypeRef actual_pointed = result_context().result_of(ptr_inst).actual_type()->pointed_type;

    auto res = ResultDesc::make_type_only(pointed);
    res.set_actual_type(actual_pointed);
    res.value_kind = result_context().result_of(ptr_inst).value_kind; // 继承属性

    if (curr_eval_mode() == EvalMode::FullEval && has_instance()
        && result_context().has_result_val(ptr_inst)) {
        Pointer ptr = result_context().result_value_opt(ptr_inst).value().pointer_val();
        if (ptr.is_null()) {
            return make_result(pc_ref, inst_error(pc_ref, "解引用空指针"));
        }
        Value val = clone_value(ptr.load(pointed), permanent_allocator());
        res.set_val(val);
    }

    return make_result(pc_ref, res);
}

// handler: Unary
AnalyzeResult Interpreter::analyze_Unary(
    const CIRUnaryInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    auto op = info.op;
    auto operand_inst = info.operand_inst;

    const auto operand_type = result_context().result_type_opt(operand_inst).value_or(INVALID_TYPE);
    if (!operand_type) {
        return {};
    }

    //
    // 确定结果类型
    //
    TypeRef result_type;
    if (op == TokenType::Exclamation) {
        result_type = easy_type(Type_bool);
    } else if (op == TokenType::Minus) {
        result_type = operand_type;
    } else if (op == TokenType::Tilde) {
        result_type = operand_type; // 按位取反：结果类型同操作数
    } else {
        return make_result(pc_ref, inst_error(pc_ref, "未知的一元运算符"));
    }

    //
    // 类型检查
    //
    if (op == TokenType::Minus) {
        if (!(is_integer_or_untyped_type(operand_type) || is_float_or_untyped_type(operand_type))) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "一元负号要求数值类型操作数，实际类型 '{}'", operand_type->name()
                )
            );
        }
    } else if (op == TokenType::Exclamation) {
        if (operand_type != easy_type(Type_bool)) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "逻辑非要求布尔类型操作数，实际类型 '{}'", operand_type->name())
            );
        }
    } else if (op == TokenType::Tilde) {
        if (!is_integer_or_untyped_type(operand_type)) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "按位取反要求整数类型操作数，实际类型 '{}'", operand_type->name()
                )
            );
        }
    }

    ASSERT(result_type != nullptr);

    if (result_context().should_eval_for_lazy_eval({operand_inst})) {
        Value operand_val = result_context().result_value_opt(operand_inst).value();

        ValueResult exec_res = exec_unary(operand_val, op);
        if (exec_res.is_err()) {
            return make_result(pc_ref, inst_error(pc_ref, "一元表达式求值失败"));
        }

        Value result_val = exec_res.as_ok();
        return make_result(pc_ref, ResultDesc::make_value(result_type, result_val));
    }

    return make_result(pc_ref, ResultDesc::make_type_only(result_type));
}

// handler: Cast
AnalyzeResult Interpreter::analyze_Cast(
    const CIRCastInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    auto expr_inst = info.expr_inst;
    auto target_type_inst = info.target_type_inst;

    if (!result_context().has_result_val(target_type_inst)) {
        return {};
    }

    const auto expr_type = result_context().result_type_opt(expr_inst).value_or(INVALID_TYPE);
    if (!expr_type) {
        return {};
    }
    TypeRef target_type = result_context().result_value_opt(target_type_inst).value().type_val();

    // slice 的 .ptr 需要稳定地址，数组转 slice 要求操作数是 lvalue
    const bool array_to_slice_without_lvalue = is_array_type(expr_type)
                                               && is_slice_struct_type(target_type)
                                               && !result_context().is_lvalue(expr_inst);

    if (!check_explicit_type_cast(expr_type, target_type) || array_to_slice_without_lvalue) {
        // 数字转 bool 会被 check_explicit_type_cast 一并拒绝，这里给出更具体的说明
        if (target_type->kind == Type_bool) {
            return make_result(
                pc_ref, inst_error(pc_ref, "不能把 '{}' 转换成 bool", expr_type->name())
            );
        }
        return make_result(
            pc_ref,
            inst_error(
                pc_ref,
                "不能在这些类型之间进行转换：'{}' → '{}'",
                expr_type->name(),
                target_type->name()
            )
        );
    }

    TypeRef result_type = target_type;
    ASSERT(result_type != nullptr);

    if (result_context().should_eval_for_lazy_eval({expr_inst})) {
        Value expr_val = result_context().result_value_opt(expr_inst).value();

        ValueResult exec_res = exec_cast(expr_val, target_type);
        if (exec_res.is_err()) {
            return make_result(pc_ref, inst_error(pc_ref, "转换表达式求值失败"));
        }

        Value result_val = exec_res.as_ok();
        return make_result(pc_ref, ResultDesc::make_value(result_type, result_val));
    }

    return make_result(pc_ref, ResultDesc::make_type_only(result_type));
}

// handler: ArrayType
AnalyzeResult Interpreter::analyze_ArrayType(
    const CIRArrayTypeInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    if (curr_eval_mode() == EvalMode::FullEval
        || result_context().should_eval_for_lazy_eval({info.count_inst})) {
        const auto element_type_val =
            result_context().result_value_opt(info.element_type_inst).value_or(make_value());
        if (!element_type_val) {
            return {};
        }
        if (element_type_val.type != type_type()) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "数组类型需要一个类型参数，实际收到 '{}'", element_type_val.type->name()
                )
            );
        }

        TypeRef elem_type = element_type_val.type_val();

        // count 未求值（变量/错误表达式）时 FullEval 下会 panic，这里显式报错
        if (!result_context().has_result_val(info.count_inst)) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "数组长度必须是编译期常量，实际 '{}' 未求值",
                    pkg->inst(info.count_inst).to_string()
                )
            );
        }

        Value count_val = result_context().result_value_opt(info.count_inst).value();
        if (!is_integer_or_untyped_type(count_val.type)) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "数组长度必须是整数类型，实际 '{}'", count_val.type->name())
            );
        }
        i128 count = count_val.integer_val();

        TypeRef arr_type = array_type(elem_type, count);
        TypeRef meta = type_type();

        Value result = make_value(meta);
        result.type_val(arr_type);
        return make_result(pc_ref, ResultDesc::make_value(result));
    }

    return {}; // 非 FullEval 不写结果（与原代码一致）
}

// handler: SliceType
AnalyzeResult Interpreter::analyze_SliceType(
    const CIRSliceTypeInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    if (!result_context().has_result_val(info.element_type_inst)) {
        return make_result(pc_ref, ResultDesc::make_type_only(type_type()));
    }

    if (result_context().result_type_opt(info.element_type_inst).value() != type_type()) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref,
                "切片类型需要一个类型参数，实际收到 '{}'",
                result_context().result_type_opt(info.element_type_inst).value()->name()
            )
        );
    }

    TypeRef elem_type =
        result_context().result_value_opt(info.element_type_inst).value().type_val();

    TypeRef slice_type = slice_type_as_struct(elem_type);
    TypeRef meta = type_type();

    Value result = make_value(meta);
    result.type_val(slice_type);
    return make_result(pc_ref, ResultDesc::make_value(result));
}

// handler: FuncType
AnalyzeResult Interpreter::analyze_FuncType(
    const CIRFuncTypeInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    Array<TypeRef> param_types = make_array<TypeRef>(permanent_allocator());
    defer(array_free(&param_types));

    FOR(info.param_type_insts) {
        if (!result_context().has_result_val(it)) {
            return make_result(pc_ref, ResultDesc::make_type_only(type_type()));
        }
        if (result_context().result_type_opt(it).value() != type_type()) {
            return make_result(
                pc_ref, inst_error(pc_ref, "函数类型第 {} 个参数需要一个类型参数", it_index)
            );
        }
        TypeRef pt = result_context().result_value_opt(it).value().type_val();
        param_types.push_back(pt);
    }

    if (!result_context().has_result_val(info.return_type_inst)) {
        return make_result(pc_ref, ResultDesc::make_type_only(type_type()));
    }
    if (result_context().result_type_opt(info.return_type_inst).value() != type_type()) {
        return make_result(pc_ref, inst_error(pc_ref, "函数类型需要一个类型参数作为返回类型"));
    }
    TypeRef return_type =
        result_context().result_value_opt(info.return_type_inst).value().type_val();

    TypeRef func_type = function_type(param_types, return_type, info.is_extern_c);
    TypeRef meta = type_type();

    Value result = make_value(meta);
    result.type_val(func_type);
    return make_result(pc_ref, ResultDesc::make_value(result));
}

// handler: TypeOfInstResult
AnalyzeResult Interpreter::analyze_TypeOfInstResult(
    const CIRTypeOfInstResultInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    auto target_inst = info.target_inst;

    // 目标是 $T 模板的未解析函数值：签名待实例化，类型未知，依赖未就绪 → 等
    if (result_context().has_result_val(target_inst)
        && result_context().result_value_opt(target_inst).value().is_unresolved_func_val()) {
        return make_result(pc_ref, ResultDesc::make_type_only(type_type()));
    }

    auto target_type = result_context().result_type_opt(target_inst).value_or(INVALID_TYPE);
    if (!target_type) {
        return {};
    }
    // 如果目标结果本身就是 type value（如泛型 Call 返回的编译期类型），
    // 提取其内部的实际类型，而非把 type_type() 当作变量类型
    if (target_type == type_type() && result_context().has_result_val(target_inst)) {
        target_type = result_context().result_value_opt(target_inst).value().type_val();
    }
    TypeRef meta = type_type();

    Value result = make_value(meta);
    result.type_val(target_type);
    return make_result(pc_ref, ResultDesc::make_value(result));
}

// handler: Hook（内建口子，按 name 硬编码分派；不走泛型/常量实参那套）
AnalyzeResult Interpreter::analyze_Hook(
    const CIRHookInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    if (info.name == context()->known_global_strings.typeof_builtin) {
        return hook_typeof(info, pc_ref);
    } else if (info.name == context()->known_global_strings.sizeof_builtin) {
        return hook_sizeof(info, pc_ref);
    } else if (info.name == context()->known_global_strings.field_count_builtin) {
        return hook_field_count(info, pc_ref);
    } else if (info.name == context()->known_global_strings.compile_error_builtin) {
        return hook_compile_error(info, pc_ref);
    } else {
        return make_result(
            pc_ref, inst_error(pc_ref, "未知内建 '{}'", get_global_string(info.name))
        );
    }
}

AnalyzeResult Interpreter::hook_typeof(const CIRHookInfo& info, CIRInstructionRef pc_ref) {
    if (info.arg_insts.count != 1) {
        return make_result(pc_ref, inst_error(pc_ref, "typeof 需要恰好 1 个参数"));
    }
    if (!result_context().has_result_type(info.arg_insts[0])) {
        return {}; // 未就绪，等下一轮
    }
    // 不抽取：实参是普通值取其类型，实参本身是类型值则得到 'type'
    const auto t = result_context().result_type_opt(info.arg_insts[0]).value();
    auto v = make_value(type_type());
    v.type_val(t);
    return make_result(pc_ref, ResultDesc::make_value(v));
}

AnalyzeResult Interpreter::hook_sizeof(const CIRHookInfo& info, CIRInstructionRef pc_ref) {
    if (info.arg_insts.count != 1) {
        return make_result(pc_ref, inst_error(pc_ref, "sizeof 需要恰好 1 个参数"));
    }
    if (!result_context().has_result_val(info.arg_insts[0])) {
        return {};
    }
    const auto av = result_context().result_value_opt(info.arg_insts[0]).value();
    if (!is_type_type(av.type)) {
        return make_result(pc_ref, inst_error(pc_ref, "sizeof 需要类型参数"));
    }
    auto v = make_value(easy_type(Type_usize));
    v.integer_val(type_size_of(av.type_val()));
    return make_result(pc_ref, ResultDesc::make_value(v));
}

AnalyzeResult Interpreter::hook_field_count(const CIRHookInfo& info, CIRInstructionRef pc_ref) {
    if (info.arg_insts.count != 1) {
        return make_result(pc_ref, inst_error(pc_ref, "field_count 需要恰好 1 个参数"));
    }

    if (!result_context().has_result_val(info.arg_insts[0])) {
        return {};
    }

    const auto av = result_context().result_value_opt(info.arg_insts[0]).value();
    if (!is_type_type(av.type)) {
        return make_result(pc_ref, inst_error(pc_ref, "field_count 需要类型参数"));
    }

    TypeRef t = av.type_val();
    if (!is_struct_type(t)) {
        return make_result(
            pc_ref, inst_error(pc_ref, "field_count 只支持结构体类型，实际 '{}'", t->name())
        );
    }

    auto v = make_value(easy_type(Type_isize));
    v.integer_val(t->struct_info.struct_fields.count);
    return make_result(pc_ref, ResultDesc::make_value(v));
}

AnalyzeResult Interpreter::hook_compile_error(const CIRHookInfo& info, CIRInstructionRef pc_ref) {
    if (info.arg_insts.count != 1) {
        return make_result(pc_ref, inst_error(pc_ref, "compile_error 需要恰好 1 个参数"));
    }

    if (!result_context().has_result_val(info.arg_insts[0])) {
        return {};
    }

    const auto av = result_context().result_value_opt(info.arg_insts[0]).value();
    if (!is_slice_struct_type(av.type)) {
        return make_result(pc_ref, inst_error(pc_ref, "compile_error 需要 []u8 参数"));
    }

    const auto data = av.struct_field_val(0).pointer_val();
    const isize count = static_cast<isize>(av.struct_field_val(1).integer_val());

    std::string msg;
    FOR_0_TO(count) {
        const auto elem = data.is_null() ? INVALID_VALUE : data.slot->element_ref(it);
        if (elem == INVALID_VALUE) {
            break;
        }
        msg.push_back(static_cast<char>(elem->integer_val()));
    }

    return make_result(pc_ref, inst_error(pc_ref, "{}", msg));
}

// handler: FieldTypeOfStruct
AnalyzeResult Interpreter::analyze_FieldTypeOfStruct(
    const CIRFieldTypeOfStructInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    if (!result_context().has_result_val(info.struct_type_inst)) {
        return {};
    }
    TypeRef st = result_context().result_value_opt(info.struct_type_inst).value().type_val();

    if (!is_struct_type(st)) {
        return make_result(
            pc_ref, inst_error(pc_ref, "不能从非结构体类型获取字段类型，实际类型 '{}'", st->name())
        );
    }

    isize field_index = info.field_index;
    if (info.field_name != GLOBAL_STRING_NONE) {
        field_index = struct_field_index(st, info.field_name);
        if (field_index < 0) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "结构体没有字段 '{}'",
                    get_global_string(info.field_name)
                )
            );
        }
    }

    if (field_index < 0 || field_index >= st->struct_info.struct_fields.count) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref,
                "结构体字段索引越界（索引 {}，字段数 {}）",
                field_index,
                st->struct_info.struct_fields.count
            )
        );
    }
    TypeRef field_type = st->struct_info.struct_fields[field_index].type;
    TypeRef meta = type_type();

    Value result = make_value(meta);
    result.type_val(field_type);
    return make_result(pc_ref, ResultDesc::make_value(result));
}

// handler: FuncParamType
AnalyzeResult Interpreter::analyze_FuncParamType(
    const CIRFuncParamTypeInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    // 依赖未就绪，等下一轮（同 FieldTypeOfStruct）
    if (!result_context().has_result_val(info.type_of_func_type_inst)) {
        return {};
    }

    TypeRef func_type =
        result_context().result_value_opt(info.type_of_func_type_inst).value().type_val();

    if (is_pointer_type(func_type) && is_function_type(func_type->pointed_type)) {
        func_type = func_type->pointed_type;
    }

    if (!is_function_type(func_type)) {
        return make_result(
            pc_ref,
            inst_error(pc_ref, "不能从非函数类型获取参数类型，实际类型 '{}'", func_type->name())
        );
    }

    auto& param_types = func_type->function_info.param_types;

    TypeRef param_type;
    if (info.param_index < param_types.count) {
        param_type = param_types[info.param_index];
    } else {
        // 越界: 只有变参函数才允许，视为 var_arg
        bool any_var_arg = false;
        FOR(param_types) {
            if (it == easy_type(Type_var_arg_c)) {
                any_var_arg = true;
                break;
            }
        }
        if (!any_var_arg) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "参数索引 {} 越界（函数共有 {} 个参数）",
                    info.param_index,
                    param_types.count
                )
            );
        }
        param_type = easy_type(Type_var_arg_c);
    }

    TypeRef meta = type_type();
    Value result = make_value(meta);
    result.type_val(param_type);
    return make_result(pc_ref, ResultDesc::make_value(result));
}

// 位置式匿名结构体的字段名：纯数字不可能是标识符，不会和用户字段撞名
static GlobalStringIndex positional_anon_field_name(isize index) {
    std::string name = std::to_string(index);
    return get_or_insert_global_string(name.c_str());
}

// handler: AnonStructType
AnalyzeResult Interpreter::analyze_AnonStructType(
    const CIRAnonStructTypeInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    if (!result_context().has_result_val(info.field_type_insts)) {
        return make_result(pc_ref, ResultDesc::make_type_only(type_type()));
    }

    Array<StructField> fields = make_array<StructField>(type_allocator());
    FOR(info.field_type_insts) {
        CIRInstructionRef field_type_inst = it;
        TypeRef field_inst_type = result_context().result_type_opt(field_type_inst).value();
        if (field_inst_type != type_type()) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "匿名结构体字段需要类型，实际收到 '{}'", field_inst_type->name())
            );
        }

        TypeRef field_type = result_context().result_value_opt(field_type_inst).value().type_val();
        fields.push_back(StructField{positional_anon_field_name(it_index), field_type});
    }

    Type t = {};
    t.kind = Type_struct;
    t.struct_info.struct_fields = fields;
    t.struct_info.hash_key.fields = t.struct_info.struct_fields.data;
    t.struct_info.hash_key.field_count = t.struct_info.struct_fields.count;
    TypeRef st = get_or_add_type(t);

    TypeRef meta = type_type();
    Value result = make_value(meta);
    result.type_val(st);
    return make_result(pc_ref, ResultDesc::make_value(result));
}

// handler: StructInit
AnalyzeResult Interpreter::analyze_StructInit(
    const CIRStructInitInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    const bool has_type = info.struct_type_inst != INVALID_INST;
    TypeRef st = nullptr;

    if (has_type) {
        if (!result_context().has_result_val(info.struct_type_inst)) {
            return {};
        }

        st = result_context().result_value_opt(info.struct_type_inst).value().type_val();
        // ASSERT(is_struct_type(st));
        if (!is_struct_type(st)) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "你不能把非结构体类型 '{}' 当作结构体来初始化", st->name())
            );
        }
    }

    const bool named = info.field_names.count > 0 && info.field_names[0] != GLOBAL_STRING_NONE;
    FOR(info.field_names) {
        if ((it != GLOBAL_STRING_NONE) != named) {
            return make_result(pc_ref, inst_error(pc_ref, "结构体初始化不能混用具名和位置值"));
        }
    }

    FOR(info.field_init_insts) {
        if (!result_context().has_result_type(it)) {
            return {};
        }
    }

    // 匿名字段类型由值推导
    if (!has_type) {
        Array<StructField> fields = make_array<StructField>(type_allocator());
        FOR(info.field_init_insts) {
            TypeRef field_type = result_context().result_type_opt(it).value();
            if (is_untyped_type(field_type)) {
                if (result_context().has_result_val(it)) {
                    Value field_val = result_context().result_value_opt(it).value();
                    field_type = get_compliable_const_type(field_val);
                } else {
                    field_type = default_certain_type_for_untyped_type(field_type);
                }
            }
            const GlobalStringIndex field_name =
                named ? info.field_names[it_index] : positional_anon_field_name(it_index);
            fields.push_back(StructField{field_name, field_type});
        }

        // 建类型前查重
        FOR(fields) {
            for (isize j = 0; j < it_index; j++) {
                if (fields[j].name == it.name) {
                    return make_result(
                        pc_ref,
                        inst_error(pc_ref, "结构体字段 '{}' 重复初始化", get_global_string(it.name))
                    );
                }
            }
        }

        Type t = {};
        t.kind = Type_struct;
        t.struct_info.struct_fields = fields;
        t.struct_info.hash_key.fields = t.struct_info.struct_fields.data;
        t.struct_info.hash_key.field_count = t.struct_info.struct_fields.count;

        st = get_or_add_type(t);
    }

    if (!named && info.field_init_insts.count != st->struct_info.struct_fields.count) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref,
                "结构体初始化字段数量与结构体定义不匹配（{} vs {}）",
                info.field_init_insts.count,
                st->struct_info.struct_fields.count
            )
        );
    }

    // 每个初始化项落到哪个字段
    Array<isize> field_indices = make_array<isize>(temp_allocator());
    if (named) {
        Array<bool> assigned = make_array<bool>(temp_allocator());
        FOR(st->struct_info.struct_fields) {
            assigned.push_back(false);
        }

        FOR(info.field_names) {
            const GlobalStringIndex field_name = it;
            const isize field_index = struct_field_index(st, field_name);
            if (field_index < 0) {
                return make_result(
                    pc_ref, inst_error(pc_ref, "结构体没有字段 '{}'", get_global_string(field_name))
                );
            }
            if (assigned[field_index]) {
                return make_result(
                    pc_ref,
                    inst_error(pc_ref, "结构体字段 '{}' 重复初始化", get_global_string(field_name))
                );
            }
            assigned[field_index] = true;
            field_indices.push_back(field_index);
        }
    } else {
        FOR(info.field_init_insts) {
            field_indices.push_back(it_index);
        }
    }

    AnalyzeResult r;

    // 字段类型检查
    FOR(info.field_init_insts) {
        TypeRef field_type = result_context().result_type_opt(it).value();
        const isize field_index = field_indices[it_index];
        TypeRef expected = st->struct_info.struct_fields[field_index].type;
        std::optional<TypeRef> implicit_type = result_context().result_of(it).implicit_type;

        bool ok = field_type == expected
                  || (implicit_type.has_value() && implicit_type.value() == expected);
        if (!ok && is_untyped_type(field_type) && is_certain_type(expected)) {
            ok = (field_type == easy_type(Type_untyped_int) && is_integer_type(expected))
                 || (field_type == easy_type(Type_untyped_float) && is_float_type(expected));
        }

        if (!ok) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "结构体初始化字段类型与定义不匹配（字段 '{}'：实际 '{}'，期望 '{}'）",
                    get_global_string(st->struct_info.struct_fields[field_index].name),
                    field_type->name(),
                    expected->name()
                )
            );
        }

        // 未定字面量按目标类型落定并写回
        if (is_untyped_type(field_type)) {
            if (result_context().has_result_val(it)) {
                Value check_val = result_context().result_value_opt(it).value();
                check_val.set_type(expected);
                if (is_val_overflow(check_val)) {
                    return make_result(
                        pc_ref,
                        inst_error(
                            pc_ref,
                            "结构体初始化字段值溢出（字段 '{}'，目标类型 '{}'）",
                            get_global_string(st->struct_info.struct_fields[field_index].name),
                            expected->name()
                        )
                    );
                }
            }
            r.writes.push_back({it, ResultDesc::make_type_only(expected)});
        }
    }

    if (result_context().should_eval_for_lazy_eval(info.field_init_insts)) {
        Array<Value> field_values = make_array<Value>(permanent_allocator());
        FOR(st->struct_info.struct_fields) {
            field_values.push_back(Value::zero(it.type, permanent_allocator()));
        }

        FOR(info.field_init_insts) {
            const isize field_index = field_indices[it_index];
            TypeRef expected = st->struct_info.struct_fields[field_index].type;

            Value field_val = result_context().result_value_opt(it).value();
            if (is_untyped_type(field_val.type)) {
                field_val.set_type(expected);
            }

            field_values[field_index] = field_val;
        }

        Value v = make_value(st);
        v.set_type(st);
        v.struct_fields_val(field_values);

        r.writes.push_back({pc_ref, ResultDesc::make_value(v)});
        return r;
    }

    r.writes.push_back({pc_ref, ResultDesc::make_type_only(st)});
    return r;
}

// handler: ArrayInit（含 untyped 元素传染，副作用进 writes）
AnalyzeResult Interpreter::analyze_ArrayInit(
    const CIRArrayInitInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    // 找第一个有具体类型的元素作为数组元素类型
    // 都没有则用第一个元素的 untyped 类型，留给 DetermineType 决定
    ASSERT(info.element_insts.count > 0);
    const auto first_elem_type =
        result_context().result_type_opt(info.element_insts[0]).value_or(INVALID_TYPE);
    if (!first_elem_type) {
        return {};
    }
    TypeRef elem_type = first_elem_type;
    for (const auto elem_inst : info.element_insts) {
        const auto t = result_context().result_type_opt(elem_inst).value_or(INVALID_TYPE);
        if (!t) {
            return {};
        }
        if (!is_untyped_type(t)) {
            elem_type = t;
            break;
        }
    }

    if (is_untyped_type(elem_type)) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref, "数组字面量无法推断元素类型，请给第一个元素显式类型（如 {{1i32, 2, 3}}）"
            )
        );
    }

    // 有具体类型则将其他 untyped 元素传染为该类型（副作用进 writes；溢出检查用传染后的类型）
    AnalyzeResult r; // 累积 writes：传染 + 自身结果
    FOR(info.element_insts) {
        auto ei = it;
        const auto t = result_context().result_type_opt(ei).value_or(INVALID_TYPE);
        if (!t) {
            return {};
        }

        if (is_untyped_type(t)) {
            const auto v = result_context().result_value_opt(ei).value_or(make_value());
            if (v) {
                Value check_val = v;
                check_val.set_type(elem_type); // 模拟传染后的类型做溢出检查
                if (is_val_overflow(check_val)) {
                    return make_result(
                        pc_ref, inst_error(pc_ref, "数组初始化元素值溢出（元素 {}）", it_index)
                    );
                }
            }

            r.writes.push_back({ei, ResultDesc::make_type_only(elem_type)}); // 传染
        } else if (t != elem_type) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "数组初始化元素类型不一致（元素 {}：'{}'，期望 '{}'）",
                    it_index,
                    t->name(),
                    elem_type->name()
                )
            );
        }
    }

    const usize count = info.element_insts.count;

    TypeRef arr_type = array_type(elem_type, count);

    if (result_context().should_eval_for_lazy_eval(info.element_insts)) {
        Value v = make_value(arr_type);
        v.set_type(arr_type);
        Array<Value> elem_values = make_array<Value>(permanent_allocator());
        FOR(info.element_insts) {
            Value ev = result_context().result_value_opt(it).value();

            if (is_untyped_type(ev.type) && elem_type != nullptr) {
                ev.set_type(elem_type); // 传染延迟生效：模拟元素值传染
            }
            elem_values.push_back(ev);
        }
        v.array_element_values(elem_values);

        r.writes.push_back({pc_ref, ResultDesc::make_value(v)});
    } else {
        r.writes.push_back({pc_ref, ResultDesc::make_type_only(arr_type)});
    }

    return r;
}

// handler: Index
AnalyzeResult Interpreter::analyze_Index(
    const CIRIndexInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    const auto array_type_ref =
        result_context().result_type_opt(info.array_inst).value_or(INVALID_TYPE);
    if (!array_type_ref) {
        return {};
    }

    TypeRef elem_type = nullptr;
    if (is_array_type(array_type_ref)) {
        elem_type = array_type_ref->array_info.element_type;

    } else if (is_slice_struct_type(array_type_ref)) {
        elem_type = array_type_ref->struct_info.struct_fields[0].type->pointed_type;

    } else {
        return make_result(
            pc_ref,
            inst_error(pc_ref, "索引不支持的类型的值，实际类型 '{}'", array_type_ref->name())
        );
    }

    if (result_context().should_eval_for_lazy_eval({info.array_inst, info.index_inst})) {
        Value index_val = result_context().result_value_opt(info.index_inst).value();
        if (!is_integer_or_untyped_type(index_val.type)) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "数组下标必须是整数类型，实际 '{}'", index_val.type->name())
            );
        }
        i128 idx = index_val.integer_val();

        if (is_array_type(array_type_ref)) {
            if (idx < 0 || idx >= array_type_ref->array_info.count) {
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref,
                        "数组索引越界（索引 {}，长度 {}）",
                        idx,
                        array_type_ref->array_info.count
                    )
                );
            }
            return make_result(pc_ref, inst_error(pc_ref, "编译期数组元素提取尚未实现"));
        } else if (is_slice_struct_type(array_type_ref)) {
            return make_result(pc_ref, inst_error(pc_ref, "编译期切片元素提取尚未实现"));
        }
    }

    return make_result(pc_ref, ResultDesc::make_type_only(elem_type));
}

// handler: StructField
AnalyzeResult Interpreter::analyze_StructField(
    const CIRStructFieldInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    auto type_block_inst = info.type_block_inst;

    if (result_context().has_result_type(type_block_inst)) {
        ResultDesc r;
        r.set_type(result_context().result_type_opt(type_block_inst).value());
        if (result_context().has_result_val(type_block_inst)) {
            r.set_val(result_context().result_value_opt(type_block_inst).value());
        }
        return make_result(pc_ref, r);
    }

    return {};
}

// handler: FieldAccess
AnalyzeResult Interpreter::analyze_FieldAccess(
    const CIRFieldAccessInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    CIRInstructionRef parent_inst = info.parent_inst;

    const auto parent_type = result_context().result_type_opt(parent_inst).value_or(INVALID_TYPE);
    if (!parent_type) {
        return {};
    }

    // 解析结构体类型（支持指针自动解引用）
    auto get_struct_type = [](TypeRef t) -> TypeRef {
        if (is_struct_type(t)) {
            return t;
        }

        if (is_pointer_type(t) && is_struct_type(t->pointed_type)) {
            return t->pointed_type;
        }

        return nullptr;
    };

    auto get_union_type = [](TypeRef t) -> TypeRef {
        if (is_union_type(t)) {
            return t;
        }

        if (is_pointer_type(t) && is_union_type(t->pointed_type)) {
            return t->pointed_type;
        }

        return nullptr;
    };

    if (is_package_type(parent_type)) {
        // 包成员访问: pkg.symbol
        PackageRef pkg_val = parent_type->package_info;
        auto field_sym = find_symbol_ref_curr(pkg_val->package_scope, info.field_name);
        if (field_sym == SymbolInfoRef::INVALID_REF) {
            return make_result(
                pc_ref, inst_error(pc_ref, "包成员 '{}' 不存在", get_global_string(info.field_name))
            );
        }

        if (!analyze_symbol_of_package(*this, field_sym)) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "循环依赖导致包成员 '{}' 无法求值", get_global_string(info.field_name)
                )
            );
        }

        auto r = field_sym->result(curr_cache_key());
        if (r.state == CIRResultState::Error || r.state == CIRResultState::NothingYet) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "包成员 '{}' 无可用结果（未求值或出错）",
                    get_global_string(info.field_name)
                )
            );
        }
        if (r.state == CIRResultState::WholeValue) {
            // type = 成员的类型，actual = 成员的实际值（可能来自 value_inst，类型不同）
            return make_result(pc_ref, ResultDesc::make_value(r.type(), r.actual_val()));
        }
        return make_result(pc_ref, ResultDesc::make_type_only(r.type()));

    } else if (TypeRef struct_type = get_struct_type(parent_type)) {
        // get_field：字段下标由编译期常量给出；否则按名字查
        isize field_index = -1;
        if (info.field_name == GLOBAL_STRING_NONE) {
            if (!result_context().has_result_val(info.field_index_inst)) {
                return make_result(
                    pc_ref, inst_error(pc_ref, "get_field 的字段下标必须是编译期常量")
                );
            }

            Value index_val = result_context().result_value_opt(info.field_index_inst).value();
            if (!is_integer_or_untyped_type(index_val.type)) {
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref,
                        "get_field 的字段下标必须是整数类型，实际 '{}'",
                        index_val.type->name()
                    )
                );
            }

            i128 idx = index_val.integer_val();
            if (idx < 0 || idx >= static_cast<i128>(struct_type->struct_info.struct_fields.count)) {
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref,
                        "结构体字段下标越界（下标 {}，字段数 {}）",
                        idx,
                        struct_type->struct_info.struct_fields.count
                    )
                );
            }

            field_index = static_cast<isize>(idx);
        } else {
            field_index = struct_field_index(struct_type, info.field_name);
            if (field_index < 0) {
                return make_result(
                    pc_ref,
                    inst_error(pc_ref, "结构体字段 '{}' 不存在", get_global_string(info.field_name))
                );
            }
        }

        TypeRef field_type = struct_type->struct_info.struct_fields[field_index].type;
        if (result_context().should_eval_for_lazy_eval({parent_inst})) {
            if (is_pointer_type(parent_type)) {
                return make_result(
                    pc_ref, inst_error(pc_ref, "通过指针读字段的编译期求值尚未实现")
                );
            }

            Value parent_val;
            if (result_context().is_lvalue(parent_inst)) {
                Pointer ptr = result_context().result_value_opt(parent_inst).value().pointer_val();
                if (ptr.is_null()) {
                    return make_result(pc_ref, inst_error(pc_ref, "解引用空指针"));
                }
                parent_val = ptr.load(parent_type);
            } else {
                parent_val = result_context().result_value_opt(parent_inst).value();
            }
            Value field_val = parent_val.struct_field_val(field_index);
            return make_result(pc_ref, ResultDesc::make_value(field_type, field_val));
        }

        return make_result(pc_ref, ResultDesc::make_type_only(field_type));

    } else if (TypeRef union_type = get_union_type(parent_type)) {
        ScopeRef union_scope = union_type->union_info.union_scope;
        TypeRef field_type = nullptr;
        for (const auto& entry : *union_scope) {
            if (entry.value.name == info.field_name) {
                field_type = union_field_type(union_type, entry.value.name);
                break;
            }
        }

        if (field_type == nullptr) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "联合体字段 '{}' 不存在", get_global_string(info.field_name))
            );
        }

        if (curr_eval_mode() == EvalMode::FullEval
            || result_context().should_eval_for_lazy_eval({parent_inst})) {
            return make_result(pc_ref, inst_error(pc_ref, "联合体字段访问的编译期求值尚未实现"));
        }

        return make_result(pc_ref, ResultDesc::make_type_only(field_type));

    } else if (
        result_context().has_result_val(parent_inst)
        && is_type_type(
            result_context().result_value_opt(parent_inst).value().type
        ) // 值本身必须是类型值，否则 type_val() 断言
        && is_enum_type(result_context().result_value_opt(parent_inst).value().type_val())
    ) {
        // 枚举成员访问: EnumType.Variant
        TypeRef enum_type = result_context().result_value_opt(parent_inst).value().type_val();
        SymbolInfoRef field_sym =
            find_symbol_ref_curr(enum_type->enum_info.enum_scope, info.field_name);
        if (field_sym == SymbolInfoRef::INVALID_REF) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "枚举变体 '{}' 不存在", get_global_string(info.field_name))
            );
        }
        auto r = field_sym->result(curr_cache_key());
        if (r.state == CIRResultState::WholeValue) {
            // 枚举成员的值本身是 tag（u8），但结果类型强制为枚举类型本身
            return make_result(pc_ref, ResultDesc::make_value(enum_type, r.actual_val()));
        }
        return make_result(pc_ref, ResultDesc::make_type_only(enum_type));

    } else if (
        is_array_type(parent_type) && info.field_name == context()->known_global_strings.count
    ) {
        // 定长数组没有运行时字段；count 由数组类型直接给出
        Value v = make_value(easy_type(Type_isize));
        v.integer_val(parent_type->array_info.count);
        return make_result(pc_ref, ResultDesc::make_value(easy_type(Type_isize), v));

    } else {
        return make_result(
            pc_ref,
            inst_error(pc_ref, "字段访问不支持的类型的值，实际类型 '{}'", parent_type->name())
        );
    }
}

AnalyzeResult Interpreter::analyze_DestructureCheck(
    const CIRDestructureCheckInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    const auto parent_type =
        result_context().result_type_opt(info.parent_inst).value_or(INVALID_TYPE);
    if (!parent_type) {
        return {};
    }
    if (parent_type == error_type()) {
        return make_result(pc_ref, ResultDesc::make_error());
    }

    if (!is_anon_struct_type(parent_type)) {
        return make_result(
            pc_ref, inst_error(pc_ref, "解包右边必须是匿名结构体，实际 '{}'", parent_type->name())
        );
    }

    const isize actual_count = parent_type->struct_info.struct_fields.count;
    if (actual_count != info.field_count) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref,
                "解包变量数量 ({}) 与匿名结构体字段数 ({}) 不匹配",
                info.field_count,
                actual_count
            )
        );
    }

    return {};
}

// handler: FieldPtr（结果 = LValue）
AnalyzeResult Interpreter::analyze_FieldPtr(
    const CIRFieldPtrInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef parent_inst = info.parent_inst;

    // 包成员取指针：解析成员符号，产出其值作为左值（函数成员即得到函数指针）
    if (result_context().has_result_type(parent_inst)
        && is_package_type(result_context().result_type_opt(parent_inst).value())) {
        PackageRef pkg_val = result_context().result_type_opt(parent_inst).value()->package_info;
        auto field_sym = find_symbol_ref_curr(pkg_val->package_scope, info.field_name);

        if (field_sym == SymbolInfoRef::INVALID_REF) {
            return make_result(
                pc_ref, inst_error(pc_ref, "包成员 '{}' 不存在", get_global_string(info.field_name))
            );
        }

        if (!analyze_symbol_of_package(*this, field_sym)) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "循环依赖导致包成员 '{}' 无法求值", get_global_string(info.field_name)
                )
            );
        }

        auto r = field_sym->result(curr_cache_key());

        if (r.state == CIRResultState::Error || r.state == CIRResultState::NothingYet) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "包成员 '{}' 无可用结果（未求值或出错）",
                    get_global_string(info.field_name)
                )
            );
        }

        if (!field_sym->is_var_decl() && !field_sym->is_const_decl_and_func()) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "包成员 '{}' 不是可寻址实体", get_global_string(info.field_name))
            );
        }

        if (r.state == CIRResultState::WholeValue) {
            return make_result(
                pc_ref, ResultDesc::make_value(r.type(), r.actual_val(), CIRValueKind::LValue)
            );
        }

        return make_result(pc_ref, ResultDesc::make_type_only(r.type(), CIRValueKind::LValue));
    }

    if (!result_context().is_lvalue(parent_inst)) {
        return make_result(pc_ref, inst_error(pc_ref, "不能对非左值表达式取字段指针"));
    }

    const auto parent_type = result_context().result_type_opt(parent_inst).value_or(INVALID_TYPE);
    if (!parent_type) {
        return {};
    }

    // union 分支（所有成员 offset 0）
    if (is_union_type(parent_type)
        || (is_pointer_type(parent_type) && is_union_type(parent_type->pointed_type))) {
        TypeRef union_type = is_union_type(parent_type) ? parent_type : parent_type->pointed_type;

        TypeRef field_type = union_field_type(union_type, info.field_name);
        if (field_type == nullptr) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "FieldPtr：联合体字段 '{}' 不存在", get_global_string(info.field_name)
                )
            );
        }

        if (curr_eval_mode() == EvalMode::FullEval && has_instance()) {
            return make_result(
                pc_ref, inst_error(pc_ref, "联合体字段指针访问的编译期求值尚未实现")
            );
        }

        return make_result(pc_ref, ResultDesc::make_type_only(field_type, CIRValueKind::LValue));
    }

    TypeRef struct_type = nullptr;
    if (is_struct_type(parent_type)) {
        struct_type = parent_type;
    } else if (is_pointer_type(parent_type) && is_struct_type(parent_type->pointed_type)) {
        struct_type = parent_type->pointed_type;
    } else {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref,
                "字段指针访问仅支持结构体/联合体类型或指向它们的指针，实际收到 '{}'",
                parent_type->name()
            )
        );
    }

    FOR(struct_type->struct_info.struct_fields) {
        if (it.name == info.field_name) {
            TypeRef field_type = it.type;

            if (curr_eval_mode() == EvalMode::FullEval && has_instance()
                && result_context().has_result_val(parent_inst)) {
                Pointer ptr = result_context().result_value_opt(parent_inst).value().pointer_val();
                if (is_pointer_type(parent_type)) {
                    // 父是指针左值：槽里装的是指针本身，先读出来
                    ptr = ptr.load(parent_type).pointer_val();
                    if (ptr.is_null()) {
                        return make_result(pc_ref, inst_error(pc_ref, "对空指针取字段指针"));
                    }
                }

                Value addr = make_value(pointer_type(field_type));
                addr.pointer_val(Pointer::make_slot(ptr.slot->struct_field_ref(it_index)));

                return make_result(
                    pc_ref, ResultDesc::make_value(field_type, addr, CIRValueKind::LValue)
                );
            }
            return make_result(
                pc_ref, ResultDesc::make_type_only(field_type, CIRValueKind::LValue)
            );
        }
    }

    return make_result(
        pc_ref,
        inst_error(pc_ref, "FieldPtr：结构体字段 '{}' 不存在", get_global_string(info.field_name))
    );
}

// handler: IndexPtr（结果 = LValue）
AnalyzeResult Interpreter::analyze_IndexPtr(
    const CIRIndexPtrInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef array_inst = info.array_inst;

    const auto array_type_ref = result_context().result_type_opt(array_inst).value_or(INVALID_TYPE);
    if (!array_type_ref) {
        return {};
    }
    TypeRef elem_type = nullptr;
    const bool container_is_array = is_array_type(array_type_ref);
    if (container_is_array) {
        elem_type = array_type_ref->array_info.element_type;
    } else if (is_slice_struct_type(array_type_ref)) {
        elem_type = array_type_ref->struct_info.struct_fields[0].type->pointed_type;
    } else {
        return make_result(
            pc_ref,
            inst_error(pc_ref, "索引指针不支持的类型的值，实际类型 '{}'", array_type_ref->name())
        );
    }

    // 数组按值临时物化后取到的指针会悬空；切片的值共享 data，允许对右值取元素指针
    if (!result_context().is_lvalue(array_inst) && container_is_array) {
        return make_result(pc_ref, inst_error(pc_ref, "不能对非左值数组表达式取索引指针"));
    }

    if (curr_eval_mode() == EvalMode::FullEval && has_instance()
        && result_context().has_result_val(info.index_inst)
        && result_context().has_result_val(array_inst)) {
        Value index_val = result_context().result_value_opt(info.index_inst).value();
        if (!is_integer_or_untyped_type(index_val.type)) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "数组下标必须是整数类型，实际 '{}'", index_val.type->name())
            );
        }
        i128 idx = index_val.integer_val();

        Pointer ptr;
        if (container_is_array) {
            if (idx < 0 || idx >= (i128)array_type_ref->array_info.count) {
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref,
                        "数组索引越界（索引 {}，长度 {}）",
                        idx,
                        array_type_ref->array_info.count
                    )
                );
            }
            // 定长数组：base 是数组变量自己的槽，元素槽在它的 fields 缓冲里
            Pointer base = result_context().result_value_opt(array_inst).value().pointer_val();
            ASSERT_MSG(base.slot != nullptr, "不能对空指针取索引指针");
            ptr = Pointer::make_slot(base.slot->array_element_ref(idx));
        } else {
            // 切片：data 指向一段连续元素，槽实际握着元素缓冲，元素槽在它的缓冲里
            const auto array_val = result_context().result_value_opt(array_inst).value();
            Value slice_value = result_context().is_lvalue(array_inst)
                                    ? array_val.pointer_val().load(array_type_ref)
                                    : array_val;
            i128 slice_count = slice_value.struct_field_val(1).integer_val();
            if (idx < 0 || idx >= slice_count) {
                return make_result(
                    pc_ref, inst_error(pc_ref, "切片索引越界（索引 {}，长度 {}）", idx, slice_count)
                );
            }
            Pointer data = slice_data_val(slice_value);
            ASSERT_MSG(
                !data.is_null() && data.slot->actual_type() == ActualValueType::Array,
                "切片 data 指向的槽必须握着连续元素"
            );
            ptr = Pointer::make_slot(data.slot->array_element_ref(idx));
        }

        Value addr = make_value(pointer_type(elem_type));
        addr.pointer_val(ptr);

        return make_result(pc_ref, ResultDesc::make_value(elem_type, addr, CIRValueKind::LValue));
    }
    return make_result(pc_ref, ResultDesc::make_type_only(elem_type, CIRValueKind::LValue));
}

// TODO: 模仿Deref的处理
// handler: AddrOf
AnalyzeResult Interpreter::analyze_AddrOf(
    const CIRAddrOfInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef lval_inst = info.lval_inst;

    // 泛型函数没有具体签名，取地址会得到指向未定类型的指针
    if (result_context().has_result_val(lval_inst)
        && result_context().result_value_opt(lval_inst).value().is_unresolved_func_val()) {
        return make_result(
            pc_ref, inst_error(pc_ref, "不能对泛型函数取地址，泛型函数必须直接调用")
        );
    }

    const auto lval_type = result_context().result_type_opt(lval_inst).value_or(INVALID_TYPE);
    if (!lval_type) {
        return {};
    }
    if (!result_context().is_lvalue(lval_inst) && !is_function_type(lval_type)) {
        return make_result(pc_ref, inst_error(pc_ref, "不能对非左值表达式取地址"));
    }

    if (is_function_type(lval_type) && result_context().has_result_val(lval_inst)) {
        FuncValue fv = result_context().result_value_opt(lval_inst).value().func_val();
        const auto& fdecl =
            fv.func_key.inst_ref.pkg->inst(fv.func_key.inst_ref).info<CIROperator::FunctionDecl>();
        if (is_pure_comptime_func(fdecl, result_context())) {
            return make_result(pc_ref, inst_error(pc_ref, "不能取纯编译期函数的地址"));
        }
    }

    TypeRef ptr_type = pointer_type(lval_type);
    if (curr_eval_mode() == EvalMode::FullEval && has_instance()
        && result_context().has_result_val(lval_inst)) {
        if (result_context().is_lvalue(lval_inst)) {
            Value addr = result_context().result_value_opt(lval_inst).value();
            return make_result(pc_ref, ResultDesc::make_value(ptr_type, addr));
        }
    }
    return make_result(pc_ref, ResultDesc::make_type_only(ptr_type));
}

// handler: Binary（含 untyped 类型传染，副作用进 writes）
AnalyzeResult Interpreter::analyze_Binary(
    const CIRBinaryInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    auto op = info.op;
    auto left_inst = info.left_inst;
    auto right_inst = info.right_inst;

    TypeRef left_type = result_context().result_type_opt(left_inst).value_or(nullptr);
    TypeRef right_type = result_context().result_type_opt(right_inst).value_or(nullptr);
    if (!left_type || !right_type) {
        return {};
    }

    // untyped 被数值/指针类型传染：写操作数类型（副作用进 writes）+ 溢出检查（用传染后类型）
    AnalyzeResult r;
    CIRInstructionRef contagion_target = INVALID_INST;
    TypeRef contagion_type = nullptr;
    if (is_number_type(left_type) && is_untyped_type(right_type)) {
        contagion_type = left_type;
        contagion_target = right_inst;
    } else if (is_untyped_type(left_type) && is_number_type(right_type)) {
        contagion_type = right_type;
        contagion_target = left_inst;
    } else if (is_pointer_type(left_type) && is_untyped_type(right_type)) {
        contagion_type = easy_type(Type_i64);
        contagion_target = right_inst;
    } else if (is_untyped_type(left_type) && is_pointer_type(right_type)) {
        contagion_type = easy_type(Type_i64);
        contagion_target = left_inst;
    }
    if (contagion_target != INVALID_INST) {
        r.writes.push_back({contagion_target, ResultDesc::make_type_only(contagion_type)});
        // 模拟 apply：writes 延迟生效，handler 内后续需用传染后的类型
        if (contagion_target == right_inst) {
            right_type = contagion_type;
        }
        if (contagion_target == left_inst) {
            left_type = contagion_type;
        }
        if (result_context().has_result_val(contagion_target)) {
            Value v = result_context().result_value_opt(contagion_target).value();
            v.set_type(contagion_type); // 模拟传染后的类型做溢出检查
            if (is_val_overflow(v)) {
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref, "类型传染时值溢出（传染后类型 '{}'）", contagion_type->name()
                    )
                );
            }
        }
    }

    // 确定结果类型
    TypeRef result_type;
    if (is_return_bool_operator(op)) {
        result_type = easy_type(Type_bool);
    } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
        result_type = is_pointer_type(left_type) ? left_type : right_type;
    } else {
        result_type = left_type;
    }

    // 类型检查
    if (is_pointer_type(left_type) && is_pointer_type(right_type)) {
        if (!is_equal_compare_operator(op)) {
            return make_result(pc_ref, inst_error(pc_ref, "指针类型之间只允许相等比较"));
        }
        if (left_type != right_type) {
            if (get_innermost_type_of_pointer(left_type) != easy_type(Type_void)
                && get_innermost_type_of_pointer(right_type) != easy_type(Type_void)) {
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref,
                        "比较的指针类型必须一致（'{}' vs '{}'）",
                        left_type->name(),
                        right_type->name()
                    )
                );
            }
        }
    } else if (is_pointer_type(left_type) || is_pointer_type(right_type)) {
        TypeRef ptr = is_pointer_type(left_type) ? left_type : right_type;
        TypeRef other = is_pointer_type(left_type) ? right_type : left_type;
        if (!is_add_sub_operator(op)) {
            return make_result(pc_ref, inst_error(pc_ref, "指针算术只允许 + 和 - 运算符"));
        }
        if (op == TokenType::Minus && !is_pointer_type(left_type)) {
            return make_result(
                pc_ref, inst_error(pc_ref, "指针减法要求指针在左侧（不支持整数减指针）")
            );
        }
        if (get_innermost_type_of_pointer(ptr) == easy_type(Type_void)) {
            return make_result(pc_ref, inst_error(pc_ref, "不允许对 void 指针进行指针算术"));
        }
        if (is_function_type(ptr->pointed_type)) {
            return make_result(pc_ref, inst_error(pc_ref, "不允许对函数指针进行指针算术"));
        }
        if (!is_integer_or_untyped_type(other)) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "指针算术只允许在指针和整数类型之间进行（实际 '{}' 与 '{}'）",
                    left_type->name(),
                    right_type->name()
                )
            );
        }
    } else {
        if (left_type != right_type) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "二元运算符要求两个操作数类型相同（实际 '{}' 与 '{}'）",
                    left_type->name(),
                    right_type->name()
                )
            );
        }
        if (is_struct_type(left_type) || is_array_type(left_type)) {
            if (!is_equal_compare_operator(op)) {
                return make_result(pc_ref, inst_error(pc_ref, "结构体和数组类型只允许相等比较"));
            }
        }
        if (is_enum_type(left_type)) {
            if (!is_equal_compare_operator(op)) {
                return make_result(
                    pc_ref, inst_error(pc_ref, "枚举类型只允许相等比较和布尔运算符")
                );
            }
        }
        if (left_type == easy_type(Type_bool)) {
            if (!is_operator_for_bool(op)) {
                return make_result(
                    pc_ref, inst_error(pc_ref, "布尔类型只允许布尔运算符和相等比较")
                );
            }
        }
        if (op == TokenType::Percent && is_float_type(left_type)) {
            return make_result(pc_ref, inst_error(pc_ref, "浮点类型不允许取模运算符"));
        }
        if (is_bitwise_operator(op)) {
            if (!is_integer_or_untyped_type(left_type)) {
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref, "按位/移位运算要求整数类型操作数，实际类型 '{}'", left_type->name()
                    )
                );
            }
        }
    }

    if (curr_eval_mode() == EvalMode::FullEval
        || result_context().should_eval_for_lazy_eval({left_inst, right_inst})) {
        auto left_val_opt = result_context().result_value_opt(left_inst);
        auto right_val_opt = result_context().result_value_opt(right_inst);

        if (!left_val_opt) {
            return make_result(pc_ref, inst_error(pc_ref, "二元表达式求值失败：左操作数无值"));
        } else if (!right_val_opt) {
            return make_result(pc_ref, inst_error(pc_ref, "二元表达式求值失败：右操作数无值"));
        }

        auto left_val = left_val_opt.value();
        auto right_val = right_val_opt.value();

        // 传染延迟生效：模拟操作数值的传染后类型（writes 尚未 apply）
        if (contagion_target == left_inst) {
            left_val.set_type(contagion_type);
        }
        if (contagion_target == right_inst) {
            right_val.set_type(contagion_type);
        }
        ValueResult exec_res = exec_binary(left_val, right_val, op);
        if (exec_res.is_err()) {
            return make_result(pc_ref, inst_error(pc_ref, "二元表达式求值失败"));
        }
        r.writes.push_back({pc_ref, ResultDesc::make_value(result_type, exec_res.as_ok())});
        return r;
    }
    r.writes.push_back({pc_ref, ResultDesc::make_type_only(result_type)});
    return r;
}

// handler: Break（写目标块 handle 的结果，外层块循环据此退出）
AnalyzeResult Interpreter::analyze_Break(
    const CIRBreakInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef target_block = info.break_block;

    AnalyzeResult r; // 累积 target_block 的写入（类型 + 值）
    if (info.break_value_inst != INVALID_INST) {
        if (result_context().result_state(target_block) >= CIRResultState::OnlyType) {
            // 已有类型：检查是否匹配

            TypeRef existing_type = result_context().result_type_opt(target_block).value();
            const auto new_type =
                result_context().result_type_opt(info.break_value_inst).value_or(INVALID_TYPE);
            if (!new_type) {
                return {};
            }

            if (existing_type != new_type) {
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref,
                        "break 值类型不匹配（现有 '{}'，传入 '{}'）",
                        existing_type->name(),
                        new_type->name()
                    )
                );
            }
        } else {
            // 无类型：设置类型

            if (result_context().has_result_type(info.break_value_inst)) {
                r.writes.push_back(
                    {target_block,
                     ResultDesc::make_type_only(
                         result_context().result_type_opt(info.break_value_inst).value()
                     )}
                );
            }
        }

        // @bug: 目前在编译期执行时, 还不存在无target的break, 只有loop block的break才无target,
        // 但是现在还不支持loop block的编译期执行, 2x2的bool矩阵正好只有对角线, 才无问题。
        // 值指令有值就递送：FullEval，或目标块以表达式产出值（yields_value）——后者让运行时臂的编译期常量也进块，块
        // = 类型 + 值
        const bool target_yields_value = pkg->block(target_block.block_ref).yields_value;
        if (result_context().has_result_val(info.break_value_inst)
            && (curr_eval_mode() == EvalMode::FullEval || target_yields_value)) {
            r.writes.push_back(
                {target_block,
                 ResultDesc::make_value(
                     result_context().result_value_opt(info.break_value_inst).value()
                 )}
            );
        }
    }

    // Break 离开当前块：本帧就此结束，后续指令不可达
    if (curr_eval_mode() == EvalMode::FullEval) {
        frames.back().done = true;
    }

    return r;
}

// handler: TypeAscribe（写 var_inst 的类型 + lvalue 地址）
AnalyzeResult Interpreter::analyze_TypeAscribe(
    const CIRTypeAscribeInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    // 限制:
    // var_inst == VariableDecl
    // type_inst.result is type_type
    ASSERT(pkg->inst(info.var_inst).op == CIROperator::VariableDecl);

    // 类型标注表达式求值出错：传播错误（Error 态晚于 OnlyType，下面那个 >= OnlyType
    // 会误把它当有类型）
    if (result_context().has_error(info.type_inst)) {
        return make_result(pc_ref, ResultDesc::make_error());
    }

    if (!result_context().has_result_val(info.type_inst)) {
        // 类型位置无 type 值：可能是泛型运行时调用，只报"非类型标注"错误
        if (result_context().result_of(info.type_inst).state >= CIRResultState::OnlyType) {
            TypeRef t = result_context().result_type_opt(info.type_inst).value();
            if (t != type_type() && t != undefined_type()) {
                context()->reporter.report_error(
                    inst(pc_ref).src_loc, "类型标注必须是类型，实际收到 '{}'", t->name()
                );
                return make_result(pc_ref, ResultDesc::make_error());
            }
        }
        return {};
    }

    if (!is_type_type(result_context().result_value_opt(info.type_inst).value().type)) {
        context()->reporter.report_error(
            inst(pc_ref).src_loc,
            "类型标注必须是类型，实际收到 '{}'",
            result_context().result_value_opt(info.type_inst).value().type->name()
        );
        return make_result(pc_ref, ResultDesc::make_error());
    }

    const CIRVariableDeclInfo& vd = pkg->inst(info.var_inst).info<CIROperator::VariableDecl>();

    // 类型位置必须是真类型、且有存储布局。函数形参例外（类型形参 $T 的类型就是 'type'）
    const Value type_val = result_context().result_value_opt(info.type_inst).value();
    if (auto e = check_var_type(temp_allocator(), type_val, vd.is_param)) {
        return make_result(pc_ref, inst_error(pc_ref, "{}", e.value()));
    }

    TypeRef declared_type = type_val.type_val();

    AnalyzeResult r; // 写 var_inst（变量恒为 LValue，保留 VariableDecl 设置的 lvalue 语义）
    const auto existing = result_context().result_type_opt(info.var_inst).value_or(INVALID_TYPE);
    if (!existing) {
        return {};
    }
    if (existing == undefined_type()) {
        r.writes.push_back(
            {info.var_inst, ResultDesc::make_type_only(declared_type, CIRValueKind::LValue)}
        );
    } else {
        if (existing != declared_type) {
            context()->reporter.report_error(
                inst(pc_ref).src_loc, "类型标注与推导出的变量类型冲突"
            );
            return make_result(pc_ref, ResultDesc::make_error());
        }
    }

    if (curr_eval_mode() == EvalMode::FullEval && has_instance() && vd.slot >= 0) {
        auto ptr = curr_instance()->var_ptrs[vd.slot];
        if (ptr.is_null()) { // 参数已由 caller 分配
            // 副作用：FullEval 分配变量槽 + 写入 instance 变量槽
            const auto slot = context()->static_values.alloc_value(declared_type);
            *slot = Value::zero(declared_type, permanent_allocator());
            ptr = Pointer::make_slot(slot);
            curr_instance()->var_ptrs[vd.slot] = ptr;
        }
        Value addr = make_value(pointer_type(declared_type));
        addr.pointer_val(ptr);
        // type = 变量逻辑类型，actual = 地址（*declared_type）
        r.writes.push_back(
            {info.var_inst, ResultDesc::make_value(declared_type, addr, CIRValueKind::LValue)}
        );
    }
    return r;
}

// handler: Store（statement，无自身结果；类型推断写 var_inst）
AnalyzeResult Interpreter::analyze_Store(
    const CIRStoreInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef var_inst = info.var_inst;
    CIRInstructionRef value_inst = info.value_inst;

    const auto var_type = result_context().result_type_opt(var_inst).value_or(INVALID_TYPE);
    if (!var_type) {
        return {};
    }
    TypeRef target_type;
    if (result_context().is_lvalue(var_inst)) {
        target_type = var_type;
    } else {
        TypeRef ptr_type = var_type;
        if (!is_pointer_type(ptr_type)) {
            return make_result(
                pc_ref, inst_error(pc_ref, "只能赋值给变量、字段、数组元素或解引用后的指针")
            );
        }
        target_type = ptr_type->pointed_type;
    }

    if (target_type == undefined_type()) {
        const auto inferred = result_context().result_type_opt(value_inst).value_or(INVALID_TYPE);
        if (!inferred) {
            return {};
        }
        if (is_function_type(inferred)) {
            return make_result(
                pc_ref, inst_error(pc_ref, "不能将函数值赋值给变量，请使用 '&' 显式取地址")
            );
        }
        // 类型推断：写 var_inst
        return make_result(var_inst, ResultDesc::make_type_only(inferred));
    } else {
        const auto value_type = result_context().result_type_opt(value_inst).value_or(INVALID_TYPE);
        if (!value_type) {
            return {};
        }
        if (is_function_type(value_type)) {
            return make_result(
                pc_ref, inst_error(pc_ref, "不能将函数值赋值给变量，请使用 '&' 显式取地址")
            );
        }
        std::optional<TypeRef> implicit_type = result_context().result_of(value_inst).implicit_type;
        if (value_type != target_type
            && ((!implicit_type.has_value()) || implicit_type.value() != target_type)) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref,
                    "尝试存储类型为 '{}' 的值，但期望类型为 '{}'",
                    value_type->t_name(),
                    target_type->t_name()
                )
            );
        }
    }

    if (curr_eval_mode() == EvalMode::FullEval && has_instance()) {
        // 泛型运行时调用：comptime 结果是 type value 或无值，实际运行时值由 LLVM 单态化提供
        if (result_context().has_result_val(value_inst)) {
            Value val = result_context().result_value_opt(value_inst).value();
            if (val.type == type_type() && target_type != type_type()) {
                return {}; // 跳过 comptime Store，由 LLVM 生成
            }
            const auto var_val = result_context().result_value_opt(var_inst).value_or(make_value());
            if (!var_val) {
                return {};
            }
            Pointer ptr = var_val.pointer_val();
            // 副作用：FullEval 写变量槽
            ptr.store(result_context().result_value_opt(value_inst).value(), permanent_allocator());
        }
    }
    return {};
}

TypeRef Interpreter::determine_type_of(
    CIRInstructionRef determined_inst,
    std::optional<TypeRef> expected_type,
    CIRInstructionRef error_inst,
    Array<ResultWrite>& out_writes
) {
    const TypeRef determined_type = result_context().result_type_opt(determined_inst).value();
    const auto determined_val = result_context().result_value_opt(determined_inst);

    TypeRef out_type = nullptr;
    std::optional<TypeRef> implicit_to;
    std::optional<Value> new_value;
    TypeRef elem_retype = nullptr;
    xpString err = xp_make_string_zero();

    if (!determine_type(
            temp_allocator(),
            determined_type,
            determined_val,
            expected_type,
            out_type,
            implicit_to,
            new_value,
            elem_retype,
            err
        )) {
        out_writes.push_back({error_inst, inst_error(error_inst, "{}", err)});
        return nullptr;
    }

    if (new_value.has_value()) {
        out_writes.push_back({determined_inst, ResultDesc::make_value(new_value.value())});
    }

    // TODO: HACK
    if (elem_retype != nullptr) {
        const auto& elems_info = pkg->inst(determined_inst).info<CIROperator::ArrayInit>();
        for (const auto ei : elems_info.element_insts) {
            const auto elem_type = result_context().result_type_opt(ei).value_or(INVALID_TYPE);
            if (elem_type && is_untyped_type(elem_type)) {
                out_writes.push_back({ei, ResultDesc::make_type_only(elem_retype)});
            }
        }
    }

    auto& res =
        out_writes.push_back({determined_inst, ResultDesc::make_type_only(out_type)})->result;
    if (implicit_to.has_value()) {
        res.implicit_type = implicit_to.value();
    }

    return out_type;
}

AnalyzeResult Interpreter::analyze_DetermineType(
    const CIRDetermineTypeInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    const auto determined_inst = info.determining_inst;
    const auto expected_type_inst = info.type_inst;

    // TODO: HACK
    if (!result_context().has_result_type(determined_inst)) {
        return {};
    }

    const TypeRef determined_type = result_context().result_type_opt(determined_inst).value();

    // 目标类型：type_inst 存在时以它为准，非类型标签、非 var_arg 才有约束力
    std::optional<TypeRef> expected_type;
    if (expected_type_inst != INVALID_INST && determined_type != type_type()) {
        if (!result_context().has_result_val(expected_type_inst)) {
            return {}; // 依赖未就绪，等下一轮
        } else {
            const Value type_v = result_context().result_value_opt(expected_type_inst).value();

            if (!is_type_type(type_v.type)) {
                return make_result(pc_ref, ResultDesc::make_error());
            }

            const TypeRef target_type = type_v.type_val();

            if (target_type != easy_type(Type_var_arg_c)) {
                expected_type = target_type;
            }
        }
    }

    AnalyzeResult r;
    determine_type_of(determined_inst, expected_type, pc_ref, r.writes);
    return r;
}

// handler: ConstDecl（写自身结果；符号缓存副作用保留）
AnalyzeResult Interpreter::analyze_ConstDecl(
    const CIRConstDeclInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    SymbolInfo& sym = *info.symbol;

    CIRInstructionRef value_inst = info.value_inst;

    sym.state = SymbolState::Solving; // 副作用：符号状态 → Solving（求解防重入）

    // 前置：正常顺序下值块已由前面的 BlockRef 指令分析（immediate_eval=true →
    // FullEval），这里只读。 但前向引用/乱序进入（如函数体在声明前引用此
    // const）时值块尚未分析，需按需进入。
    if (!result_context().has_result_val(value_inst)) {
        analyze_instruction_at(value_inst);
    }
    // 注：value_inst 错误不能交给 dispatch 短路（前向引用时短路检查时尚未分析），这里显式检查
    if (result_context().has_error(info.value_inst)) {
        sym.state = SymbolState::Error;
        return make_result(pc_ref, ResultDesc::make_error());
    }

    if (!result_context().has_result_val(info.value_inst)) {
        if (result_context().has_result_type(info.value_inst)) {
            if (auto e = check_const_type(
                    temp_allocator(), result_context().result_type_opt(info.value_inst).value()
                )) {
                sym.state = SymbolState::Error;
                return make_result(pc_ref, inst_error(pc_ref, "{}", e.value()));
            }
            // 副作用：符号绑定到本指令结果 + Solved（仅类型，无值）
            sym.val(CIRInstResultRef::init(pc_ref));
            sym.state = SymbolState::Solved;
            return make_result(
                pc_ref,
                ResultDesc::make_type_only(
                    result_context().result_type_opt(info.value_inst).value()
                )
            );
        }
        return {};
    }

    Value result = result_context().result_value_opt(info.value_inst).value();
    if (auto e = check_const_type(temp_allocator(), result.type)) {
        sym.state = SymbolState::Error;
        return make_result(pc_ref, inst_error(pc_ref, "{}", e.value()));
    }
    result = clone_value(result, permanent_allocator());
    // 副作用：符号绑定到本指令结果 + Solved（值已缓存）
    sym.val(CIRInstResultRef::init(pc_ref));
    sym.state = SymbolState::Solved;

    return make_result(pc_ref, ResultDesc::make_value(result.type, result));
}

// handler: VariableDecl（写自身类型 = undefined + LValue；符号注册副作用保留）
AnalyzeResult Interpreter::analyze_VariableDecl(
    const CIRVariableDeclInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    SymbolInfo& sym = *info.symbol;

    // 副作用：符号绑定到本指令结果 + Solved（类型由 TypeAscribe 后续补全）
    sym.val(CIRInstResultRef::init(pc_ref));
    sym.state = SymbolState::Solved;

    // FullEval 时不分配内存，TypeAscribe 会在类型已知后分配
    return make_result(pc_ref, ResultDesc::make_type_only(undefined_type(), CIRValueKind::LValue));
}

// handler: GlobalVariableDecl（顶层变量：文件作用域，初值编译期求值）
AnalyzeResult Interpreter::analyze_GlobalVariableDecl(
    const CIRGlobalVariableDeclInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_type(pc_ref)) {
        return {};
    }

    SymbolInfo& sym = *info.symbol;

    sym.state = SymbolState::Solving; // 副作用：符号状态 → Solving（求解防重入）

    TypeRef var_type = INVALID_TYPE;

    if (info.value_inst == INVALID_INST) {
        // 无初值：零初始化，类型只能来自显式类型标注
        if (info.type_inst == INVALID_INST) {
            sym.state = SymbolState::Error;
            return make_result(pc_ref, inst_error(pc_ref, "无初值的全局变量必须有类型标注"));
        }
        if (!result_context().has_result_val(info.type_inst)) {
            analyze_instruction_at(info.type_inst);
        }

        if (result_context().has_error(info.type_inst)) {
            sym.state = SymbolState::Error;
            return make_result(pc_ref, ResultDesc::make_error());
        }

        if (!result_context().has_result_val(info.type_inst)) {
            return {};
        }

        const Value type_val = result_context().result_value_opt(info.type_inst).value();
        if (!is_type_type(type_val.type)) {
            sym.state = SymbolState::Error;
            return make_result(
                pc_ref,
                inst_error(pc_ref, "类型标注必须是类型，实际收到 '{}'", type_val.type->name())
            );
        }
        if (auto e = check_var_type(temp_allocator(), type_val, false)) {
            sym.state = SymbolState::Error;
            return make_result(pc_ref, inst_error(pc_ref, "{}", e.value()));
        }

        var_type = type_val.type_val();
    } else {
        if (!result_context().has_result_val(info.value_inst)) {
            analyze_instruction_at(info.value_inst);
        }

        if (result_context().has_error(info.value_inst)
            || (info.type_inst != INVALID_INST && result_context().has_error(info.type_inst))) {
            sym.state = SymbolState::Error;
            return make_result(pc_ref, ResultDesc::make_error());
        }

        // 初值必须是编译期常量
        if (!result_context().has_result_val(info.value_inst)) {
            sym.state = SymbolState::Error;
            return make_result(pc_ref, inst_error(pc_ref, "全局变量初值必须是编译期常量"));
        }

        var_type = result_context().result_type_opt(info.value_inst).value_or(INVALID_TYPE);
        if (!var_type) {
            return {};
        }

        // 隐式转换由后端在使用点插入；全局初值没有使用点
        if (info.type_inst != INVALID_INST && result_context().has_result_val(info.type_inst)) {
            TypeRef annot_type =
                result_context().result_value_opt(info.type_inst).value().type_val();
            if (var_type != annot_type && check_implicit_type_cast(var_type, annot_type)) {
                sym.state = SymbolState::Error;
                return make_result(
                    pc_ref,
                    inst_error(
                        pc_ref,
                        "全局变量初值不能把 '{}' 隐式转换为 '{}'",
                        var_type->t_name(),
                        annot_type->t_name()
                    )
                );
            }
        }

        Value var_type_val = make_value(type_type());
        var_type_val.type_val(var_type);

        if (auto e = check_var_type(temp_allocator(), var_type_val, false)) {
            sym.state = SymbolState::Error;
            return make_result(pc_ref, inst_error(pc_ref, "{}", e.value()));
        }
    }

    // 副作用：符号绑定到本指令结果 + Solved
    sym.val(CIRInstResultRef::init(pc_ref));
    sym.state = SymbolState::Solved;

    ResultDesc res = ResultDesc::make_type_only(var_type, CIRValueKind::LValue);
    res.set_actual_type(pointer_type(var_type));
    return make_result(pc_ref, res);
}

// handler: EnumDeclInit（写自身 type/value；枚举字段注册副作用保留）
AnalyzeResult Interpreter::analyze_EnumDeclInit(
    const CIREnumDeclInitInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (!result_context().should_eval_for_lazy_eval({info.tag_type_inst})) {
        return make_result({{pc_ref, ResultDesc::make_type_only(type_type())}});
    }

    TypeRef elem_type = result_context().result_value_opt(info.tag_type_inst).value().type_val();
    if (!is_integer_type(elem_type)) {
        return make_result(
            pc_ref,
            inst_error(pc_ref, "枚举的底层类型必须是整数类型，实际类型 '{}'", elem_type->name())
        );
    }

    std::optional<GlobalStringIndex> enum_name = std::nullopt;
    if (info.symbol != SymbolInfoRef::INVALID_REF) {
        enum_name = info.symbol->name;
    }

    TypeRef enum_type = enum_type_impl(info.decl_ast, enum_name, elem_type, info.scope);

    TypeRef meta = type_type();
    Value v = make_value(meta);
    v.type_val(enum_type);

    {
        // 副作用：枚举符号绑定 type 值 + Solved
        if (info.symbol != SymbolInfoRef::INVALID_REF) {
            info.symbol->val(v);
            info.symbol->state = SymbolState::Solved;
        }
    }

    // 注册枚举字段到 enum_scope
    ScopeRef enum_scope = enum_type->enum_info.enum_scope;
    i128 next_auto_value = 0;
    for (auto&& it : info.fields) {
        auto& ef = it;

        Value field_val;
        if (ef.value_inst != INVALID_INST) {
            field_val = result_context().result_value_opt(ef.value_inst).value_or(make_value());
            if (!field_val) {
                return {};
            }

            ASSERT(field_val.type == elem_type);
            next_auto_value = field_val.integer_val() + 1;
            field_val.set_type(enum_type);
        } else {
            field_val = make_value(elem_type);
            field_val.integer_val(next_auto_value);

            if (check_integer_overflow(field_val.integer_val(), elem_type)) {
                return make_result(
                    pc_ref, inst_error(pc_ref, "枚举判别值溢出（底层类型 '{}'）", elem_type->name())
                );
            }

            next_auto_value += 1;
        }
        field_val.set_type(enum_type);

        // 副作用：注册枚举字段符号到 enum_scope + Solved
        SymbolInfoRef field_sym = find_symbol_ref_curr(enum_scope, ef.name);
        ASSERT(field_sym != SymbolInfoRef::INVALID_REF);
        if (ef.value_inst != INVALID_INST) {
            field_sym->val(CIRInstResultRef::init(ef.value_inst));
        } else {
            field_sym->val(field_val);
        }
        field_sym->state = SymbolState::Solved;
    }

    return make_result(
        {{pc_ref, ResultDesc::make_type_only(type_type())}, {pc_ref, ResultDesc::make_value(v)}}
    );
}

// handler: FinishStruct（写自身 type/value；填字段副作用保留）
AnalyzeResult Interpreter::analyze_FinishStruct(
    const CIRFinishStructInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    auto struct_decl_inst = info.struct_decl_inst;

    // 有具体字段值时，完成结构体类型（填字段）
    if (result_context().should_eval_for_lazy_eval({struct_decl_inst})
        && (curr_eval_mode() == EvalMode::FullEval
            || result_context().should_eval_for_lazy_eval(info.field_insts))) {
        TypeRef st = result_context().result_value_opt(struct_decl_inst).value().type_val();

        auto apply_align = [&]() -> AnalyzeResult {
            if (info.align_inst == INVALID_INST) {
                return {};
            }

            const auto align_val = result_context().result_value_opt(info.align_inst);
            if (!align_val.has_value()) {
                return make_result(
                    pc_ref, inst_error(info.align_inst, "#align 参数必须是编译期常量")
                );
            }
            if (!is_integer_or_untyped_type(align_val->type)) {
                return make_result(pc_ref, inst_error(info.align_inst, "#align 参数必须是整数"));
            }
            const i128 alignment = align_val->integer_val();
            if (alignment <= 0 || alignment > (i128(1) << 29)
                || (alignment & (alignment - 1)) != 0) {
                return make_result(
                    pc_ref, inst_error(info.align_inst, "#align 参数必须是 1 到 2^29 之间的 2 次幂")
                );
            }
            for (const StructField& field : st->struct_info.struct_fields) {
                const isize field_align = type_align_of(field.type);
                if (alignment < field_align) {
                    return make_result(
                        pc_ref,
                        inst_error(
                            info.align_inst,
                            "#align({}) 小于字段 '{}' 要求的对齐 {}",
                            static_cast<isize>(alignment),
                            get_global_string(field.name),
                            field_align
                        )
                    );
                }
            }
            st->struct_info.explicit_align = static_cast<isize>(alignment);
            return {};
        };

        bool already_finished = st->struct_info.struct_fields.count > 0;
        if (!already_finished) {
            Array<StructField> fields = make_array<StructField>(type_allocator());
            for (auto&& it : info.field_insts) {
                auto field_inst = it;
                auto& field_info = pkg->inst(field_inst).info<CIROperator::StructField>();

                const auto field_type_val = result_context()
                                                .result_value_opt(field_info.type_block_inst)
                                                .value_or(make_value());
                if (!field_type_val) {
                    return {};
                }
                if (auto e = check_var_type(temp_allocator(), field_type_val)) {
                    return make_result(
                        pc_ref,
                        inst_error(
                            pc_ref,
                            "结构体字段 '{}' {}",
                            get_global_string(field_info.name),
                            e.value()
                        )
                    );
                }
                TypeRef field_type = field_type_val.type_val();

                StructField sf;
                sf.name = field_info.name;
                sf.type = field_type;
                fields.push_back(sf);

                if (type_contains_by_value(sf.type, st)) {
                    return make_result(
                        pc_ref,
                        inst_error(
                            pc_ref,
                            "结构体 '{}' 包含自身（未通过指针间接引用），将导致无限大小",
                            get_global_string(sf.name)
                        )
                    );
                }
            }

            finish_unfinish_struct_type(st, fields);
        }

        auto align_result = apply_align();
        if (align_result.has_error()) {
            return align_result;
        }

        return make_result(
            {{pc_ref, ResultDesc::make_type_only(type_type())},
             {pc_ref,
              ResultDesc::make_value(result_context().result_value_opt(struct_decl_inst).value())}}
        );
    }

    return make_result({{pc_ref, ResultDesc::make_type_only(type_type())}});
}

// handler: GetOrInitUnion（写自身 type/value；未完成 union 类型 + 早绑符号）
AnalyzeResult Interpreter::analyze_GetOrInitUnion(
    const CIRGetOrInitUnionInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    std::optional<GlobalStringIndex> union_name = std::nullopt;
    if (info.symbol != SymbolInfoRef::INVALID_REF) {
        union_name = info.symbol->name;
    }

    // 未完成 union 类型（带 resolve 建的共享 scope，字段符号值稍后由 FinishUnion 填充）
    TypeRef st = union_type_impl(info.decl_ast, union_name, info.scope);

    // 保存创建时的调用实例：泛型逐实例解析字段类型用（null = 包级走全局）
    st->union_info.creation_instance = result_context().call_instance();

    // 副作用：未完成类型创建后立即绑定符号（自引用字段 *U
    // 不再误判循环依赖，镜像函数签名确定即绑定）
    if (info.symbol != SymbolInfoRef::INVALID_REF && info.symbol->state != SymbolState::Solved) {
        info.symbol->val(CIRInstResultRef::init(pc_ref, result_context().call_instance()));
        info.symbol->state = SymbolState::Solved;
    }

    TypeRef tt = type_type();
    Value v = make_value(tt);
    v.type_val(st);

    if (!result_context().has_result_type(pc_ref)) {
        return make_result(
            {{pc_ref, ResultDesc::make_type_only(type_type())}, {pc_ref, ResultDesc::make_value(v)}}
        );
    }
    return make_result({{pc_ref, ResultDesc::make_value(v)}});
}

// handler: FinishUnion（写自身 type/value；填 union_scope 字段符号副作用保留）
AnalyzeResult Interpreter::analyze_FinishUnion(
    const CIRFinishUnionInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    auto union_decl_inst = info.union_decl_inst;

    if (result_context().should_eval_for_lazy_eval({union_decl_inst})
        && (curr_eval_mode() == EvalMode::FullEval
            || result_context().should_eval_for_lazy_eval(info.field_insts))) {
        TypeRef ut = result_context().result_value_opt(union_decl_inst).value().type_val();
        ScopeRef union_scope = ut->union_info.union_scope;

        // 字段符号已由 FinishUnion 填充 → 跳过（重入/缓存命中）
        bool already_finished = false;
        for (const auto& entry : *union_scope) {
            const SymbolInfo& sym = entry.value;
            if (sym.has_val()) {
                already_finished = true;
                break;
            }
        }

        if (!already_finished) {
            for (auto&& it : info.field_insts) {
                auto field_inst = it;
                auto& field_info = pkg->inst(field_inst).info<CIROperator::StructField>();

                const auto field_type_val = result_context()
                                                .result_value_opt(field_info.type_block_inst)
                                                .value_or(make_value());
                if (!field_type_val) {
                    return {};
                }
                if (auto e = check_var_type(temp_allocator(), field_type_val)) {
                    return make_result(
                        pc_ref,
                        inst_error(
                            pc_ref,
                            "联合体字段 '{}' {}",
                            get_global_string(field_info.name),
                            e.value()
                        )
                    );
                }
                TypeRef field_type = field_type_val.type_val();

                if (type_contains_by_value(field_type, ut)) {
                    return make_result(
                        pc_ref,
                        inst_error(
                            pc_ref,
                            "联合体 '{}' 包含自身（未通过指针间接引用），将导致无限大小",
                            get_global_string(field_info.name)
                        )
                    );
                }

                SymbolInfoRef field_sym = find_symbol_ref_curr(union_scope, field_info.name);
                ASSERT(field_sym != SymbolInfoRef::INVALID_REF);

                // 绑定 InCIRInstruction（镜像 enum）：字段类型由 result(type 的 creation_key) 解析
                field_sym->val(CIRInstResultRef::init(field_info.type_block_inst));
                field_sym->state = SymbolState::Solved;
            }
        }

        return make_result(
            {{pc_ref, ResultDesc::make_type_only(type_type())},
             {pc_ref,
              ResultDesc::make_value(result_context().result_value_opt(union_decl_inst).value())}}
        );
    }

    return make_result({{pc_ref, ResultDesc::make_type_only(type_type())}});
}

// handler: GetOrInitStruct（写自身 type/value）
AnalyzeResult Interpreter::analyze_GetOrInitStruct(
    const CIRGetOrInitStructInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    auto res = eval_GetOrInitStruct(pc_ref);

    // 副作用：未完成类型创建后立即绑定符号（自引用字段 *S
    // 不再误判循环依赖，镜像函数签名确定即绑定）
    if (info.symbol != SymbolInfoRef::INVALID_REF && info.symbol->state != SymbolState::Solved) {
        info.symbol->val(CIRInstResultRef::init(pc_ref, result_context().call_instance()));
        info.symbol->state = SymbolState::Solved;
    }

    if (!result_context().has_result_type(pc_ref)) {
        // TODO: type_type(undefined_type())得换成更规范的表示
        return make_result(
            {{pc_ref, ResultDesc::make_type_only(type_type())},
             {pc_ref, ResultDesc::make_value(res)}}
        );
    }
    return make_result({{pc_ref, ResultDesc::make_value(res)}});
}

// handler: BlockRef（进入子 Block 分析，dispatch 末尾 advance 越过）
AnalyzeResult Interpreter::analyze_BlockRef(
    const CIRBlockRefInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRBlockRef blk = info.block_ref;
    // BlockRef 的结果 = 它指向的块自己的结果（块内 Break 打裸块句柄 {blk,-1}）；回填给消费方
    auto blk_key = CIRInstructionRef(blk, pkg);

    if (pkg->block(blk).is_loop) {
        analyze_loop(blk);
    } else {
        analyze_block(blk, params.block_eval_mode);
    }

    if (result_context().has_error(blk_key)) {
        return make_result(pc_ref, ResultDesc::make_error());
    }

    auto val_opt = result_context().result_value_opt(blk_key);
    if (val_opt.has_value()) {
        return make_result(
            pc_ref,
            ResultDesc::make_value(
                result_context().result_type_opt(blk_key).value(), val_opt.value()
            )
        );
    }
    if (result_context().has_result_type(blk_key)) {
        return make_result(
            pc_ref, ResultDesc::make_type_only(result_context().result_type_opt(blk_key).value())
        );
    }
    return {};
}

// handler: CondBr（进入分支 Block 分析）
AnalyzeResult Interpreter::analyze_CondBr(
    const CIRCondBrInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    auto cond_inst = info.condition_inst;
    CIRBlockRef true_blk = info.true_block;
    CIRBlockRef false_blk = info.false_block;

    ASSERT(cond_inst != INVALID_INST);

    // 条件未就绪：&&/|| 的 lowering 把条件做成一个 BlockRef，而它可能排在
    // 本指令之后（同块靠后），线性扫描到这时还没分析。按需进入求值，
    // 否则 ResultType 会断言（正确行为见无短路的 `if F() == false`：那时
    // 条件是同块靠前的 Binary，已就绪，能正常报"操作数类型不同"）。
    if (!result_context().has_result_type(cond_inst)) {
        analyze_instruction_at(cond_inst);
    }
    if (!result_context().has_result_type(cond_inst)) {
        return {};
    }

    TypeRef cond_type = result_context().result_type_opt(cond_inst).value();
    if (cond_type != easy_type(Type_bool)) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref, "if 语句的条件表达式必须是布尔类型，实际类型 '{}'", cond_type->name()
            )
        );
    }

    if (curr_eval_mode() == EvalMode::FullEval) {
        // 执行模式：只分析选中的分支（另一分支 codegen 仍需要，交由 OnlyType 路径补齐）
        const auto cond_val = result_context().result_value_opt(cond_inst).value_or(make_value());
        if (!cond_val) {
            return make_result(pc_ref, inst_error(pc_ref, "if 条件在编译期求值时没有值"));
        }
        bool cond = cond_val.bool_val();

        CIRBlockRef chosen_blk = cond ? true_blk : false_blk;
        if (chosen_blk != INVALID_BLOCK) {
            analyze_block(chosen_blk, params.block_eval_mode);
        }
    } else {
        // 类型模式：短路 &&/||（is_short_circuit）且 cond 已知时，只分析活分支——
        // 死分支（右操作数）整体跳过：常量错误不报，也不产出任何结果
        // （codegen 端同样跳过该分支，见 CondBr 生成逻辑）。
        // cond 未知（左操作数为运行时值）时两分支都分析，照常求值定型。
        if (info.is_short_circuit && result_context().has_result_val(cond_inst)) {
            CIRBlockRef live_blk = result_context().result_value_opt(cond_inst).value().bool_val()
                                       ? true_blk
                                       : false_blk;
            if (live_blk != INVALID_BLOCK) {
                analyze_block(live_blk, EvalMode::TypeOnly);
            }
        } else {
            analyze_block(true_blk, EvalMode::TypeOnly);
            if (false_blk != INVALID_BLOCK) {
                analyze_block(false_blk, EvalMode::TypeOnly);
            }
        }
    }
    return {};
}

// handler: IfExpr（if 表达式；两臂是两个 Block，结果由臂的 Break 递送到本指令所在的块）
AnalyzeResult Interpreter::analyze_IfExpr(
    const CIRIfExprInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    // 已算出值则不重复分析（块迭代可能二次进入）
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    auto cond_inst = info.condition_inst;

    if (!result_context().has_result_type(cond_inst)) {
        return make_result(
            pc_ref, inst_error(pc_ref, "Compiler bug: IfExpr cond result_type not ready")
        );
    }

    TypeRef cond_type = result_context().result_type_opt(cond_inst).value();

    // 1. check cond
    {
        if (cond_type != easy_type(Type_bool)) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "if 语句的条件表达式必须是布尔类型，实际类型 '{}'", cond_type->name()
                )
            );
        }
    }

    if (curr_eval_mode() == EvalMode::FullEval && !result_context().has_result_val(cond_inst)) {
        return make_result(pc_ref, inst_error(pc_ref, "can't eval it in comptime"));
    }

    ASSERT(info.true_block != INVALID_BLOCK && info.false_block != INVALID_BLOCK);

    // 条件在编译期已知: 只分析活分支, 死分支忽略
    if (result_context().has_result_val(cond_inst)) {
        CIRBlockRef live_blk = result_context().result_value_opt(cond_inst).value().bool_val()
                                   ? info.true_block
                                   : info.false_block;

        analyze_block(live_blk);

        // 结果编译期确定：活臂块的结果整体搬到自身，残留 untyped 交下游 determine_type_of 收敛
        // （有外层类型转外层，无则默认）。IfExpr 自身恒为编译期常量，后端折叠不读活臂块。
        const auto live_blk_as_inst = CIRInstructionRef(live_blk, pkg);
        return make_result(pc_ref, ResultDesc::from(result_context().result_of(live_blk_as_inst)));
    }

    // 条件运行时未知：两臂都分析，类型统一
    analyze_block(info.true_block);
    analyze_block(info.false_block);

    const auto true_blk_as_inst = CIRInstructionRef(info.true_block, pkg);
    const auto false_blk_as_inst = CIRInstructionRef(info.false_block, pkg);

    const auto then_type = result_context().result_type_opt(true_blk_as_inst).value();
    const auto else_type = result_context().result_type_opt(false_blk_as_inst).value();

    AnalyzeResult r;
    TypeRef result_type = nullptr;

    // 两臂类型合并：都确定相同则直接用；都 untyped 先定 then 再拿它收敛
    // else；一确定一未定则传染；否则报错 臂结果落在臂块句柄上，直接对句柄 determine_type_of 收敛
    // untyped，nullptr = 已报错
    if (then_type == else_type) {
        if (is_untyped_type(then_type)) {
            result_type = determine_type_of(true_blk_as_inst, std::nullopt, pc_ref, r.writes);
            if (result_type != nullptr) {
                result_type = determine_type_of(false_blk_as_inst, result_type, pc_ref, r.writes);
            }
        } else {
            result_type = then_type;
        }
    } else if (is_untyped_type(then_type) && !is_untyped_type(else_type)) {
        result_type = determine_type_of(true_blk_as_inst, else_type, pc_ref, r.writes);
    } else if (is_untyped_type(else_type) && !is_untyped_type(then_type)) {
        result_type = determine_type_of(false_blk_as_inst, then_type, pc_ref, r.writes);
    } else {
        r.writes.push_back(
            {pc_ref,
             inst_error(
                 pc_ref,
                 "if 表达式两臂类型必须相同（实际 '{}' 与 '{}'）",
                 then_type->name(),
                 else_type->name()
             )}
        );
    }

    // result_type 为空 = 上面已报错（错误写入已在 r.writes），只在成功时写自身类型
    if (result_type != nullptr) {
        r.writes.push_back({pc_ref, ResultDesc::make_type_only(result_type)});
    }
    return r;
}

// handler: FunctionDecl（写自身函数类型值）
AnalyzeResult Interpreter::analyze_FunctionDecl(
    const CIRFunctionDeclInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    const auto& func = info;

    // extern "C" 符号名不做 mangle：泛型多实例会生成同名符号，直接拒绝
    if (func.is_extern_c && func.has_generic_param_type) {
        return make_result(
            pc_ref,
            inst_error(pc_ref, "extern \"C\" 函数不能是泛型：符号名不做 mangle，多个实例会撞名")
        );
    }

    // $T 泛型: 形参/返回类型都是 IdentVal(T), T 未填值时整份签名算不出来。
    // 判断条件是"T 有没有值"而非 has_generic_param_type —— 实例化会重跑本指令,
    // 用静态标记会第二次早退, 真签名永远算不出来。
    const bool has_unresolved_type_var = [&]() {
        for (auto type_var_inst : func.generic_param_type_var_insts) {
            if (!result_context().has_result_val(type_var_inst)) {
                return true;
            }
        }
        return false;
    }();

    if (has_unresolved_type_var) {
        // 发一个 type 未定但带 func_key 的函数值: 调用点据此找回本指令去实例化。
        // 裸 undefined 而非假函数类型 —— 漏掉的消费点会报可读的错, 不会静默通过检查。
        Value v = make_value();
        v.func_val(CIRInstResultRef::init(pc_ref, result_context().call_instance()));

        AnalyzeResult r;
        r.writes.push_back({pc_ref, ResultDesc::make_value(v)});

        // 符号照常绑定并 Solved: 否则 IdentVal(add) 命中 Solving 会误报循环依赖
        if (info.symbol != SymbolInfoRef::INVALID_REF) {
            info.symbol->val(CIRInstResultRef::init(pc_ref));
            info.symbol->state = SymbolState::Solved;
        }

        return r;
    }

    // 形参类型块先算：非 comptime 的 type 形参要在返回类型求值前拦下
    if (func.param_types_blk != INVALID_BLOCK) {
        analyze_block(func.param_types_blk);
    }

    // 解析参数类型
    Array<TypeRef> param_types = make_array<TypeRef>(permanent_allocator());

    FOR(func.arg_type_insts) {
        if (it != INVALID_INST) {
            const auto arg_type_val = result_context().result_value_opt(it).value_or(make_value());
            if (!arg_type_val) {
                return {};
            }
            if (auto e = check_var_type(temp_allocator(), arg_type_val, true)) {
                return make_result(pc_ref, inst_error(pc_ref, "函数形参 {}", e.value()));
            }
            param_types.push_back(arg_type_val.type_val());
        } else {
            // var_arg
            param_types.push_back(easy_type(Type_var_arg_c));
        }
    }

    FOR(func.arg_decl_insts) {
        if (!func.is_comptime && func.arg_type_insts[it_index] != INVALID_INST) {
            const auto arg_type_val = result_context()
                                          .result_value_opt(func.arg_type_insts[it_index])
                                          .value_or(make_value());
            if (!arg_type_val) {
                return {};
            }
            if (is_type_type(arg_type_val.type_val())) {
                return make_result(
                    pc_ref,
                    inst_error(
                        it, "类型 'type' 的参数要求函数声明为 comptime（用 '$()' 包裹参数列表）"
                    )
                );
            }
        }
    }

    if (func.return_type_blk != INVALID_BLOCK) {
        analyze_block(func.return_type_blk);
    }

    TypeRef return_type = undefined_type();
    if (func.return_type_inst != INVALID_INST) {
        if (result_context().has_result_val(func.return_type_inst)) {
            // 纯编译期函数返回的是类型/值本身，不受存储布局限制；void
            // 只有返回类型位置合法，跳过检查
            if (!is_pure_comptime_func(func, result_context())
                && result_context().result_value_opt(func.return_type_inst).value().type_val()->kind
                       != Type_void) {
                if (auto e = check_var_type(
                        temp_allocator(),
                        result_context().result_value_opt(func.return_type_inst).value()
                    )) {
                    return make_result(pc_ref, inst_error(pc_ref, "函数返回 {}", e.value()));
                }
            }
            return_type =
                result_context().result_value_opt(func.return_type_inst).value().type_val();
        }
    }

    AnalyzeResult r; // 自身函数类型值 + 可选 body 跳转

    {
        TypeRef func_type_type = function_type(param_types, return_type, func.is_extern_c);
        Value v = make_value(func_type_type);

        {
            auto func_key = CIRInstResultRef::init(pc_ref, result_context().call_instance());
            v.func_val(func_key);
        }

        // DEBUG_TRACE("to set type and result for func {}", sym ? sym->name :
        // xp_make_string(permanent_allocator(), "<anon>"));

        r.writes.push_back({pc_ref, ResultDesc::make_value(v)});
        // 副作用：函数值同步写进 pkg->results（递归引用需在 body 分析前可查）
        if (func.has_generic_param_type) {
            // 泛型实例的真签名只落本实例: 写包全局会冲掉模板那份 undefined 标记,
            // 别的调用点就不再触发实例化。这里也是自递归的断点 —— body 在下面的
            // handler 内部分析, 那时 r.writes 还没被 dispatch 应用, 只有这一句可见。
            result_context().result_of(pc_ref).set_val(v);
        } else {
            pkg->result_of(pc_ref).set_val(v);
        }
        if (info.symbol != SymbolInfoRef::INVALID_REF) {
            // 副作用：函数符号签名确定即绑定 FunctionDecl 并置 Solved（递归引用不误判循环依赖）
            info.symbol->val(CIRInstResultRef::init(pc_ref));
            info.symbol->state = SymbolState::Solved;
        }
    }

    // extern_C 签名约束（数组形参/返回值等）由 type_check 统一判定
    if (func.is_extern_c) {
        xpString sig_err = {};

        if (!check_extern_c_func(permanent_allocator(), param_types, return_type, sig_err)) {
            return make_result(pc_ref, inst_error(pc_ref, "{}", sig_err));
        }

        // 变参定义需要 va_list（尚未提供），现阶段只允许声明
        if (func.body_inst != INVALID_INST && param_types.count > 0
            && param_types[param_types.count - 1]->kind == Type_var_arg_c) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "extern \"C\" 函数暂不支持定义可变参数函数（缺少 va_list）")
            );
        }
    }

    bool is_pure_comptime = is_pure_comptime_func(func, result_context());
    if (func.body_inst == INVALID_INST) {
        // 纯声明（extern "C" / #builtin / 跨包引用）：没有函数体可分析
    } else {
        ASSERT_MSG(!func.is_builtin, "builtin function must not have body");

        if (is_pure_comptime) {
            // 纯编译期函数：跳过 body（body 不在父块发 BlockRef，dispatch 默认 advance 越过
            // FunctionDecl 自身即可）
        } else {
            // 普通运行时函数：TypeOnly body — 外层 const 块可能是 FullEval，需强制 TypeOnly 隔离
            // body_inst 是裸块句柄 {blk,-1}，显式进块分析（不经父块线性扫描的 BlockRef 指令）
            analyze_block(func.body_inst.block_ref, EvalMode::TypeOnly);
        }
    }

    // 函数登记进 lcir 工作表统一在 capture_lcir_function（apply_result 调用点平级）处理，这里不再收
    return r;
}

// handler: InstantiateFunc（$T 模板按实参类型具化）
// 与 DetermineType 同模式：不写自身结果，靠 CIR_TARGETS(called_thing) 把状态传播到被调对象
AnalyzeResult Interpreter::analyze_InstantiateFunc(
    const CIRInstantiateFuncInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    CIRInstructionRef called_inst = info.called_thing;

    if (!result_context().has_result_val(called_inst)) {
        return {};
    }

    // 只处理未解析的 $T 模板；其余（普通函数、运行期函数指针）原样不动
    const Value called_val = result_context().result_value_opt(called_inst).value();
    if (!called_val.is_unresolved_func_val()) {
        return {};
    }

    const FuncValue fv = called_val.unresolved_func_val();
    const CIRPackageRef callee_pkg_ref = fv.func_key.inst_ref.pkg;
    const CIRInstructionRef func_decl_pc = fv.func_key.inst_ref;
    const CIRFunctionDeclInfo& generic_func =
        callee_pkg_ref->inst(func_decl_pc).info<CIROperator::FunctionDecl>();

    // TODO: REPEAT
    // 模板没有可查的签名，arity 直接用形参个数比
    const auto arg_count = info.arg_insts.count;
    const auto param_count = generic_func.arg_decl_insts.count;
    if (arg_count != param_count) {
        return make_result(
            called_inst,
            inst_error(pc_ref, "实参数量不匹配：期望 {} 个，实际 {} 个", param_count, arg_count)
        );
    }

    AnalyzeResult r;
    auto type_args = make_array<TypeRef>(permanent_allocator());
    auto key_refs = make_array<CIRInstResultRef>(permanent_allocator());
    CIRResultInstanceRef parent_instance;
    if (auto *inst_ptr = curr_instance()) {
        parent_instance = inst_ptr->ctx.call_instance();
    }

    // $T 由声明位实参决定：untyped 实参在此补默认类型（复用 DetermineType 的类型确定化）
    for (auto&& it : generic_func.generic_param_type_var_param_indices) {
        const isize decl_arg_index = it;
        const CIRInstructionRef decl_arg_inst = info.arg_insts[decl_arg_index];

        if (!result_context().has_result_type(decl_arg_inst)) {
            return {};
        }

        const TypeRef type_arg =
            determine_type_of(decl_arg_inst, std::nullopt, decl_arg_inst, r.writes);
        if (type_arg == nullptr) {
            return r;
        }
        type_args.push_back(type_arg);
        key_refs.push_back(CIRInstResultRef::init(decl_arg_inst, parent_instance));
    }

    // 另起一个只看得见 callee 包的 interp 来具化
    Interpreter callee_interp(
        xp_heap_allocator(),
        fv.func_key.inst_ref.pkg->package_ref,
        EvalInstance::make(fv.func_key.inst_ref.pkg, generic_func.slot_count, permanent_allocator())
    );

    // $T 实例化: 用类型实参开一个独立 CIRResultInstance, 把类型变量的值填进去,
    // 然后重跑签名块 + FunctionDecl —— 签名怎么算、body 怎么分析全部复用现成路径。
    // 流程与 analyze_Call 的编译期调用段同构, 差别只在: 类型变量不占槽(不走变量槽),
    // 入口是签名块+FunctionDecl 而非 body(要的是签名不是返回值)。
    ASSERT(type_args.count == generic_func.generic_param_type_var_insts.count);

    FuncCallKey cache_key = {
        .func_decl_pc = func_decl_pc,
        .comptime_arg_refs = key_refs,
        .is_generic_instance = true,
    };
    CIRResultInstanceRef lexical_parent = fv.func_key.result_instance;
    if (lexical_parent == CIRResultInstanceRef::INVALID_REF) {
        lexical_parent = callee_pkg_ref->root_instance();
    }
    cache_key.owning_instance = lexical_parent;
    CIRResultInstanceRef callee_result_instance =
        callee_pkg_ref->get_or_init_result_instance(cache_key, lexical_parent);

    // 已实例化 / 自递归重入 → 复用。真签名在 body 分析之前已登记（analyze_FunctionDecl
    // 的泛型支），所以递归重入时必然命中。result_ptr_of 不 insert，新实例这里是干净的 miss
    if (const CIRInstResult *cached = callee_result_instance->result_ptr_of(func_decl_pc)) {
        if (cached->state == CIRResultState::WholeValue) {
            r.writes.push_back({called_inst, ResultDesc::make_value(cached->actual_val())});
            return r;
        }
    }

    // 帧是本 interp 自己的（构造时已入链）；把它的 ctx 绑到本次实例
    callee_interp.eval_instance.ctx.enter_call(cache_key, lexical_parent);

    // 填类型变量：不占内存也不被 Load，IdentVal(T) 经 sym->result(curr_cache_key())
    // 查 result_instance_map 命中本实例的这个槽
    FOR(generic_func.generic_param_type_var_insts) {
        Value tv = make_value(type_type());
        tv.type_val(type_args[it_index]);
        callee_interp.result_context().result_of(it).set_val(tv);
    }

    callee_interp.analyze_instruction_at(func_decl_pc, curr_eval_mode());

    if (!callee_interp.result_context().has_result_val(func_decl_pc)) {
        return make_result(called_inst, inst_error(pc_ref, "泛型函数实例化失败：签名无法确定"));
    }

    const auto instantiated = callee_interp.result_context().result_value_opt(func_decl_pc).value();
    r.writes.push_back({called_inst, ResultDesc::make_value(instantiated)});
    return r;
}

// handler: Call（写自身返回值；编译期调用 push/pop instance 副作用保留）
AnalyzeResult Interpreter::analyze_Call(
    const CIRCallInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    const auto& call_info = info;
    CIRInstructionRef called_inst = call_info.called_thing;

    TypeRef called_type = result_context().result_type_opt(called_inst).value_or(INVALID_TYPE);
    if (!called_type) {
        return {};
    }

    if (is_pointer_type(called_type) && is_function_type(called_type->pointed_type)) {
        called_type = called_type->pointed_type;
    }

    if (!is_function_type(called_type)) {
        return make_result(
            pc_ref, inst_error(pc_ref, "调用了非函数值（实际类型 '{}'）", called_type->name())
        );
    }

    auto& param_types = called_type->function_info.param_types;

    // 参数数量检查
    isize non_var_arg_count = 0;
    bool has_var_arg = false;
    FOR(param_types) {
        if (it == easy_type(Type_var_arg_c)) {
            has_var_arg = true;
        } else {
            non_var_arg_count++;
        }
    }

    isize arg_count = call_info.arg_insts.count;
    if (has_var_arg) {
        if (arg_count < non_var_arg_count) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "实参过少：至少需要 {} 个，实际 {} 个", non_var_arg_count, arg_count
                )
            );
        }
    } else {
        if (arg_count != param_types.count) {
            return make_result(
                pc_ref,
                inst_error(
                    pc_ref, "实参数量不匹配：期望 {} 个，实际 {} 个", param_types.count, arg_count
                )
            );
        }
    }

    AnalyzeResult r; // 自身返回值
    const auto return_type = called_type->function_info.return_type;
    r.writes.push_back({pc_ref, ResultDesc::make_type_only(return_type)});

    bool force_eval = false;

    // 如果调用的是纯编译期函数, 则强制 FullEval
    if (result_context().has_result_val(called_inst)) {
        Value called_val = result_context().result_value_opt(called_inst).value();
        auto fv = called_val.func_val();
        auto func_info = fv.func_key.inst().info<CIROperator::FunctionDecl>();

        auto ctx = CIRResultContext::create(fv.func_key.inst_ref.pkg);
        if (fv.func_key.result_instance != CIRResultInstanceRef::INVALID_REF) {
            ctx.enter_call_instance(fv.func_key.result_instance);
        }
        if (is_pure_comptime_func(func_info, ctx)) {
            force_eval = true;
        }

        DEBUG_TRACE(
            "Call force_eval: pc={}, callee_decl={}, is_comptime={}, return_type_inst={}, force_eval={}",
            pc_ref,
            fv.func_key.inst_ref,
            func_info.is_comptime,
            func_info.return_type_inst,
            force_eval
        );
    } else {
        DEBUG_TRACE(
            "Call force_eval: pc={}, called_inst={} has no value -> force_eval stays false",
            pc_ref,
            called_inst
        );
    }

    const EvalMode saved_mode = frames.back().mode;
    if (force_eval) {
        // 纯编译期函数调用强制求值
        frames.back().mode = EvalMode::FullEval;
    }

    defer(frames.back().mode = saved_mode;);

    // 编译期执行
    if (curr_eval_mode() == EvalMode::FullEval) {
        ASSERT(result_context().has_result_val(called_inst));

        const auto called_val = result_context().result_value_opt(called_inst).value();
        const auto fv = called_val.func_val();
        const CIRPackageRef callee_pkg_ref = fv.func_key.inst_ref.pkg;
        CIRPackage& callee_pkg = *callee_pkg_ref;

        const auto func_decl_pc = fv.func_key.inst_ref;
        const auto& func = callee_pkg.inst(func_decl_pc).info<CIROperator::FunctionDecl>();

        if (!result_context().has_result_val(call_info.arg_insts)) {
            r.writes.push_back({pc_ref, inst_error(pc_ref, "编译期无法调用实参不是常量的函数")});
            return r;
        }

        FuncCallKey cache_key = {
            .func_decl_pc = func_decl_pc,
            .comptime_arg_refs = make_array<CIRInstResultRef>(permanent_allocator())
        };
        CIRResultInstanceRef parent_instance;
        if (auto *inst_ptr = curr_instance()) {
            parent_instance = inst_ptr->ctx.call_instance();
        }
        for (auto&& it : call_info.arg_insts) {
            cache_key.comptime_arg_refs.push_back(CIRInstResultRef::init(it, parent_instance));
        }

        CIRResultInstanceRef lexical_parent = fv.func_key.result_instance;
        if (lexical_parent == CIRResultInstanceRef::INVALID_REF) {
            lexical_parent = callee_pkg.root_instance();
        }
        cache_key.owning_instance = lexical_parent;
        const auto callee_result_instance =
            callee_pkg.get_or_init_result_instance(cache_key, lexical_parent);

        // 递归重入：命中提前登记的结果直接复用（InProgress 用于中断递归）
        const CIRInstResult *cached = callee_result_instance->result_ptr_of(func.body_inst);
        if (cached && cached->state == CIRResultState::Error) {
            r.writes.push_back({pc_ref, ResultDesc::make_error()});
            return r;
        }
        if (cached
            && (cached->state == CIRResultState::WholeValue
                || cached->state == CIRResultState::InProgress)) {
            if (cached->state == CIRResultState::WholeValue
                && cached->actual_val().type == easy_type(Type_void)) {
                r.writes.push_back({pc_ref, ResultDesc::make_type_only(easy_type(Type_void))});
            } else {
                r.writes.push_back({pc_ref, ResultDesc::make_value(cached->actual_val())});
            }
            return r;
        }

        if (func.is_extern_c) {
            r.writes.push_back({pc_ref, inst_error(pc_ref, "编译期无法调用 extern \"C\" 函数")});
            return r;
        }

        // 编译期调用深度上限
        static isize call_depth = 0;
        constexpr isize MAX_CALL_DEPTH = 10000;
        if (call_depth > MAX_CALL_DEPTH) {
            r.writes.push_back(
                {pc_ref,
                 inst_error(pc_ref, "循环依赖或递归过深（最大调用深度 {}）", MAX_CALL_DEPTH)}
            );
            return r;
        }
        ++call_depth;
        defer(--call_depth);

        // 建 callee、填参、跑完 body，再收尾
        auto eval_inst = EvalInstance::make(callee_pkg_ref, func.slot_count, permanent_allocator());
        eval_inst.ctx.enter_call(cache_key, lexical_parent);

        Interpreter callee_interp(
            xp_heap_allocator(), callee_pkg.package_ref, std::move(eval_inst)
        );

        FOR_0_TO(func.arg_decl_insts.count) {
            // 实参在调用侧取好，槽在 callee 侧分配
            const auto arg_type = result_context().result_type_opt(call_info.arg_insts[it]).value();
            const auto arg_val = result_context().result_value_opt(call_info.arg_insts[it]).value();

            const auto slot = context()->static_values.alloc_value(arg_type);
            *slot = Value::zero(arg_type, permanent_allocator());
            Pointer::make_slot(slot).store(arg_val, permanent_allocator());

            callee_interp.eval_instance.var_ptrs[it] = Pointer::make_slot(slot);
        }

        callee_interp.analyze_block(func.body_inst.block_ref, curr_eval_mode());

        const bool body_has_error = callee_interp.result_context().has_error(func.body_inst);
        const bool has_return = callee_interp.result_context().has_result_val(func.body_inst);

        Value return_val = {};
        if (has_return) {
            return_val = clone_value(
                callee_interp.result_context().result_value_opt(func.body_inst).value(),
                permanent_allocator()
            );
            callee_result_instance->result_of(func.body_inst).set_val(return_val);
        }

        if (body_has_error) {
            r.writes.push_back({pc_ref, ResultDesc::make_error()});
        }
        if (has_return) {
            r.writes.push_back({pc_ref, ResultDesc::make_value(return_val)});
        } else if (!body_has_error && func.return_type_inst == INVALID_INST) {
            // 返回类型 '?'（infer）：没有返回值即 void
            r.writes.push_back({pc_ref, ResultDesc::make_type_only(easy_type(Type_void))});
        } else if (!body_has_error && return_type != easy_type(Type_void)) {
            r.writes.push_back(
                {pc_ref,
                 inst_error(pc_ref, "编译期调用未产出返回值（返回类型 '{}'）", return_type->name())}
            );
        }
    }

    return r;
}

// handler: IdentRef（写自身 LValue 类型/地址；符号按需分析副作用保留）
AnalyzeResult Interpreter::analyze_IdentRef(
    const CIRIdentRefInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    auto sym = info.symbol;

    if (sym == SymbolInfoRef::INVALID_REF) {
        return make_result(
            pc_ref, inst_error(pc_ref, "未定义标识符 '{}'", get_global_string(info.ident))
        );
    }

    if (sym->is_built_in()) {
        return make_result(
            pc_ref, inst_error(pc_ref, "内建 '{}' 只能被调用", get_global_string(sym->name))
        );
    }

    if (!sym->is_var_decl() && !sym->is_const_decl_and_func()) {
        // 包符号无左值地址：透传包值，供 FieldPtr 解析成员（如 &foo.func）
        if (analyze_symbol_of_package(*this, sym)) {
            auto pr = sym->result(curr_cache_key());

            if (pr.state == CIRResultState::WholeValue && is_package_type(pr.actual_val().type)) {
                return make_result(pc_ref, ResultDesc::make_value(pr.type(), pr.actual_val()));
            }
        }

        return make_result(
            pc_ref, inst_error(pc_ref, "标识符 '{}' 不是可寻址实体", get_global_string(sym->name))
        );
    }

    if (!analyze_symbol_of_package(*this, sym)) {
        return make_result(
            pc_ref, inst_error(pc_ref, "求值 '{}' 时检测到循环依赖", get_global_string(sym->name))
        );
    }

    // 全局变量只在运行期代码里可寻址
    if (sym->is_var_decl() && curr_eval_mode() == EvalMode::FullEval) {
        CIRInstResultRef var_key = sym->val_as_inst_key();
        if (var_key.inst_ref.pkg->inst(var_key.inst_ref).op == CIROperator::GlobalVariableDecl) {
            return make_result(
                pc_ref,
                inst_error(pc_ref, "编译期不能读取全局变量 '{}'", get_global_string(sym->name))
            );
        }
    }

    // 注：val 绑定指令不是本 op 的 refs（符号经 symbol 字段），dispatch 短路不覆盖，这里显式传播
    if (sym->value_store_type == ValueStoreType::InCIRInstruction) {
        if (propagate_error({sym->val_as_inst_key().inst_ref})) {
            return {};
        }
    }

    auto r = sym->result(curr_cache_key());
    if (r.state == CIRResultState::Error || r.state == CIRResultState::NothingYet) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref, "标识符 '{}' 无可用结果（符号未求值或出错）", get_global_string(sym->name)
            )
        );
    }
    if (has_instance() && (r.state == CIRResultState::WholeValue)) {
        if (sym->is_var_decl()) {
            CIRInstResultRef var_key = sym->val_as_inst_key();
            const CIRVariableDeclInfo& vd =
                var_key.inst_ref.pkg->inst(var_key.inst_ref).info<CIROperator::VariableDecl>();

            // slot < 0 = 不占槽的编译期变量（$T 的类型变量），只能经 IdentVal 读值
            ASSERT_MSG(vd.slot >= 0, "IdentRef 作用于不占 var_ptrs 槽位的变量");

            // VariableDecl 的结果里就是变量槽地址；跨实例由实例链解析，不依赖当前帧的 var_ptrs
            return make_result(
                pc_ref, ResultDesc::make_value(r.type(), r.actual_val(), CIRValueKind::LValue)
            );
        } else {
            if (r.state == CIRResultState::WholeValue) {
                return make_result(
                    pc_ref,
                    ResultDesc::make_value(
                        r.actual_val().type, r.actual_val(), CIRValueKind::LValue
                    )
                );
            }
        }
    } else if (
        sym->is_const_decl_and_func()
        && result_context().has_result_val(sym->val_as_inst_key().inst_ref)
    ) {
        Value const_val =
            result_context().result_value_opt(sym->val_as_inst_key().inst_ref).value();
        return make_result(
            pc_ref, ResultDesc::make_value(const_val.type, const_val, CIRValueKind::LValue)
        );
    }

    // 仅类型：恒为 LValue，actual = 指向逻辑类型的指针（codegen 据此分配/取地址）
    ResultDesc res = ResultDesc::make_type_only(r.type(), CIRValueKind::LValue);
    res.set_actual_type(pointer_type(r.type()));
    return make_result(pc_ref, res);
}

// handler: IdentVal（写自身 type/value）
AnalyzeResult Interpreter::analyze_IdentVal(
    const CIRIdentValInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    auto sym = info.symbol;

    if (sym == SymbolInfoRef::INVALID_REF) {
        return make_result(
            pc_ref, inst_error(pc_ref, "未定义标识符 '{}'", get_global_string(info.ident))
        );
    }

    if (sym->is_built_in()) {
        return make_result(
            pc_ref, inst_error(pc_ref, "内建 '{}' 只能被调用", get_global_string(sym->name))
        );
    }

    if (sym->is_var_decl()) {
        return make_result(
            pc_ref,
            inst_error(pc_ref, "IdentVal 只应作用于常量，'{}' 是变量", get_global_string(sym->name))
        );
    }

    // 以支持顶层constDecl的顺序无关声明
    if (!analyze_symbol_of_package(*this, sym)) {
        return make_result(
            pc_ref, inst_error(pc_ref, "求值 '{}' 时检测到循环依赖", get_global_string(sym->name))
        );
    }

    auto r = sym->result(curr_cache_key());
    if (r.state == CIRResultState::Error || r.state == CIRResultState::NothingYet) {
        return make_result(
            pc_ref,
            inst_error(
                pc_ref, "标识符 '{}' 无可用结果（符号未求值或出错）", get_global_string(sym->name)
            )
        );
    }
    if (r.state == CIRResultState::WholeValue) {
        return make_result(pc_ref, ResultDesc::make_value(r.actual_val()));
    }
    return make_result(pc_ref, ResultDesc::make_type_only(r.type()));
}

AnalyzeResult Interpreter::analyze_ImportPackage(
    const CIRImportPackageInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (result_context().has_result_val_in_curr_instance_and_pkg(pc_ref)) {
        return {};
    }

    // import 是编译期求值：compile_package_from_import 解析路径→查表/现场构建（循环 import
    // 在查表时检测报错）
    xpString cycle_err = xp_make_string_zero();
    auto pkg_opt = compile_package_from_import(get_global_string(info.path), &cycle_err);
    if (pkg_opt.is_none()) {
        if (xp_string_count(cycle_err) > 0) {
            return make_result(pc_ref, inst_error(pc_ref, "{}", cycle_err));
        }
        return make_result(
            pc_ref, inst_error(pc_ref, "找不到包 '{}'", get_global_string(info.path))
        );
    }

    PackageRef pkg_ref{pkg_opt.unwrap().index};
    Value v = make_value(package_type(pkg_ref));
    v.package_val(pkg_ref);
    return make_result(pc_ref, ResultDesc::make_value(v.type, v));
}

// handler: PublishReturnValue（提前登记返回值到目标块, 供递归调用命中）
AnalyzeResult Interpreter::analyze_PublishReturnValue(
    const CIRPublishReturnValueInfo& info, CIRInstructionRef pc_ref, const AnalyzeParams& params
) {
    if (!result_context().has_result_val(info.value_inst)) {
        return {};
    }

    // TODO: 抽象泄漏
    auto& slot = result_context().result_of(info.target_block);
    if (slot.state == CIRResultState::NothingYet || slot.state == CIRResultState::OnlyType) {
        slot.set_val_in_progress(result_context().result_value_opt(info.value_inst).value());
    }

    return {};
}

bool analyze_symbol_of_package(Interpreter& interp, SymbolInfoRef sym) {
    if (sym->state == SymbolState::Unsolved) {
        // 声明还没解析：按需让 analyser 解析
        if (sym->ast != nullptr
            && (sym->ast->type == AstType_ConstDecl || sym->ast->type == AstType_VariableDecl)) {
            resolve_symbol_decl(sym);
        }

        if (!sym->has_val() && sym->ast != nullptr && sym->ast->type == AstType_ConstDecl
            && sym->ast->ConstDecl.resolved) {
            CIRBuilder::build_inst_for_const_decl(sym->package, sym->ast);
        } else if (
            !sym->has_val() && sym->ast != nullptr && sym->ast->type == AstType_VariableDecl
            && sym->ast->VariableDecl.resolved
        ) {
            CIRBuilder::build_inst_for_global_var_decl(sym->package, sym->ast);
        }

        // 符号尚未绑定指令（其 CIR 未建/未分析）：无 CIR 可跑，放行走调用点的
        // "无可用结果"检查报错
        if (!sym->has_val()) {
            return true;
        }

        // 跨包：另起一个只看得见该符号所属包的 interpreter，结果落它自己的全局上下文
        if (sym->inst_key.inst_ref.pkg != interp.pkg) {
            Interpreter sub(
                xp_heap_allocator(),
                sym->inst_key.inst_ref.pkg->package_ref,
                EvalInstance::make(sym->inst_key.inst_ref.pkg, 0, permanent_allocator())
            );
            analyze_symbol_of_package(sub, sym);

            return sym->state != SymbolState::Solving;
        }

        // 同包：压一个带包全局上下文的单指令帧并当场跑完，结果落全局，不污染触发实例
        const auto sym_inst = sym->val_as_inst_key().inst_ref;
        BlockFrame frame = {
            .blk = sym_inst.block_ref,
            .pc = sym_inst,
            .end = sym_inst.inst_index + 1,
            .mode = interp.curr_eval_mode(),
            .ctx_override = CIRResultContext::create(interp.pkg),
            .mark_done = false,
        };
        const isize depth = interp.frames.count;
        interp.frames.push_back(frame);
        interp.run_until(depth);
    } else if (sym->state == SymbolState::Solving) {
        // 循环依赖，让上层报错
        return false;
    }

    return true;
}
