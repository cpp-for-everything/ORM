#pragma once
// Layer 2: Zero-bypass compile-time policy-enforcing database handle.
//
// Wraps orm::db<DB> PRIVATELY (no public db() or connection() escape hatch).
// Enforces RBAC operation permissions, inline orm::property sensitivity gating,
// and automatic conjunctive tenant scoping at compile time.
#include "ORM/connector/db.hpp"
#include "ORM/db/migration/migration.hpp"
#include "ORM/security/access_control.hpp"
#include <string>
#include <utility>

namespace orm::security {

    template <typename DB, typename Principal, typename TenantId = std::string>
        requires is_connector<DB>
    class secure_db
    {
    public:
        using db_type        = DB;
        using principal_type = Principal;
        using tenant_id_type = TenantId;

        explicit secure_db(DB& conn, TenantId tenant_id = TenantId{})
            : db_(conn), tenant_id_(std::move(tenant_id)) {}

        secure_db(const secure_db&)            = delete;
        secure_db& operator=(const secure_db&) = delete;
        secure_db(secure_db&&)                 = default;
        secure_db& operator=(secure_db&&)      = default;

        [[nodiscard]] const TenantId& tenant_id() const noexcept { return tenant_id_; }
        [[nodiscard]] static constexpr std::string_view principal_name() noexcept
        {
            return principal_traits<Principal>::principal_name();
        }

        template <typename Query>
        auto operator<<(Query q)
        {
            check_access_policy<Principal, Query>();
            using Entity = detail::primary_entity_t<Query>;
            if constexpr (tenant_column<Entity>::enabled)
            {
                return execute_tenant_scoped(std::move(q));
            }
            else
            {
                return db_ << std::move(q);
            }
        }

        template <typename Query, typename... Params>
        auto execute(Query q, Params&&... params)
        {
            check_access_policy<Principal, Query>();
            using Entity = detail::primary_entity_t<Query>;
            if constexpr (tenant_column<Entity>::enabled)
            {
                return execute_tenant_scoped(std::move(q), std::forward<Params>(params)...);
            }
            else
            {
                return db_.execute(std::move(q), std::forward<Params>(params)...);
            }
        }

        template <typename Query>
            requires is_select_query<Query>
        auto find_one(Query q)
        {
            auto res = (*this) << std::move(q);
            using Row = typename decltype(res)::value_type;
            if (res.empty()) return optional_result<Row>{};
            return optional_result<Row>(*res.begin());
        }

        // Gated schema migration: requires op_perm::migrate on Entity.
        template <typename Entity>
        int migrate_entity(const entity_meta& meta,
                           destructive_ops drops = destructive_ops::refuse)
        {
            static_assert(
                has_op(entity_policy<Principal, Entity>::allowed, op_perm::migrate),
                "orm::security: principal lacks operation permission on entity (MIGRATE)");
            orm::migrate<DB> m{db_.connection()};
            return m.sync(std::span<const entity_meta>{&meta, 1}, drops);
        }

    private:
        orm::db<DB> db_;
        TenantId    tenant_id_;

        template <typename Query, typename... Params>
        auto execute_tenant_scoped(Query q, Params&&... params)
        {
            using Entity = detail::primary_entity_t<Query>;
            constexpr auto t_ptr = tenant_column<Entity>::member;
            if constexpr (is_insert_query<std::remove_cvref_t<Query>>)
            {
                auto extended_sig = orm::detail::tuple_cat(
                    q.signature(),
                    orm::detail::orm_tuple<mem_ptr<t_ptr>>{orm::field<t_ptr>});
                auto scoped = insert_query<decltype(extended_sig)>{std::move(extended_sig)};
                return db_.execute(std::move(scoped), std::forward<Params>(params)..., tenant_id_);
            }
            else
            {
                // Top-level conjunctive WHERE clause; connectors parenthesize compound
                // rules so OR predicates in caller WHERE cannot escape tenant scope.
                auto scoped = q.where(orm::field<t_ptr> == orm::Placeholder<TenantId>{});
                return db_.execute(std::move(scoped), std::forward<Params>(params)..., tenant_id_);
            }
        }
    };

} // namespace orm::security
