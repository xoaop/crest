#pragma once

#include "xoaop.h"
#include "tokenizer.hpp"
#include "array.hpp"

#include "ast.hpp"

#include "source_code.hpp"

Array<AstStmt *> parse(Array<Token> tokens, SourceCode *src_code);
