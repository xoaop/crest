#include "symbol.hpp"

#include "scope.hpp"

#include "ast.hpp"

#include "cir_builder.hpp"

#include <cstring>

#include "error_msg.hpp"

//
// SymbolInfo, etc.
//

SymbolInfo::SymbolInfo() {
    inst_key = CIRInstResultRef::INVALID_REF;
}

SymbolInfo::SymbolInfo(const SymbolInfo& other) {
    memcpy(static_cast<void *>(this), static_cast<const void *>(&other), sizeof(SymbolInfo));
}

SymbolInfo& SymbolInfo::operator=(const SymbolInfo& other) {
    if (this == &other)
        return *this;
    memcpy(static_cast<void *>(this), static_cast<const void *>(&other), sizeof(SymbolInfo));
    return *this;
}

CIRInstResult SymbolInfo::result(CIRResultInstanceRef instance) const {
    if (has_val()) {
        if (const CIRInstResult *res =
                inst_key.inst_ref.pkg->find_result(inst_key.inst_ref, instance)) {
            return *res;
        }
    }

    return CIRInstResult{};
}

CIRInstResultRef SymbolInfo::val_as_inst_key() const {
    ASSERT(has_val());
    return inst_key;
}

void SymbolInfo::val(CIRInstResultRef new_key) {
    inst_key = new_key;
}

bool SymbolInfo::is_var_decl() {
    if (ast == nullptr)
        return false;

    return ast->type == AstType_VariableDecl || ast->type == AstType_ParamDecl;
}

bool SymbolInfo::is_const_decl() {
    if (ast == nullptr)
        return false;

    return ast->type == AstType_ConstDecl;
}

bool SymbolInfo::is_const_decl_and_func() {
    if (ast == nullptr)
        return false;

    return ast->type == AstType_ConstDecl && ast->ConstDecl.value_ast != nullptr
        && ast->ConstDecl.value_ast->type == AstType_FunctionDeclValue;
}

bool SymbolInfo::is_import_decl() {
    if (ast == nullptr) {
        return false;
    }

    return ast->type == AstType_Import && ast->Import.name != GLOBAL_STRING_NONE;
}

bool SymbolInfo::is_built_in() {
    if (ast == nullptr)
        return false;

    return ast->type == AstType_ConstDecl && ast->ConstDecl.is_builtin;
}

bool SymbolInfo::has_val() const {
    return inst_key != CIRInstResultRef::INVALID_REF;
}

SymbolInfo make_symbol(GlobalStringIndex name, AstFile *file, Ast *ast) {
    SymbolInfo info{};
    info.name = name;
    info.file = file;
    info.ast = ast;
    info.state = SymbolState::Unsolved;
    return info;
}

//
// Symbol Table
//

SymbolTable make_symbol_table(xpAllocator allocator) {
    ASSERT(allocator.proc != xp_heap_allocator().proc); // TODO: 加个重载，而不是比proc

    SymbolTable table = {};
    table.symbols = xp_hash_map_make<GlobalStringIndex, SymbolInfoRef>(allocator);

    return table;
}

void add_symbol(SymbolTable *table, GlobalStringIndex name, SymbolInfoRef info) {
    xp_hash_map_insert(&table->symbols, name, info);
}

SymbolInfoRef *find_symbol(SymbolTable *table, GlobalStringIndex name) {
    return xp_hash_map_get(table->symbols, name);
}
