#pragma once

#include <optional>

#include "array.hpp"
#include "value.hpp"
#include "cir_builder.hpp"

//
// 公共接口
//
void analyze_package(PackageRef pkg, xpAllocator allocator);

//
//
//

struct CIRPackage;

// 轻量结果描述：handler 产出的临时结果（不持池槽），apply_result 时统一落进目标结果槽
struct ResultDesc {
    CIRResultState state = CIRResultState::NothingYet;
    CIRValueKind value_kind = CIRValueKind::RValue;

    std::optional<TypeRef> implicit_type = std::nullopt;

    static ResultDesc make_value(TypeRef t, Value v, CIRValueKind vk = CIRValueKind::RValue) {
        ResultDesc r;
        r.state = CIRResultState::WholeValue;
        r.outstanding_type = t;
        r.val = v;
        r.value_kind = vk;
        return r;
    }

    static ResultDesc make_value(Value v) {
        ResultDesc r;
        r.state = CIRResultState::WholeValue;
        r.outstanding_type = v.type;
        r.val = v;
        r.value_kind = CIRValueKind::RValue;
        return r;
    }

    static ResultDesc make_type_only(TypeRef t, CIRValueKind vk = CIRValueKind::RValue) {
        ResultDesc r;
        r.state = CIRResultState::OnlyType;
        r.outstanding_type = t;
        r.val.type = t;
        r.value_kind = vk;
        return r;
    }

    static ResultDesc make_error() {
        ResultDesc r;
        r.state = CIRResultState::Error;
        return r;
    }

    static ResultDesc from(const CIRInstResult& src) {
        ASSERT(
            src.state == CIRResultState::WholeValue || src.state == CIRResultState::OnlyType
            || src.state == CIRResultState::Error
        );

        if (src.state == CIRResultState::Error) {
            return ResultDesc::make_error();
        }

        ResultDesc r;
        r.state = src.state;
        r.value_kind = src.value_kind;
        r.implicit_type = src.implicit_type;

        r.outstanding_type = src.type();
        if (src.state == CIRResultState::OnlyType) {
            r.val.type = src.actual_type();
        } else if (src.state == CIRResultState::WholeValue) {
            r.val = src.actual_val();
        }

        return r;
    }

    TypeRef type() const {
        return outstanding_type;
    }
    TypeRef actual_type() const {
        return val.type;
    }
    const Value& val_ref() const {
        return val;
    }

    void set_type(TypeRef new_type) {
        outstanding_type = new_type;
        val.type = new_type;
        if (state == CIRResultState::NothingYet) {
            state = CIRResultState::OnlyType;
        }
    }
    void set_actual_type(TypeRef new_type) {
        val.type = new_type;
    }
    void set_val(Value new_val) {
        val = new_val;
        if (state == CIRResultState::NothingYet || state == CIRResultState::OnlyType) {
            state = CIRResultState::WholeValue;
        }
    }

private:
    Value val; // 临时值（WholeValue 携带；OnlyType 时 .type 作实际类型）
    TypeRef outstanding_type = nullptr;
};

struct ResultWrite {
    CIRInstructionRef ref;
    ResultDesc result;
};

struct AnalyzeResult {
    Array<ResultWrite> writes;

    AnalyzeResult();
    AnalyzeResult(ResultDesc result, CIRInstructionRef ref);

    inline bool has_error() const {
        for (const auto& w : writes) {
            if (w.result.state == CIRResultState::Error) {
                return true;
            }
        }
        return false;
    }
};

enum class EvalMode {
    FullEval,
    TypeOnly,
};

struct AnalyzeParams {
    std::optional<EvalMode> block_eval_mode = std::nullopt;
};

// 块分析状态：pc 是当前指令位置，end 是扫描上界，mode 是求值模式
struct BlockFrame {
    CIRBlockRef blk;
    CIRInstructionRef pc;
    isize end;
    EvalMode mode;
    std::optional<CIRResultContext> ctx_override; // 包全局上下文切换（按需符号分析）
    bool mark_done;    // 跑完时给块补 void 标记；按需求值单条指令的帧为 false
    bool done = false; // 块执行结束（Break 置位）
};

// 求值实例 — 每个 interp 一个，随 interp 生灭
struct EvalInstance {
    static EvalInstance make(CIRPackageRef callee_pkg, isize var_count, xpAllocator allocator);

    static void free(EvalInstance *inst);

    CIRResultContext ctx;
    Array<Pointer> var_ptrs;
};

//
//
//

struct Interpreter {
    Interpreter(xpAllocator allocator, PackageRef pkg_ref, EvalInstance inst);
    ~Interpreter();

    Interpreter(const Interpreter&) = delete;

    void collect_lcir_globals();

    void run();                  // 顶层的唯一执行循环：处理帧栈直到空
    void run_until(isize depth); // 执行到帧栈回落到 depth

    bool analyze_instruction(
        std::optional<CIROperator> expected_op = std::nullopt, AnalyzeParams params = {}
    );
    void analyze_instruction_at(
        CIRInstructionRef at_ref, std::optional<EvalMode> mode = std::nullopt
    ); // 压单指令帧并当场跑完

    void analyze_block(
        CIRBlockRef blk, std::optional<EvalMode> force_eval_mode = std::nullopt
    ); // 压块帧并当场跑完
    void analyze_loop(CIRBlockRef blk);

    // 各内建 hook 的独立处理
    AnalyzeResult hook_typeof(const CIRHookInfo& info, CIRInstructionRef pc_ref);
    AnalyzeResult hook_sizeof(const CIRHookInfo& info, CIRInstructionRef pc_ref);
    AnalyzeResult hook_field_count(const CIRHookInfo& info, CIRInstructionRef pc_ref);
    AnalyzeResult hook_compile_error(const CIRHookInfo& info, CIRInstructionRef pc_ref);

    Value eval_GetOrInitStruct(CIRInstructionRef ref);

    void Set_ResultError(CIRInstructionRef ref);
    bool propagate_error(std::initializer_list<CIRInstructionRef> refs);
    bool propagate_error(Array<CIRInstructionRef>& refs);

    EvalMode curr_eval_mode() const;

    bool has_instance() const;

    std::optional<FuncCallKey> curr_cache_key() const;

    const CIRResultContext& result_context() const;

    EvalInstance *curr_instance(); // 当前调用帧；在根（没进调用）时 nullptr

    void apply_result(CIRInstructionRef target, const ResultDesc& result);

    // 批量落结果（含函数值可达性捕获），与 dispatch 应用 writes 的语义一致
    void apply_result(const AnalyzeResult& result);

    void capture_lcir_function(CIRInstResultRef fk); // 把被引用的函数值登记进 lcir 工作表

#define X(name)                                                                                    \
    AnalyzeResult analyze_##name(                                                                  \
        const CIR##name##Info& info, CIRInstructionRef pc_ref, const AnalyzeParams& params         \
    );
    CIR_OPERATORS
#undef X

    TypeRef determine_type_of(
        CIRInstructionRef determined_inst,
        std::optional<TypeRef> expected_type,
        CIRInstructionRef error_inst,
        Array<ResultWrite>& out_writes
    );

public:
    // 本 interp 只看得见这一个包：跨包一律另起一个 interp
    const PackageRef pkg_ref;
    const CIRPackageRef pkg;

    // 本 interp 的求值实例
    EvalInstance eval_instance;

    Array<BlockFrame> frames;
};

// 按需分析一个符号：解析声明 → 建 CIR → 压单指令帧跑完。true=可读结果，false=循环依赖
bool analyze_symbol_of_package(Interpreter& interp, SymbolInfoRef sym_ref);
