// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/api/prepared_statement.hpp"
#include "api_internal.hpp"

namespace nemo::api {

class PreparedStatementImpl {
public:
    Connection* connection{nullptr};
    std::string sql;
    std::vector<types::Value> params;
    std::shared_ptr<const ConnectionImpl::CompiledInsertPlan> insert_plan;
    bool insert_plan_unavailable{false};

    nemo::Result<api::Result> run(std::span<const types::Value> parameters) {
        if (!connection) return create_result(0, false);

        if (!parameters.empty() && !insert_plan_unavailable) {
            if (insert_plan &&
                insert_plan->valid &&
                insert_plan->table &&
                insert_plan->table->schema_version.load(std::memory_order_acquire) ==
                    insert_plan->table_schema_version &&
                (insert_plan->param_col_indices.size() == parameters.size() ||
                 (!insert_plan->has_col_list && parameters.size() == insert_plan->expected_arity))) {
                return execute_compiled_insert_plan(connection, *insert_plan, parameters);
            }

            // Lazily bind or refresh the cached CompiledInsertPlan on first use / schema change.
            insert_plan = compile_insert_plan_for_stmt(connection, sql, parameters.size());
            if (insert_plan) {
                return execute_compiled_insert_plan(connection, *insert_plan, parameters);
            }
            insert_plan_unavailable = true;
        }

        return connection->execute(sql, parameters);
    }
};

PreparedStatement::PreparedStatement(std::unique_ptr<PreparedStatementImpl> impl) 
    : m_impl(std::move(impl)) {}
    
PreparedStatement::~PreparedStatement() = default;
PreparedStatement::PreparedStatement(PreparedStatement&&) noexcept = default;
PreparedStatement& PreparedStatement::operator=(PreparedStatement&&) noexcept = default;

nemo::Result<void> PreparedStatement::bind(std::size_t index, const types::Value& value) {
    if (!m_impl) return Status::InvalidState;
    if (index == 0) return Status::InvalidArgument; // 1-based
    if (index > m_impl->params.size()) {
        m_impl->params.resize(index);
    }
    m_impl->params[index - 1] = value;
    return nemo::Result<void>::success();
}

nemo::Result<void> PreparedStatement::bind(std::string_view /*name*/, const types::Value& /*value*/) {
    return Status::Unsupported;
}

nemo::Result<api::Result> PreparedStatement::execute() {
    if (!m_impl || !m_impl->connection) {
        return create_result(0, false);
    }
    return m_impl->run(m_impl->params);
}

nemo::Result<api::Result> PreparedStatement::execute_with(std::span<const types::Value> parameters) {
    if (!m_impl || !m_impl->connection) {
        return create_result(0, false);
    }
    return m_impl->run(parameters);
}

PreparedStatement create_prepared_statement(std::string sql, Connection* connection) {
    auto impl = std::make_unique<PreparedStatementImpl>();
    impl->connection = connection;
    impl->sql = std::move(sql);
    return PreparedStatement(std::move(impl));
}

} // namespace nemo::api
