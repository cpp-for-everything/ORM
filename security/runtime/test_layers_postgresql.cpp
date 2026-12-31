// Live PostgreSQL verification of Layers 2 (RBAC + tenant isolation + OR non-bypass),
// 3 (AES-256-GCM + AAD swap + blind index), and 4 (tamper-evident ML-DSA-65/Ed448 audit log).
#include "ORM/ORM.hpp"
#include "ORM/db/connectors/PostgreSQLDB/postgresql_live.hpp"
#include "ORM/security/hardened_db.hpp"
#include "ORM/security/runtime_policy_db.hpp"
#include <cstdio>
#include <cstdlib>
#include <format>
#include <sstream>
#include <string>

namespace
{
    const char* env_or(const char* name, const char* fb)
    {
        const char* v = std::getenv(name);
        return v ? v : fb;
    }

    struct PgSecureUser
    {
        orm::property<int, "id", orm::sensitivity::public_>                        id;
        orm::property<std::string, "tenant_id", orm::sensitivity::internal>        tenant_id;
        orm::property<orm::encrypted<std::string>, "email", orm::sensitivity::pii> email;
        orm::property<orm::blind_index<std::string>, "email_ix", orm::sensitivity::internal> email_ix;
    };

    struct PgAdmin {};
} // namespace

namespace orm
{
    template <>
    struct table_name_trait<PgSecureUser>
    {
        static constexpr std::string_view value = "sec_l234_users";
    };
} // namespace orm

namespace orm::security
{
    template <>
    struct tenant_column<PgSecureUser>
    {
        static constexpr bool enabled = true;
        static constexpr auto member  = &PgSecureUser::tenant_id;
    };

    template <>
    struct principal_traits<PgAdmin>
    {
        static constexpr sensitivity max_clearance = sensitivity::secret;
        static constexpr std::string_view principal_name() noexcept { return "pg-admin"; }
    };

    template <>
    struct entity_policy<PgAdmin, PgSecureUser>
    {
        static constexpr op_perm allowed = op_perm::all;
    };
} // namespace orm::security

int main()
{
    try
    {
        const std::string conninfo = std::format(
            "host={} port={} user={} password={} dbname={}",
            env_or("ORM_POSTGRESQL_HOST", "127.0.0.1"),
            env_or("ORM_POSTGRESQL_PORT", "5432"),
            env_or("ORM_POSTGRESQL_USER", "postgres"),
            env_or("ORM_POSTGRESQL_PASSWORD", ""),
            env_or("ORM_POSTGRESQL_DATABASE", "postgres"));

        auto conn = orm::PostgreSQLLiveDB::connect(conninfo.c_str());
        PQclear(PQexec(conn.native(), "DROP TABLE IF EXISTS sec_l234_users"));
        PQclear(PQexec(conn.native(),
            "CREATE TABLE sec_l234_users ("
            "  id INTEGER PRIMARY KEY,"
            "  tenant_id TEXT NOT NULL,"
            "  email TEXT NOT NULL,"
            "  email_ix TEXT NOT NULL"
            ")"));

        orm::security::InMemoryKeyring kr;
        orm::security::key_bytes k{};
        k.fill(0x5A);
        kr.add_key("k1", k, true);
        auto kp = orm::security::generate_signing_keypair();
        auto sink = std::make_shared<orm::security::MemoryAuditSink>();
        auto logger = std::make_shared<orm::security::AuditLogger>(
            sink, kp.private_pem, orm::security::audit_signing_mode::per_entry, 64, kp.alg);

        orm::security::hardened_db<orm::PostgreSQLLiveDB, PgAdmin> db_a{conn, kr, logger, "postgresql", "tenant-a"};
        orm::security::hardened_db<orm::PostgreSQLLiveDB, PgAdmin> db_b{conn, kr, logger, "postgresql", "tenant-b"};

        constexpr auto q_ins = orm::insert(
            orm::field<&PgSecureUser::id>,
            orm::field<&PgSecureUser::email>,
            orm::field<&PgSecureUser::email_ix>);
        db_a.execute(q_ins, 1, std::string("pg-alice@a.test"), std::string("pg-alice@a.test"));
        db_b.execute(q_ins, 2, std::string("pg-bob@b.test"), std::string("pg-bob@b.test"));

        // Verify raw DB holds ciphertext only.
        PGresult* r = PQexec(conn.native(), "SELECT email FROM sec_l234_users WHERE id = 1");
        const std::string raw = PQgetvalue(r, 0, 0);
        PQclear(r);
        if (raw.substr(0, 6) != "v1:k1:" || raw.find("pg-alice") != std::string::npos)
            throw std::runtime_error("plaintext leaked into PostgreSQL column");

        // Verify OR-predicate cannot escape tenant scope.
        constexpr auto q_or = orm::select(orm::field<&PgSecureUser::id>, orm::field<&PgSecureUser::email>)
                                  .where((orm::field<&PgSecureUser::id> == orm::Placeholder<int>{}) ||
                                         (orm::field<&PgSecureUser::id> == orm::Placeholder<int>{}));
        const auto rows_a = db_a.execute(q_or, 1, 2).to_vector();
        if (rows_a.size() != 1 || std::get<1>(rows_a[0]).get() != "pg-alice@a.test")
            throw std::runtime_error("OR predicate escaped tenant scope or decryption failed");

        // Verify blind index lookup.
        constexpr auto q_ix = orm::select(orm::field<&PgSecureUser::id>)
                                  .where(orm::field<&PgSecureUser::email_ix> == orm::Placeholder<std::string>{});
        if (db_a.execute(q_ix, std::string("pg-alice@a.test")).to_vector().size() != 1)
            throw std::runtime_error("blind index lookup failed on PostgreSQL");
        if (!db_b.execute(q_ix, std::string("pg-alice@a.test")).to_vector().empty())
            throw std::runtime_error("cross-tenant blind index leak on PostgreSQL");

        // Verify audit ledger and zero PII leakage.
        const std::string jsonl = sink->to_jsonl();
        if (jsonl.find("pg-alice@a.test") != std::string::npos)
            throw std::runtime_error("PII leaked into PostgreSQL audit log");
        const auto anchor = logger->write_anchor();
        std::istringstream is(sink->to_jsonl());
        if (orm::security::verify_audit_log(is, kp.public_pem, anchor).status != orm::security::AuditVerifyStatus::ok)
            throw std::runtime_error("PostgreSQL audit verification failed");

        std::puts("[layers-live] postgresql: OK");
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
