// Comparative study: compile-time literal rejection (active ORM policy) vs.
// opt-in NTTP constant literal binding (`orm::study::lit`).
//
// Executes on SQLite in-memory and writes security/evidence/literal_binding_study.txt.
#include "ORM/ORM.hpp"
#include "ORM/db/connectors/SQLite/sqlite_db.hpp"
#include "literal_binding_proto.hpp"
#include <cstdio>
#include <fstream>
#include <string>

struct Item
{
    orm::property<int, "id">           id;
    orm::property<std::string, "name"> name;
};

namespace orm
{
    template <>
    struct table_name_trait<Item>
    {
        static constexpr std::string_view value = "items";
    };
} // namespace orm

namespace
{
    // Safe bound execution for the study prototype: binds the NTTP constant via
    // sqlite3_bind_text rather than splicing it into SQL text.
    template <auto V>
    long run_bound_const_lit(sqlite3* db)
    {
        constexpr std::string_view val = orm::study::lit<V>().get();
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "SELECT id, name FROM items WHERE name = ?";
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
        sqlite3_bind_text(stmt, 1, val.data(), static_cast<int>(val.size()), SQLITE_STATIC);
        long rows = 0;
        while (sqlite3_step(stmt) == SQLITE_ROW) ++rows;
        sqlite3_finalize(stmt);
        return rows;
    }
} // namespace

int main(int argc, char** argv)
{
    const char* out_path = argc >= 2 ? argv[1] : "literal_binding_study.txt";
    orm::SQLiteDB c = orm::SQLiteDB::open(":memory:");
    sqlite3_exec(c.handle,
        "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT);"
        "INSERT INTO items VALUES (1,'apple'),(2,'banana'),(3,'cherry');",
        nullptr, nullptr, nullptr);
    orm::db<orm::SQLiteDB> db{c};

    // Active policy: explicit typed placeholder.
    constexpr auto q_ph = orm::select(orm::field<&Item::id>, orm::field<&Item::name>)
                              .where(orm::field<&Item::name> == orm::Placeholder<std::string>{});
    const long rows_ph = static_cast<long>(db.execute(q_ph, std::string("banana")).to_vector().size());

    // Prototype NTTP binding: benign value + SQLi payload stored as compile-time constant.
    const long rows_lit_benign = run_bound_const_lit<orm::study::FixedText{"banana"}>(c.handle);
    const long rows_lit_sqli   = run_bound_const_lit<orm::study::FixedText{"' OR '1'='1--"}>(c.handle);

    std::ofstream out(out_path, std::ios::binary);
    out << "study: compile_time_literal_rejection_vs_nttp_binding\n"
        << "server: SQLite " << sqlite3_libversion() << "\n"
        << "placeholder_benign_rows: " << rows_ph << "\n"
        << "nttp_const_lit_benign_rows: " << rows_lit_benign << "\n"
        << "nttp_const_lit_sqli_rows: " << rows_lit_sqli << "\n"
        << "active_policy_rejects_raw_literal: yes (compile_fail 07-13)\n"
        << "prototype_rejects_runtime_string: yes (compile_fail 31)\n"
        << "finding: NTTP binding eliminates silent NULL bugs for constants while preserving parameter separation,\n"
        << "         but requires widening connector parameter-collection IR and adds a second value-entry syntax.\n"
        << "         Strict placeholder-only policy remains the simpler, auditably uniform default.\n";

    std::printf("[literal-study] placeholder=%ld nttp_benign=%ld nttp_sqli=%ld\n",
                rows_ph, rows_lit_benign, rows_lit_sqli);
    return (rows_ph == 1 && rows_lit_benign == 1 && rows_lit_sqli == 0) ? 0 : 1;
}
