// Ablation microbenchmark across all 4 security layers on SQLite in-memory.
// Reports median, IQR, p95, and p99 latency in microseconds (CSV + summary).
#include "ORM/ORM.hpp"
#include "ORM/db/connectors/SQLite/sqlite_db.hpp"
#include "ORM/security/audited_db.hpp"
#include "ORM/security/crypto_db.hpp"
#include "ORM/security/hardened_db.hpp"
#include "ORM/security/runtime_policy_db.hpp"
#include "ORM/security/secure_db.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace
{
    struct BenchRow
    {
        orm::property<int, "id", orm::sensitivity::public_>                        id;
        orm::property<std::string, "tenant_id", orm::sensitivity::internal>        tenant_id;
        orm::property<std::string, "email_plain", orm::sensitivity::public_>       email_plain;
        orm::property<orm::encrypted<std::string>, "email_enc", orm::sensitivity::pii> email_enc;
        orm::property<orm::blind_index<std::string>, "email_ix", orm::sensitivity::internal> email_ix;
    };

    struct BenchAdmin {};
} // namespace

namespace orm
{
    template <>
    struct table_name_trait<BenchRow>
    {
        static constexpr std::string_view value = "bench_users";
    };
} // namespace orm

namespace orm::security
{
    template <>
    struct tenant_column<BenchRow>
    {
        static constexpr bool enabled = true;
        static constexpr auto member  = &BenchRow::tenant_id;
    };
    template <>
    struct principal_traits<BenchAdmin>
    {
        static constexpr sensitivity max_clearance = sensitivity::secret;
        static constexpr std::string_view principal_name() noexcept { return "bench-admin"; }
    };
    template <>
    struct entity_policy<BenchAdmin, BenchRow>
    {
        static constexpr op_perm allowed = op_perm::all;
    };
} // namespace orm::security

namespace
{
    struct Stats
    {
        double median_us = 0, iqr_us = 0, p95_us = 0, p99_us = 0;
    };

    Stats summarize(std::vector<double> samples)
    {
        std::sort(samples.begin(), samples.end());
        auto pct = [&](double p) {
            const std::size_t idx = static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1));
            return samples[idx];
        };
        return {pct(0.50), pct(0.75) - pct(0.25), pct(0.95), pct(0.99)};
    }

    template <typename Fn>
    Stats run_bench(int warmup, int iters, Fn&& fn)
    {
        for (int i = 0; i < warmup; ++i) fn();
        std::vector<double> us;
        us.reserve(static_cast<std::size_t>(iters));
        for (int i = 0; i < iters; ++i)
        {
            const auto t0 = std::chrono::steady_clock::now();
            fn();
            const auto dt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count();
            us.push_back(static_cast<double>(dt) / 1000.0);
        }
        return summarize(std::move(us));
    }
} // namespace

int main(int argc, char** argv)
{
    const char* csv_path = argc >= 2 ? argv[1] : "ablation_sqlite.csv";
    constexpr int kWarmup = 100;
    constexpr int kIters  = 1000;

    orm::SQLiteDB c = orm::SQLiteDB::open(":memory:");
    sqlite3_exec(c.handle,
        "CREATE TABLE bench_users ("
        "  id INTEGER PRIMARY KEY,"
        "  tenant_id TEXT NOT NULL,"
        "  email_plain TEXT NOT NULL,"
        "  email_enc TEXT NOT NULL,"
        "  email_ix TEXT NOT NULL"
        ");",
        nullptr, nullptr, nullptr);

    orm::security::InMemoryKeyring kr;
    orm::security::key_bytes k{};
    k.fill(0x42);
    kr.add_key("k1", k, true);

    auto kp = orm::security::generate_ed25519_keypair();
    auto sink_batch = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_each  = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_h_b   = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_h_e   = std::make_shared<orm::security::MemoryAuditSink>();
    auto log_batch  = std::make_shared<orm::security::AuditLogger>(
        sink_batch, kp.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 64);
    auto log_each   = std::make_shared<orm::security::AuditLogger>(
        sink_each, kp.private_pem, orm::security::audit_signing_mode::per_entry, 1);
    auto log_h_b    = std::make_shared<orm::security::AuditLogger>(
        sink_h_b, kp.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 64);
    auto log_h_e    = std::make_shared<orm::security::AuditLogger>(
        sink_h_e, kp.private_pem, orm::security::audit_signing_mode::per_entry, 1);

    orm::db<orm::SQLiteDB> l1{c};
    orm::security::crypto_db<orm::SQLiteDB> l3{c, kr, "tenant-a"};
    orm::security::secure_db<orm::SQLiteDB, BenchAdmin> l2_ct{c, "tenant-a"};
    orm::security::RuntimePrincipal rp{
        "bench-admin", orm::sensitivity::secret, "tenant-a",
        {{"bench_users", orm::security::op_perm::all}}};
    orm::security::runtime_policy_db<orm::SQLiteDB> l2_rt{c, rp};
    orm::security::audited_db<orm::db<orm::SQLiteDB>> l4_batch{l1, log_batch, "sqlite", "bench-admin", "tenant-a"};
    orm::security::audited_db<orm::db<orm::SQLiteDB>> l4_each{l1, log_each, "sqlite", "bench-admin", "tenant-a"};
    orm::security::hardened_db<orm::SQLiteDB, BenchAdmin> h_batch{c, kr, log_h_b, "sqlite", "tenant-a"};
    orm::security::hardened_db<orm::SQLiteDB, BenchAdmin> h_each{c, kr, log_h_e, "sqlite", "tenant-a"};

    // Seed one row via crypto_db so both plain and encrypted columns are valid.
    constexpr auto q_ins = orm::insert(
        orm::field<&BenchRow::id>, orm::field<&BenchRow::tenant_id>,
        orm::field<&BenchRow::email_plain>, orm::field<&BenchRow::email_enc>,
        orm::field<&BenchRow::email_ix>);
    l3.execute(q_ins, 1, std::string("tenant-a"), std::string("alice@bench.test"),
               std::string("alice@bench.test"), std::string("alice@bench.test"));

    constexpr auto q_plain_scoped = orm::select(orm::field<&BenchRow::id>, orm::field<&BenchRow::email_plain>)
                                        .where((orm::field<&BenchRow::id> == orm::Placeholder<int>{}) &&
                                               (orm::field<&BenchRow::tenant_id> == orm::Placeholder<std::string>{}));
    constexpr auto q_plain = orm::select(orm::field<&BenchRow::id>, orm::field<&BenchRow::email_plain>)
                                 .where(orm::field<&BenchRow::id> == orm::Placeholder<int>{});
    constexpr auto q_enc_ix = orm::select(orm::field<&BenchRow::id>, orm::field<&BenchRow::email_enc>)
                                  .where(orm::field<&BenchRow::email_ix> == orm::Placeholder<std::string>{});
    constexpr auto q_enc_ix_l1 = orm::select(orm::field<&BenchRow::id>, orm::field<&BenchRow::email_enc>)
                                     .where((orm::field<&BenchRow::email_ix> == orm::Placeholder<std::string>{}) &&
                                            (orm::field<&BenchRow::tenant_id> == orm::Placeholder<std::string>{}));

    const std::string email = "alice@bench.test";
    const std::string tenant = "tenant-a";

    struct Row { const char* config; Stats s; };
    std::vector<Row> rows = {
        {"L1_baseline_orm_db",             run_bench(kWarmup, kIters, [&] { (void)l1.execute(q_plain_scoped, 1, tenant).to_vector(); })},
        {"L1_plus_L2_compile_time",        run_bench(kWarmup, kIters, [&] { (void)l2_ct.execute(q_plain, 1).to_vector(); })},
        {"L1_plus_L2_runtime_policy",      run_bench(kWarmup, kIters, [&] { (void)l2_rt.execute(q_plain, 1).to_vector(); })},
        {"L1_plus_L3_aead_and_blind_ix",   run_bench(kWarmup, kIters, [&] { (void)l3.execute(q_enc_ix_l1, email, tenant).to_vector(); })},
        {"L1_plus_L4_audit_batched_64",    run_bench(kWarmup, kIters, [&] { (void)l4_batch.execute(q_plain_scoped, 1, tenant).to_vector(); })},
        {"L1_plus_L4_audit_per_entry",     run_bench(kWarmup, kIters, [&] { (void)l4_each.execute(q_plain_scoped, 1, tenant).to_vector(); })},
        {"Full_hardened_batched_64",       run_bench(kWarmup, kIters, [&] { (void)h_batch.execute(q_enc_ix, email).to_vector(); })},
        {"Full_hardened_per_entry",        run_bench(kWarmup, kIters, [&] { (void)h_each.execute(q_enc_ix, email).to_vector(); })},
    };

    std::ofstream out(csv_path, std::ios::binary);
    out << "config,iters,warmup,median_us,iqr_us,p95_us,p99_us\n";
    std::printf("%-32s %10s %10s %10s %10s\n", "config", "median_us", "iqr_us", "p95_us", "p99_us");
    for (const auto& r : rows)
    {
        out << r.config << ',' << kIters << ',' << kWarmup << ','
            << r.s.median_us << ',' << r.s.iqr_us << ',' << r.s.p95_us << ',' << r.s.p99_us << '\n';
        std::printf("%-32s %10.2f %10.2f %10.2f %10.2f\n",
                    r.config, r.s.median_us, r.s.iqr_us, r.s.p95_us, r.s.p99_us);
    }
    return 0;
}
