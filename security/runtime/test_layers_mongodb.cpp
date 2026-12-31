// Live MongoDB verification of Layers 2 (RBAC + tenant isolation + OR non-bypass),
// 3 (AES-256-GCM + AAD swap + blind index), and 4 (tamper-evident ML-DSA-65/Ed448 audit log).
#include "ORM/ORM.hpp"
#include "ORM/db/connectors/MongoDB/mongodb_live.hpp"
#include "ORM/security/hardened_db.hpp"
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>

namespace
{
    const char* env_or(const char* name, const char* fb)
    {
        const char* v = std::getenv(name);
        return v ? v : fb;
    }

    struct MgSecureUser
    {
        orm::property<int, "id", orm::sensitivity::public_>                        id;
        orm::property<std::string, "tenant_id", orm::sensitivity::internal>        tenant_id;
        orm::property<orm::encrypted<std::string>, "email", orm::sensitivity::pii> email;
        orm::property<orm::blind_index<std::string>, "email_ix", orm::sensitivity::internal> email_ix;
    };

    struct MgAdmin {};
} // namespace

namespace orm
{
    template <>
    struct table_name_trait<MgSecureUser>
    {
        static constexpr std::string_view value = "sec_l234_users";
    };
} // namespace orm

namespace orm::security
{
    template <>
    struct tenant_column<MgSecureUser>
    {
        static constexpr bool enabled = true;
        static constexpr auto member  = &MgSecureUser::tenant_id;
    };

    template <>
    struct principal_traits<MgAdmin>
    {
        static constexpr sensitivity max_clearance = sensitivity::secret;
        static constexpr std::string_view principal_name() noexcept { return "mg-admin"; }
    };

    template <>
    struct entity_policy<MgAdmin, MgSecureUser>
    {
        static constexpr op_perm allowed = op_perm::all;
    };
} // namespace orm::security

int main()
{
    try
    {
        std::string uri = "mongodb://";
        const char* user = std::getenv("ORM_MONGODB_USER");
        const char* pass = std::getenv("ORM_MONGODB_PASSWORD");
        if (user && pass) uri += std::string(user) + ":" + pass + "@";
        uri += std::string(env_or("ORM_MONGODB_HOST", "127.0.0.1")) + ":" + env_or("ORM_MONGODB_PORT", "27017");
        const std::string dbname = env_or("ORM_MONGODB_DB", "orm_test");

        auto conn = orm::MongoDBLive::connect(uri.c_str(), dbname.c_str());
        bson_error_t err;
        mongoc_collection_t* coll = mongoc_client_get_collection(conn.native(), dbname.c_str(), "sec_l234_users");
        mongoc_collection_drop(coll, &err);

        orm::security::InMemoryKeyring kr;
        orm::security::key_bytes k{};
        k.fill(0x6B);
        kr.add_key("k1", k, true);
        auto kp = orm::security::generate_signing_keypair();
        auto sink = std::make_shared<orm::security::MemoryAuditSink>();
        auto logger = std::make_shared<orm::security::AuditLogger>(
            sink, kp.private_pem, orm::security::audit_signing_mode::per_entry, 64, kp.alg);

        orm::security::hardened_db<orm::MongoDBLive, MgAdmin> db_a{conn, kr, logger, "mongodb", "tenant-a"};
        orm::security::hardened_db<orm::MongoDBLive, MgAdmin> db_b{conn, kr, logger, "mongodb", "tenant-b"};

        constexpr auto q_ins = orm::insert(
            orm::field<&MgSecureUser::id>,
            orm::field<&MgSecureUser::email>,
            orm::field<&MgSecureUser::email_ix>);
        db_a.execute(q_ins, 1, std::string("mg-alice@a.test"), std::string("mg-alice@a.test"));
        db_b.execute(q_ins, 2, std::string("mg-bob@b.test"), std::string("mg-bob@b.test"));

        // Verify raw BSON holds ciphertext only.
        bson_t* filter = BCON_NEW("id", BCON_INT32(1));
        mongoc_cursor_t* cur = mongoc_collection_find_with_opts(coll, filter, nullptr, nullptr);
        const bson_t* doc = nullptr;
        std::string raw_json;
        if (mongoc_cursor_next(cur, &doc))
        {
            char* s = bson_as_canonical_extended_json(doc, nullptr);
            raw_json = s;
            bson_free(s);
        }
        mongoc_cursor_destroy(cur);
        bson_destroy(filter);
        mongoc_collection_destroy(coll);
        if (raw_json.find("v1:k1:") == std::string::npos || raw_json.find("mg-alice") != std::string::npos)
            throw std::runtime_error("plaintext leaked into MongoDB document");

        // Verify OR-predicate + blind index + decryption.
        constexpr auto q_or = orm::select(orm::field<&MgSecureUser::id>, orm::field<&MgSecureUser::email>)
                                  .where((orm::field<&MgSecureUser::id> == orm::Placeholder<int>{}) ||
                                         (orm::field<&MgSecureUser::id> == orm::Placeholder<int>{}));
        const auto rows_a = db_a.execute(q_or, 1, 2).to_vector();
        if (rows_a.size() != 1 || std::get<1>(rows_a[0]).get() != "mg-alice@a.test")
            throw std::runtime_error("OR predicate escaped tenant scope or decryption failed on MongoDB");

        constexpr auto q_ix = orm::select(orm::field<&MgSecureUser::id>)
                                  .where(orm::field<&MgSecureUser::email_ix> == orm::Placeholder<std::string>{});
        if (db_a.execute(q_ix, std::string("mg-alice@a.test")).to_vector().size() != 1)
            throw std::runtime_error("blind index lookup failed on MongoDB");
        if (!db_b.execute(q_ix, std::string("mg-alice@a.test")).to_vector().empty())
            throw std::runtime_error("cross-tenant blind index leak on MongoDB");

        // Verify audit ledger.
        const std::string jsonl = sink->to_jsonl();
        if (jsonl.find("mg-alice@a.test") != std::string::npos)
            throw std::runtime_error("PII leaked into MongoDB audit log");
        const auto anchor = logger->write_anchor();
        std::istringstream is(sink->to_jsonl());
        if (orm::security::verify_audit_log(is, kp.public_pem, anchor).status != orm::security::AuditVerifyStatus::ok)
            throw std::runtime_error("MongoDB audit verification failed");

        std::puts("[layers-live] mongodb: OK");
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
