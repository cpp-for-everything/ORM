#include "ORM/ORM.hpp"
#include "ORM/db/connectors/SQLite/sqlite_db.hpp"
#include "ORM/security/crypto_db.hpp"
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace
{
    struct CryptoUser
    {
        orm::property<int, "id">                                 id;
        orm::property<orm::encrypted<std::string>, "email">      email;
        orm::property<orm::encrypted<std::string>, "note">       note;
        orm::property<orm::blind_index<std::string>, "email_ix"> email_ix;
    };
} // namespace

namespace orm
{
    template <>
    struct table_name_trait<CryptoUser>
    {
        static constexpr std::string_view value = "crypto_users";
    };
} // namespace orm

namespace
{
    orm::security::InMemoryKeyring make_keyring()
    {
        orm::security::InMemoryKeyring kr;
        orm::security::key_bytes k1{};
        k1.fill(0x11);
        kr.add_key("k1", k1, true);
        return kr;
    }

    orm::SQLiteDB open_seeded()
    {
        orm::SQLiteDB c = orm::SQLiteDB::open(":memory:");
        sqlite3_exec(c.handle,
            "CREATE TABLE crypto_users ("
            "  id INTEGER PRIMARY KEY,"
            "  email TEXT NOT NULL,"
            "  note TEXT NOT NULL,"
            "  email_ix TEXT NOT NULL"
            ");",
            nullptr, nullptr, nullptr);
        return c;
    }

    std::string raw_text(sqlite3* h, const char* sql)
    {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, sql, -1, &s, nullptr) != SQLITE_OK) return {};
        std::string out;
        if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_text(s, 0))
            out = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        sqlite3_finalize(s);
        return out;
    }
} // namespace

TEST(CryptoSQLite, StoresCiphertextOnlyAndDistinctNonces)
{
    auto kr = make_keyring();
    orm::SQLiteDB c = open_seeded();
    orm::security::crypto_db<orm::SQLiteDB> db{c, kr, "tenant-a"};

    constexpr auto q_ins = orm::insert(
        orm::field<&CryptoUser::id>,
        orm::field<&CryptoUser::email>,
        orm::field<&CryptoUser::note>,
        orm::field<&CryptoUser::email_ix>);
    db.execute(q_ins, 1, std::string("alice@secret.test"), std::string("top-secret-note"), std::string("alice@secret.test"));
    db.execute(q_ins, 2, std::string("alice@secret.test"), std::string("top-secret-note"), std::string("alice@secret.test"));

    const std::string raw1 = raw_text(c.handle, "SELECT email FROM crypto_users WHERE id = 1");
    const std::string raw2 = raw_text(c.handle, "SELECT email FROM crypto_users WHERE id = 2");
    EXPECT_EQ(raw1.substr(0, 6), "v1:k1:");
    EXPECT_EQ(raw2.substr(0, 6), "v1:k1:");
    EXPECT_EQ(raw1.find("alice@secret.test"), std::string::npos);
    EXPECT_NE(raw1, raw2); // fresh 96-bit CSPRNG nonce per encryption

    // Raw blind index is 64-char hex HMAC, never plaintext.
    const std::string bidx = raw_text(c.handle, "SELECT email_ix FROM crypto_users WHERE id = 1");
    EXPECT_EQ(bidx.size(), 64u);
    EXPECT_EQ(bidx.find("alice"), std::string::npos);
}

TEST(CryptoSQLite, BlindIndexLookupAndInListWork)
{
    auto kr = make_keyring();
    orm::SQLiteDB c = open_seeded();
    orm::security::crypto_db<orm::SQLiteDB> db{c, kr, "tenant-a"};

    constexpr auto q_ins = orm::insert(
        orm::field<&CryptoUser::id>,
        orm::field<&CryptoUser::email>,
        orm::field<&CryptoUser::note>,
        orm::field<&CryptoUser::email_ix>);
    db.execute(q_ins, 1, std::string("alice@secret.test"), std::string("n1"), std::string("alice@secret.test"));
    db.execute(q_ins, 2, std::string("bob@secret.test"), std::string("n2"), std::string("bob@secret.test"));

    constexpr auto q_eq = orm::select(orm::field<&CryptoUser::id>, orm::field<&CryptoUser::email>)
                              .where(orm::field<&CryptoUser::email_ix> == orm::Placeholder<std::string>{});
    const auto rows = db.execute(q_eq, std::string("bob@secret.test")).to_vector();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(std::get<0>(rows[0]), 2);
    EXPECT_TRUE(std::get<1>(rows[0]).is_decrypted());
    EXPECT_EQ(std::get<1>(rows[0]).get(), "bob@secret.test");

    constexpr auto q_in = orm::select(orm::field<&CryptoUser::id>)
                              .where(orm::in(orm::field<&CryptoUser::email_ix>, orm::PlaceholderList<std::string>{}));
    const auto in_rows = db.execute(q_in, std::vector<std::string>{"alice@secret.test", "missing@secret.test"}).to_vector();
    ASSERT_EQ(in_rows.size(), 1u);
    EXPECT_EQ(std::get<0>(in_rows[0]), 1);
}

TEST(CryptoSQLite, AadDetectsCrossColumnAndCrossTenantCiphertextSwap)
{
    auto kr = make_keyring();
    orm::SQLiteDB c = open_seeded();
    orm::security::crypto_db<orm::SQLiteDB> db_a{c, kr, "tenant-a"};
    orm::security::crypto_db<orm::SQLiteDB> db_b{c, kr, "tenant-b"};

    constexpr auto q_ins = orm::insert(
        orm::field<&CryptoUser::id>,
        orm::field<&CryptoUser::email>,
        orm::field<&CryptoUser::note>,
        orm::field<&CryptoUser::email_ix>);
    db_a.execute(q_ins, 1, std::string("alice@a.test"), std::string("note-a"), std::string("alice@a.test"));

    constexpr auto q_sel = orm::select(orm::field<&CryptoUser::email>)
                               .where(orm::field<&CryptoUser::id> == orm::Placeholder<int>{});
    // Cross-tenant decryption MUST fail closed due to tenant_id in AAD.
    EXPECT_THROW((void)db_b.execute(q_sel, 1), orm::security::crypto_error);

    // Cross-column ciphertext swap (copying note ciphertext into email column) MUST fail AAD check.
    sqlite3_exec(c.handle, "UPDATE crypto_users SET email = note WHERE id = 1;", nullptr, nullptr, nullptr);
    EXPECT_THROW((void)db_a.execute(q_sel, 1), orm::security::crypto_error);
}

TEST(CryptoSQLite, KeyRotationDecryptsOldAndEncryptsNew)
{
    auto kr = make_keyring();
    orm::SQLiteDB c = open_seeded();
    orm::security::crypto_db<orm::SQLiteDB> db{c, kr, "tenant-a"};

    constexpr auto q_ins = orm::insert(
        orm::field<&CryptoUser::id>,
        orm::field<&CryptoUser::email>,
        orm::field<&CryptoUser::note>,
        orm::field<&CryptoUser::email_ix>);
    db.execute(q_ins, 1, std::string("old@test"), std::string("n1"), std::string("old@test"));

    // Rotate active AEAD key to k2 while keeping k1 in keyring for decryption.
    orm::security::key_bytes k2{};
    k2.fill(0x22);
    kr.add_key("k2", k2, true);
    db.execute(q_ins, 2, std::string("new@test"), std::string("n2"), std::string("new@test"));

    EXPECT_EQ(raw_text(c.handle, "SELECT email FROM crypto_users WHERE id = 1").substr(0, 6), "v1:k1:");
    EXPECT_EQ(raw_text(c.handle, "SELECT email FROM crypto_users WHERE id = 2").substr(0, 6), "v1:k2:");

    constexpr auto q_sel = orm::select(orm::field<&CryptoUser::id>, orm::field<&CryptoUser::email>);
    const auto rows = (db << q_sel).to_vector();
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(std::get<1>(rows[0]).get(), "old@test");
    EXPECT_EQ(std::get<1>(rows[1]).get(), "new@test");
}
