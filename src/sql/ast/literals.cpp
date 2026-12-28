// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/sql/ast/literals.hpp"
#include "nemo/sql/ast/ast_visitor.hpp"

namespace nemo::sql::ast {

void LiteralExpression::accept(ASTVisitor& visitor) const {
    visitor.visit(*this);
}

} // namespace nemo::sql::ast
