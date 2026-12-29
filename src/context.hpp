#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "error_msg.hpp"
#include "target.hpp"
#include "link.hpp"
#include "coroutine.hpp"

#include "cir_result_instance_ref.hpp"
#include "cir_inst_result_ref.hpp"
#include "cir_package_ref.hpp"
#include "symbol_info_ref.hpp"

#include "cir_builder.hpp"
#include "scope.hpp"
#include "slot_map.hpp"

#include "value_array.hpp"

#include "global_string.hpp"

#include "lcir.hpp"

struct ThreadPool;
struct AstFile;

struct Context {
    std::filesystem::path compiler_path;
    std::filesystem::path current_working_directory;
    std::filesystem::path output_path;
    bool cir_dump = false;
    bool scope_dump = false;
    bool ast_dump = false;
    std::string target_triple; // 选项解析阶段定好：-target 生成，未指定则用宿主 triple
    TargetInfo target;
    const char *target_cpu = nullptr;      // -cpu 显式指定；null → generic
    const char *target_features = nullptr; // -features 显式指定；null → 用 cpu 自带特性
    LinkSubsystem link_subsystem = LinkSubsystem::Console;
    LinkCrt link_crt = LinkCrt::Static;
    std::vector<std::string> linker_args; // -linker，原样透传给链接器，可重复

    xpString main_src_dir_path;

    // import 搜索路径 — 按优先级排列
    Array<xpString> package_search_paths;

    // 全局公共声明空间
    ScopeRef global_scope;

    // 本次编译纳入的所有源文件
    Array<AstFile *> ast_files;

    // import 命名空间 struct 类型（同一文件唯一）
    xpHashMap<AstFile *, TypeRef> import_struct_types;

    ErrorReporter reporter;

    isize total_source_lines = 0;

    Array<Scope> all_scopes;

    // 所有声明的 SymbolInfo，身份独立于 scope 绑定
    SlotMap<SymbolInfo> all_symbols;

    CIRPackage cir_package;
    lcir::Module lcir_module;

    // 编译期产出的 Value 槽（字面量字节、变量槽）：permanent，不回收
    ValueArray static_values;

    GlobalStringArray global_strings;
    KnownGlobalStrings known_global_strings;

    CoroutineManager coroutine_manager;
    ThreadPool *thread_pool;
};

const CIRInstruction& inst(CIRInstructionRef ref);

Context *context();

GlobalStringIndex get_or_insert_global_string(const char *str);
GlobalStringIndex get_or_insert_global_string(const char *str, size_t count);
GlobalStringIndex get_or_insert_global_string(const xpString& str);
