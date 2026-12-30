#pragma once
// Layer 4: Audited database wrapper recording canonical query fingerprints,
// zero-PII parameter digests, outcomes, denials, and DDL actions.
#include "ORM/db/migration/migration.hpp"
#include "ORM/security/audit_log.hpp"
#include "ORM/security/crypto_primitives.hpp"
#include "ORM/security/runtime_policy_db.hpp"
#include <chrono>
#include <exception>
#include <string>
#include <utility>

namespace orm::security {

    template <typename InnerDB>
    class audited_db
    {
    public:
        audited_db(InnerDB& inner,
                   std::shared_ptr<AuditLogger> logger,
                   std::string backend_name = "unknown",
                   std::string principal_label = "anonymous",
                   std::string tenant_label = {})
            : inner_(&inner),
              logger_(std::move(logger)),
              backend_(std::move(backend_name)),
              principal_(std::move(principal_label)),
              tenant_(std::move(tenant_label)) {}

        template <typename Query>
        auto operator<<(Query q)
        {
            const std::uint64_t seq = logger_->next_seq();
            AuditEntry e;
            e.backend = backend_;
            e.op = query_op_name<Query>();
            e.fingerprint = query_fingerprint<Query>();
            e.principal = principal_;
            e.tenant = tenant_;
            e.param_digest = hash_params(seq);
            const auto t0 = std::chrono::steady_clock::now();
            try
            {
                auto res = (*inner_) << std::move(q);
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "OK";
                if constexpr (requires { res.size(); })
                    e.rows = static_cast<std::int64_t>(res.size());
                logger_->append(std::move(e));
                return res;
            }
            catch (const access_denied&)
            {
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "ACCESS_DENIED";
                logger_->append(std::move(e));
                throw;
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

        template <typename Query, typename... Params>
        auto execute(Query q, Params&&... params)
        {
            const std::uint64_t seq = logger_->next_seq();
            AuditEntry e;
            e.backend = backend_;
            e.op = query_op_name<Query>();
            e.fingerprint = query_fingerprint<Query>();
            e.principal = principal_;
            e.tenant = tenant_;
            e.param_digest = hash_params(seq, params...);
            const auto t0 = std::chrono::steady_clock::now();
            try
            {
                auto res = inner_->execute(std::move(q), std::forward<Params>(params)...);
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "OK";
                if constexpr (requires { res.size(); })
                    e.rows = static_cast<std::int64_t>(res.size());
                logger_->append(std::move(e));
                return res;
            }
            catch (const access_denied&)
            {
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "ACCESS_DENIED";
                logger_->append(std::move(e));
                throw;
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

        // Audited DDL migration helper.
        template <typename Entity>
        int migrate_entity(const entity_meta& meta,
                           destructive_ops drops = destructive_ops::refuse)
        {
            const std::uint64_t seq = logger_->next_seq();
            AuditEntry e;
            e.backend = backend_;
            e.op = "MIGRATE";
            e.fingerprint = "MIGRATE:" + meta.table_name;
            e.principal = principal_;
            e.tenant = tenant_;
            e.param_digest = hash_params(seq, meta.table_name);
            const auto t0 = std::chrono::steady_clock::now();
            try
            {
                const int applied = inner_->template migrate_entity<Entity>(meta, drops);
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
            catch (...)
            {
                e.duration_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                e.outcome = "ERROR";
                logger_->append(std::move(e));
                throw;
            }
        }

    private:
        InnerDB*                     inner_;
        std::shared_ptr<AuditLogger> logger_;
        std::string                  backend_;
        std::string                  principal_;
        std::string                  tenant_;
    };

} // namespace orm::security
