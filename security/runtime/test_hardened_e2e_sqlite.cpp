#include "ORM/ORM.hpp"
#include "ORM/db/connectors/SQLite/sqlite_db.hpp"
#include "ORM/security/hardened_db.hpp"
#include <gtest/gtest.h>
#include <sstream>
#include <string>

namespace
{
    struct HardenedUser
    {
        orm::property<int, "id", orm::sensitivity::public_>                        id;
        orm::property<std::string, "tenant_id", orm::sensitivity::internal>        tenant_id;
        orm::property<orm::encrypted<std::string>, "email", orm::sensitivity::pii> email;
        orm::property<orm::blind_index<std::string>, "email_ix", orm::sensitivity::internal> email_ix;
    };

    struct TenantAdmin {};
} // namespace

namespace orm
{
    template <>
    struct table_name_trait<HardenedUser>
    {
        static constexpr std::string_view value = "hardened_users";
    };
} // namespace orm

namespace orm::security
{
    template <>
    struct tenant_column<HardenedUser>
    {
        static constexpr bool enabled = true;
        static constexpr auto member  = &HardenedUser::tenant_id;
    };

    template <>
    struct principal_traits<TenantAdmin>
    {
        static constexpr sensitivity max_clearance = sensitivity::secret;
        static constexpr std::string_view principal_name() noexcept { return "tenant-admin"; }
    };

    template <>
    struct entity_policy<TenantAdmin, HardenedUser>
    {
        static constexpr op_perm allowed = op_perm::all;
    };
} // namespace orm::security

TEST(HardenedE2ESQLite, AllFourLayersComposeCleanly)
{
    orm::SQLiteDB c = orm::SQLiteDB::open(":memory:");
    sqlite3_exec(c.handle,
        "CREATE TABLE hardened_users ("
        "  id INTEGER PRIMARY KEY,"
        "  tenant_id TEXT NOT NULL,"
        "  email TEXT NOT NULL,"
        "  email_ix TEXT NOT NULL"
        ");",
        nullptr, nullptr, nullptr);

    orm::security::InMemoryKeyring kr;
    orm::security::key_bytes k{};
    k.fill(0x7A);
    kr.add_key("k1", k, true);

    auto kp = orm::security::generate_signing_keypair();
    auto sink = std::make_shared<orm::security::MemoryAuditSink>();
    auto logger = std::make_shared<orm::security::AuditLogger>(
        sink, kp.private_pem, orm::security::audit_signing_mode::per_entry, 64, kp.alg);

    orm::security::hardened_db<orm::SQLiteDB, TenantAdmin> db_a{c, kr, logger, "sqlite", "tenant-a"};
    orm::security::hardened_db<orm::SQLiteDB, TenantAdmin> db_b{c, kr, logger, "sqlite", "tenant-b"};

    // Layer 1 (typed placeholders) + Layer 2 (auto tenant stamp) + Layer 3 (AEAD + HMAC) + Layer 4 (audit).
    constexpr auto q_ins = orm::insert(
        orm::field<&HardenedUser::id>,
        orm::field<&HardenedUser::email>,
        orm::field<&HardenedUser::email_ix>);
    db_a.execute(q_ins, 1, std::string("secret-alice@a.test"), std::string("secret-alice@a.test"));

    // Tenant A finds row via blind index and receives decrypted email.
    constexpr auto q_sel = orm::select(orm::field<&HardenedUser::id>, orm::field<&HardenedUser::email>)
                               .where(orm::field<&HardenedUser::email_ix> == orm::Placeholder<std::string>{});
    const auto rows_a = db_a.execute(q_sel, std::string("secret-alice@a.test")).to_vector();
    ASSERT_EQ(rows_a.size(), 1u);
    EXPECT_EQ(std::get<1>(rows_a[0]).get(), "secret-alice@a.test");

    // Tenant B querying the same email sees 0 rows (tenant-scoped blind index + tenant filter).
    EXPECT_TRUE(db_b.execute(q_sel, std::string("secret-alice@a.test")).to_vector().empty());

    // Audit log contains zero plaintext PII and verifies cleanly against default anchor (ML-DSA-65 or Ed448).
    const std::string jsonl = sink->to_jsonl();
    EXPECT_EQ(jsonl.find("secret-alice@a.test"), std::string::npos);
    const auto anchor = logger->write_anchor();
    std::istringstream is(sink->to_jsonl());
    const auto vr = orm::security::verify_audit_log(is, kp.public_pem, anchor);
    EXPECT_EQ(vr.status, orm::security::AuditVerifyStatus::ok);
    EXPECT_EQ(vr.entries_verified, 3u);
}
