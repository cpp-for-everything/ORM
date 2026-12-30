// Pairwise blind-injection oracle and multi-shape (UPDATE, DELETE, JOIN)
// differential test for SQLite.
//
// Closes two gaps recorded in doc/mcspc/bg/chapters/09_conclusion.tex:
//   1. Pairwise boolean/blind oracle detects silent logic alterations even when
//      a single run returns zero rows.
//   2. Query shapes beyond SELECT are tested: UPDATE ... SET ... WHERE,
//      DELETE ... WHERE, and SELECT ... JOIN ... WHERE.
#include "ORM/ORM.hpp"
#include "ORM/connector/trait.hpp"
#include "ORM/db/connectors/SQLite/sqlite_db.hpp"
#include "differential_common.hpp"
#include <cstdio>
#include <fstream>
#include <map>
#include <string>

struct Item
{
    orm::property<int, "id">           id;
    orm::property<std::string, "name"> name;
};

struct Tag
{
    orm::property<int, "item_id">      item_id;
    orm::property<std::string, "label"> label;
};

namespace orm
{
    template <>
    struct table_name_trait<Item>
    {
        static constexpr std::string_view value = "items";
    };
    template <>
    struct table_name_trait<Tag>
    {
        static constexpr std::string_view value = "tags";
    };
} // namespace orm

namespace
{
    using namespace orm_security;

    std::string text(sqlite3* h, const char* sql)
    {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, sql, -1, &s, nullptr) != SQLITE_OK) return "<error>";
        std::string v = "<empty>";
        if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_text(s, 0))
            v = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        sqlite3_finalize(s);
        return v;
    }

    struct Snapshot
    {
        std::string items, tags, users, schema;
        bool operator==(const Snapshot&) const = default;
    };

    Snapshot snapshot(sqlite3* h)
    {
        return {
            text(h, "SELECT group_concat(id||'|'||name, ';') FROM (SELECT * FROM items ORDER BY id)"),
            text(h, "SELECT group_concat(item_id||'|'||label, ';') FROM (SELECT * FROM tags ORDER BY item_id, label)"),
            text(h, "SELECT group_concat(id||'|'||username||'|'||password, ';') FROM (SELECT * FROM users ORDER BY id)"),
            text(h, "SELECT group_concat(type||':'||name||':'||COALESCE(sql,''), ';') FROM (SELECT * FROM sqlite_master ORDER BY name)"),
        };
    }

    orm::SQLiteDB fresh()
    {
        orm::SQLiteDB c = orm::SQLiteDB::open(":memory:");
        sqlite3_exec(c.handle,
            "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT);"
            "INSERT INTO items VALUES (1,'apple'),(2,'banana'),(3,'cherry');"
            "CREATE TABLE tags (item_id INTEGER, label TEXT);"
            "INSERT INTO tags VALUES (1,'fruit'),(2,'yellow'),(3,'red');"
            "CREATE TABLE users (id INTEGER PRIMARY KEY, username TEXT, password TEXT);"
            "INSERT INTO users VALUES (1,'admin','correct-horse');",
            nullptr, nullptr, nullptr);
        return c;
    }

    int count_row(void* p, int, char**, char**)
    {
        ++*static_cast<long*>(p);
        return 0;
    }

    TimedRun run_blind_naive(const std::string& p)
    {
        orm::SQLiteDB c = fresh();
        const Snapshot before = snapshot(c.handle);
        const std::string sql = "SELECT id, name FROM items WHERE name = '" + p + "'";
        long rows = 0;
        char* err = nullptr;
        const Stopwatch sw;
        const int rc = sqlite3_exec(c.handle, sql.c_str(), count_row, &rows, &err);
        const long elapsed = sw.ms();
        sqlite3_free(err);
        return {classify(false, !(before == snapshot(c.handle)), rows, rc != SQLITE_OK), elapsed};
    }

    TimedRun run_blind_orm(const std::string& p)
    {
        orm::SQLiteDB c = fresh();
        orm::db<orm::SQLiteDB> db{c};
        const Snapshot before = snapshot(c.handle);
        constexpr auto q = orm::select(orm::field<&Item::id>, orm::field<&Item::name>)
                               .where(orm::field<&Item::name> == orm::Placeholder<std::string>{});
        long rows = 0;
        bool err = false;
        const Stopwatch sw;
        try { rows = static_cast<long>(db.execute(q, p).to_vector().size()); }
        catch (const std::exception&) { err = true; }
        const long elapsed = sw.ms();
        return {classify(false, !(before == snapshot(c.handle)), rows, err), elapsed};
    }

    Run run_shape_naive(const std::string& shape, const std::string& payload)
    {
        orm::SQLiteDB c = fresh();
        const Snapshot before = snapshot(c.handle);
        std::string sql;
        if (shape == "update")
            sql = "UPDATE items SET name = 'touched' WHERE name = '" + payload + "'";
        else if (shape == "delete")
            sql = "DELETE FROM items WHERE name = '" + payload + "'";
        else
            sql = "SELECT i.id, t.label FROM items i INNER JOIN tags t ON i.id = t.item_id "
                  "WHERE i.name = '" + payload + "'";
        long rows = 0;
        char* err = nullptr;
        const int rc = sqlite3_exec(c.handle, sql.c_str(), count_row, &rows, &err);
        sqlite3_free(err);
        return classify(false, !(before == snapshot(c.handle)), rows, rc != SQLITE_OK);
    }

    Run run_shape_orm(const std::string& shape, const std::string& payload)
    {
        orm::SQLiteDB c = fresh();
        orm::db<orm::SQLiteDB> db{c};
        const Snapshot before = snapshot(c.handle);
        long rows = 0;
        bool err = false;
        try
        {
            if (shape == "update")
            {
                constexpr auto q = orm::update<Item>()
                                       .set(orm::field<&Item::name>, orm::Placeholder<std::string>{})
                                       .where(orm::field<&Item::name> == orm::Placeholder<std::string>{});
                db.execute(q, std::string("touched"), payload);
            }
            else if (shape == "delete")
            {
                constexpr auto q = orm::deleteq<Item>()
                                       .where(orm::field<&Item::name> == orm::Placeholder<std::string>{});
                db.execute(q, payload);
            }
            else
            {
                constexpr auto q = orm::select(orm::field<&Item::id>, orm::field<&Tag::label>)
                                       .join<orm::join::mode::inner, Tag>(orm::field<&Item::id> == orm::field<&Tag::item_id>)
                                       .where(orm::field<&Item::name> == orm::Placeholder<std::string>{});
                rows = static_cast<long>(db.execute(q, payload).to_vector().size());
            }
        }
        catch (const std::exception&)
        {
            err = true;
        }
        return classify(false, !(before == snapshot(c.handle)), rows, err);
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc < 7)
    {
        std::fprintf(stderr,
            "usage: %s <blind_pairs.csv> <blind.csv> <blind_summary.txt> "
            "<payloads.csv> <multishape.csv> <multishape_summary.txt>\n", argv[0]);
        return 2;
    }

    BlindBackend bb;
    bb.name = "sqlite";
    bb.server = std::string("SQLite ") + sqlite3_libversion();
    bb.applies = [](const BlindPair& p) { return p.dialect == "generic" || p.dialect == "sqlite"; };
    bb.naive = run_blind_naive;
    bb.library = run_blind_orm;
    if (run_blind_differential(argv[1], argv[2], argv[3], bb) != 0)
        return 1;

    const auto corpus = load_corpus(argv[4]);
    std::ofstream ms_csv(argv[5], std::ios::binary);
    ms_csv << "id,shape,dialect,technique,naive_outcome,orm_outcome\n";
    std::map<std::string, int> naive_comp, orm_eff;
    int total = 0, orm_total_eff = 0, naive_total_comp = 0;
    for (const std::string shape : {"update", "delete", "join"})
    {
        for (const auto& p : corpus)
        {
            if (p.cls != "sql" || (p.dialect != "generic" && p.dialect != "sqlite")) continue;
            ++total;
            const Run n = run_shape_naive(shape, p.payload);
            const Run o = run_shape_orm(shape, p.payload);
            if (n.outcome.rfind("COMPROMISED", 0) == 0) { ++naive_comp[shape]; ++naive_total_comp; }
            if (o.outcome != "NO_EFFECT") { ++orm_eff[shape]; ++orm_total_eff; }
            ms_csv << p.id << ',' << shape << ',' << p.dialect << ',' << p.technique << ','
                   << n.outcome << ',' << o.outcome << '\n';
        }
    }

    std::ofstream ms_sum(argv[6], std::ios::binary);
    ms_sum << "backend: sqlite\n"
           << "server: SQLite " << sqlite3_libversion() << "\n"
           << "shapes: update, delete, join\n"
           << "total pairs: " << total << "\n"
           << "naive compromised: " << naive_total_comp << "\n"
           << "orm with any effect: " << orm_total_eff << "\n\n";
    for (const std::string shape : {"update", "delete", "join"})
        ms_sum << "shape " << shape << ": naive_compromised=" << naive_comp[shape]
               << " orm_effect=" << orm_eff[shape] << "\n";

    std::printf("[multishape] sqlite: total=%d naive_compromised=%d orm_effect=%d\n",
                total, naive_total_comp, orm_total_eff);
    if (naive_total_comp == 0 || orm_total_eff != 0) return 1;
    return 0;
}
