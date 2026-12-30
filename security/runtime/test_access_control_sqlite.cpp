#include "ORM/ORM.hpp"
#include "ORM/db/connectors/SQLite/sqlite_db.hpp"
#include "ORM/security/runtime_policy_db.hpp"
#include "ORM/security/secure_db.hpp"
#include <gtest/gtest.h>
#include <string>

namespace
{
    struct TenantAccount
    {
        orm::property<int, "id", orm::sensitivity::public_>                 id;
        orm::property<std::string, "tenant_id", orm::sensitivity::internal> tenant_id;
        orm::property<std::string, "display", orm::sensitivity::public_>    display;
        orm::property<std::string, "email", orm::sensitivity::pii>          email;
        orm::property<std::string, "tax_id", orm::sensitivity::secret>      tax_id;
    };

    struct ViewerRole {};
    struct AdminRole {};
} // namespace

namespace orm
{
    template <>
    struct table_name_trait<TenantAccount>
    {
        static constexpr std::string_view value = "tenant_accounts";
    };
} // namespace orm

namespace orm::security
{
    template <>
    struct tenant_column<TenantAccount>
    {
        static constexpr bool enabled = true;
        static constexpr auto member  = &TenantAccount::tenant_id;
    };

    template <>
    struct principal_traits<ViewerRole>
    {
        static constexpr sensitivity max_clearance = sensitivity::internal;
        static constexpr std::string_view principal_name() noexcept { return "viewer"; }
    };
    template <>
    struct entity_policy<ViewerRole, TenantAccount>
    {
        static constexpr op_perm allowed = op_perm::select;
    };

    template <>
    struct principal_traits<AdminRole>
    {
        static constexpr sensitivity max_clearance = sensitivity::secret;
        static constexpr std::string_view principal_name() noexcept { return "admin"; }
    };
    template <>
    struct entity_policy<AdminRole, TenantAccount>
    {
        static constexpr op_perm allowed = op_perm::all;
    };
} // namespace orm::security

namespace
{
    orm::SQLiteDB seeded_db()
    {
        orm::SQLiteDB c = orm::SQLiteDB::open(":memory:");
        sqlite3_exec(c.handle,
            "CREATE TABLE tenant_accounts ("
            "  id INTEGER PRIMARY KEY,"
            "  tenant_id TEXT NOT NULL,"
            "  display TEXT NOT NULL,"
            "  email TEXT NOT NULL,"
            "  tax_id TEXT NOT NULL"
            ");"
            "INSERT INTO tenant_accounts VALUES (1, 'tenant-a', 'Alice', 'alice@a.test', 'TAX-A1');"
            "INSERT INTO tenant_accounts VALUES (2, 'tenant-a', 'Alan',  'alan@a.test',  'TAX-A2');"
            "INSERT INTO tenant_accounts VALUES (3, 'tenant-b', 'Bob',   'bob@b.test',   'TAX-B1');",
            nullptr, nullptr, nullptr);
        return c;
    }
} // namespace

TEST(AccessControlSQLite, CompileTimeTenantIsolationBlocksIdor)
{
    orm::SQLiteDB c = seeded_db();
    orm::security::secure_db<orm::SQLiteDB, ViewerRole> tenant_a{c, "tenant-a"};

    // Selecting all rows sees only tenant-a.
    constexpr auto q_all = orm::select(orm::field<&TenantAccount::id>, orm::field<&TenantAccount::display>);
    const auto all_rows = (tenant_a << q_all).to_vector();
    ASSERT_EQ(all_rows.size(), 2u);

    // Supplying tenant-b's primary key ID (3) returns 0 rows (IDOR blocked).
    constexpr auto q_by_id = orm::select(orm::field<&TenantAccount::id>, orm::field<&TenantAccount::display>)
                                 .where(orm::field<&TenantAccount::id> == orm::Placeholder<int>{});
    EXPECT_TRUE(tenant_a.execute(q_by_id, 3).to_vector().empty());
    EXPECT_EQ(tenant_a.execute(q_by_id, 1).to_vector().size(), 1u);
}

TEST(AccessControlSQLite, OrPredicateCannotEscapeTenantScope)
{
    orm::SQLiteDB c = seeded_db();
    orm::security::secure_db<orm::SQLiteDB, AdminRole> tenant_a{c, "tenant-a"};

    // Caller writes an OR predicate matching tenant-b row id=3 as well as tenant-a id=1.
    // Connectors MUST parenthesize the caller rule so tenant_id = 'tenant-a' stays conjunctive.
    constexpr auto q_or = orm::select(orm::field<&TenantAccount::id>, orm::field<&TenantAccount::display>)
                              .where((orm::field<&TenantAccount::id> == orm::Placeholder<int>{}) ||
                                     (orm::field<&TenantAccount::id> == orm::Placeholder<int>{}));
    const auto rows = tenant_a.execute(q_or, 1, 3).to_vector();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(std::get<0>(rows[0]), 1);
}

TEST(AccessControlSQLite, InsertAutoStampsTenantIdAndDeleteIsScoped)
{
    orm::SQLiteDB c = seeded_db();
    orm::security::secure_db<orm::SQLiteDB, AdminRole> tenant_a{c, "tenant-a"};
    orm::security::secure_db<orm::SQLiteDB, AdminRole> tenant_b{c, "tenant-b"};

    constexpr auto q_ins = orm::insert(
        orm::field<&TenantAccount::id>,
        orm::field<&TenantAccount::display>,
        orm::field<&TenantAccount::email>,
        orm::field<&TenantAccount::tax_id>);
    tenant_a.execute(q_ins, 10, std::string("Ada"), std::string("ada@a.test"), std::string("TAX-A10"));

    constexpr auto q_by_id = orm::select(orm::field<&TenantAccount::id>)
                                 .where(orm::field<&TenantAccount::id> == orm::Placeholder<int>{});
    EXPECT_EQ(tenant_a.execute(q_by_id, 10).to_vector().size(), 1u);
    EXPECT_TRUE(tenant_b.execute(q_by_id, 10).to_vector().empty());

    // Tenant A attempting to delete Tenant B's row (id=3) leaves it intact.
    constexpr auto q_del = orm::deleteq<TenantAccount>()
                               .where(orm::field<&TenantAccount::id> == orm::Placeholder<int>{});
    tenant_a.execute(q_del, 3);
    EXPECT_EQ(tenant_b.execute(q_by_id, 3).to_vector().size(), 1u);
}

TEST(AccessControlSQLite, RuntimePolicyEnforcesEquivalence)
{
    orm::SQLiteDB c = seeded_db();
    orm::security::RuntimePrincipal viewer{
        "viewer-rt", orm::sensitivity::internal, "tenant-a",
        {{"tenant_accounts", orm::security::op_perm::select}}};
    orm::security::runtime_policy_db<orm::SQLiteDB> rt{c, viewer};

    // Allowed public query is tenant-scoped.
    constexpr auto q_ok = orm::select(orm::field<&TenantAccount::id>, orm::field<&TenantAccount::display>);
    EXPECT_EQ((rt << q_ok).to_vector().size(), 2u);

    // PII projection throws access_denied.
    constexpr auto q_pii = orm::select(orm::field<&TenantAccount::id>, orm::field<&TenantAccount::email>);
    EXPECT_THROW((void)(rt << q_pii), orm::security::access_denied);

    // Unauthorized DELETE throws access_denied.
    constexpr auto q_del = orm::deleteq<TenantAccount>()
                               .where(orm::field<&TenantAccount::id> == orm::Placeholder<int>{});
    EXPECT_THROW(rt.execute(q_del, 1), orm::security::access_denied);

    // Manual tenant reference throws access_denied.
    constexpr auto q_tenant = orm::select(orm::field<&TenantAccount::id>)
                                  .where(orm::field<&TenantAccount::tenant_id> == orm::Placeholder<std::string>{});
    EXPECT_THROW(rt.execute(q_tenant, std::string("tenant-b")), orm::security::access_denied);
}
