#pragma once
// Unified 4-layer defense-in-depth facade:
//   Layer 4 (audited_db) -> Layer 2 (secure_db) -> Layer 3 (crypto_db) -> Layer 1 (orm::db)
#include "ORM/db/migration/migration.hpp"
#include "ORM/security/access_control.hpp"
#include "ORM/security/audit_log.hpp"
#include "ORM/security/crypto_db.hpp"
#include "ORM/security/crypto_primitives.hpp"
#include "ORM/security/encrypted_field.hpp"
#include <chrono>
#include <memory>
#include <string>
#include <utility>

namespace orm::security {

    template <typename DB, typename Principal, typename TenantId = std::string>
        requires is_connector<DB>
    class hardened_db
    {
    public:
        hardened_db(DB& conn,
                    const KeyProvider& keys,
                    std::shared_ptr<AuditLogger> logger,
                    std::string backend_name,
                    TenantId tenant_id = TenantId{})
            : raw_conn_(&conn),
              crypto_(conn, keys, tenant_id),
              logger_(std::move(logger)),
              backend_(std::move(backend_name)),
              tenant_id_(std::move(tenant_id)) {}

        hardened_db(const hardened_db&)            = delete;
        hardened_db& operator=(const hardened_db&) = delete;

        [[nodiscard]] const TenantId& tenant_id() const noexcept { return tenant_id_; }
        [[nodiscard]] static constexpr std::string_view principal_name() noexcept
        {
            return principal_traits<Principal>::principal_name();
        }

        template <typename Query>
        auto operator<<(Query q)
        {
            check_access_policy<Principal, Query>();
            check_crypto_predicates<Query>();
            return dispatch_audited(std::move(q));
        }

        template <typename Query, typename... Params>
        auto execute(Query q, Params&&... params)
        {
            check_access_policy<Principal, Query>();
            check_crypto_predicates<Query>();
            return dispatch_audited(std::move(q), std::forward<Params>(params)...);
        }

        template <typename Entity>
        int migrate_entity(const entity_meta& meta,
                           destructive_ops drops = destructive_ops::refuse)
        {
            static_assert(
                has_op(entity_policy<Principal, Entity>::allowed, op_perm::migrate),
                "orm::security: principal lacks operation permission on entity (MIGRATE)");
            const std::uint64_t seq = logger_->next_seq();
            AuditEntry e;
            e.backend = backend_;
            e.op = "MIGRATE";
            e.fingerprint = "MIGRATE:" + meta.table_name;
            e.principal = std::string(principal_traits<Principal>::principal_name());
            e.tenant = tenant_id_;
            e.param_digest = hash_params(seq, meta.table_name);
            const auto t0 = std::chrono::steady_clock::now();
            try
            {
                orm::migrate<DB> m{*raw_conn_};
                const int applied = m.sync(std::span<const entity_meta>{&meta, 1}, drops);
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.rows = applied;
                e.outcome = "OK";
                logger_->append(std::move(e));
                return applied;
            }
            catch (const migration_refused&)
            {
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "MIGRATION_REFUSED";
                logger_->append(std::move(e));
                throw;
            }
        }

    private:
        DB*                          raw_conn_;
        crypto_db<DB>                crypto_;
        std::shared_ptr<AuditLogger> logger_;
        std::string                  backend_;
        TenantId                     tenant_id_;

        template <typename Query, typename... Params>
        auto dispatch_audited(Query q, Params&&... params)
        {
            using Q = std::remove_cvref_t<Query>;
            using Entity = detail::primary_entity_t<Q>;
            const std::uint64_t seq = logger_->next_seq();
            AuditEntry e;
            e.backend = backend_;
            e.op = query_op_name<Q>();
            e.fingerprint = query_fingerprint<Q>();
            e.principal = std::string(principal_traits<Principal>::principal_name());
            e.tenant = tenant_id_;
            e.param_digest = hash_params(seq, params...);
            const auto t0 = std::chrono::steady_clock::now();
            try
            {
                auto run_inner = [&]() {
                    if constexpr (tenant_column<Entity>::enabled)
                    {
                        constexpr auto t_ptr = tenant_column<Entity>::member;
                        if constexpr (is_insert_query<Q>)
                        {
                            auto ext = orm::detail::tuple_cat(
                                q.signature(),
                                orm::detail::orm_tuple<mem_ptr<t_ptr>>{orm::field<t_ptr>});
                            auto scoped = insert_query<decltype(ext)>{std::move(ext)};
                            return crypto_.execute(std::move(scoped),
                                                   std::forward<Params>(params)..., tenant_id_);
                        }
                        else
                        {
                            auto scoped = q.where(orm::field<t_ptr> == orm::Placeholder<TenantId>{});
                            return crypto_.execute(std::move(scoped),
                                                   std::forward<Params>(params)..., tenant_id_);
                        }
                    }
                    else
                    {
                        if constexpr (sizeof...(Params) == 0)
                            return crypto_ << std::move(q);
                        else
                            return crypto_.execute(std::move(q), std::forward<Params>(params)...);
                    }
                };
                auto res = run_inner();
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "OK";
                if constexpr (requires { res.size(); })
                    e.rows = static_cast<std::int64_t>(res.size());
                logger_->append(std::move(e));
                return res;
            }
            catch (const crypto_error&)
            {
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "CRYPTO_ERROR";
                logger_->append(std::move(e));
                throw;
            }
            catch (...)
            {
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "ERROR";
                logger_->append(std::move(e));
                throw;
            }
        }
    };

} // namespace orm::security
