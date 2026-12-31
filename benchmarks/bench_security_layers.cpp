// Ablation microbenchmark across all 4 security layers on SQLite in-memory.
// Reports median, IQR, p95, p99 latency in microseconds and log_bytes_per_1k.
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

    std::size_t log_bytes_per_1k(const orm::security::MemoryAuditSink& sink, int total_entries)
    {
        if (total_entries <= 0) return 0;
        const std::size_t total_bytes = sink.to_jsonl().size();
        return (total_bytes * 1000u) / static_cast<std::size_t>(total_entries);
    }
} // namespace

int main(int argc, char** argv)
{
    const char* csv_path = argc >= 2 ? argv[1] : "ablation_sqlite.csv";
    constexpr int kWarmup = 100;
    constexpr int kIters  = 1000;
    constexpr int kTotal  = kWarmup + kIters;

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

    auto kp_ed25519 = orm::security::generate_signing_keypair(orm::security::sig_alg::ed25519);
    auto kp_ed448   = orm::security::generate_signing_keypair(orm::security::sig_alg::ed448);

    auto sink_ed25519_b = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_ed25519_e = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_ed448_b   = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_ed448_e   = std::make_shared<orm::security::MemoryAuditSink>();

    auto log_ed25519_b = std::make_shared<orm::security::AuditLogger>(
        sink_ed25519_b, kp_ed25519.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 64, kp_ed25519.alg);
    auto log_ed25519_e = std::make_shared<orm::security::AuditLogger>(
        sink_ed25519_e, kp_ed25519.private_pem, orm::security::audit_signing_mode::per_entry, 1, kp_ed25519.alg);
    auto log_ed448_b   = std::make_shared<orm::security::AuditLogger>(
        sink_ed448_b, kp_ed448.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 64, kp_ed448.alg);
    auto log_ed448_e   = std::make_shared<orm::security::AuditLogger>(
        sink_ed448_e, kp_ed448.private_pem, orm::security::audit_signing_mode::per_entry, 1, kp_ed448.alg);

    orm::db<orm::SQLiteDB> l1{c};
    orm::security::crypto_db<orm::SQLiteDB> l3{c, kr, "tenant-a"};
    orm::security::secure_db<orm::SQLiteDB, BenchAdmin> l2_ct{c, "tenant-a"};
    orm::security::RuntimePrincipal rp{
        "bench-admin", orm::sensitivity::secret, "tenant-a",
        {{"bench_users", orm::security::op_perm::all}}};
    orm::security::runtime_policy_db<orm::SQLiteDB> l2_rt{c, rp};

    orm::security::audited_db<orm::db<orm::SQLiteDB>> l4_ed25519_b{l1, log_ed25519_b, "sqlite", "bench-admin", "tenant-a"};
    orm::security::audited_db<orm::db<orm::SQLiteDB>> l4_ed25519_e{l1, log_ed25519_e, "sqlite", "bench-admin", "tenant-a"};
    orm::security::audited_db<orm::db<orm::SQLiteDB>> l4_ed448_b{l1, log_ed448_b, "sqlite", "bench-admin", "tenant-a"};
    orm::security::audited_db<orm::db<orm::SQLiteDB>> l4_ed448_e{l1, log_ed448_e, "sqlite", "bench-admin", "tenant-a"};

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

    struct Row { std::string config; Stats s; std::size_t bytes_per_1k; };
    std::vector<Row> rows;
    rows.push_back({"L1_baseline_orm_db",            run_bench(kWarmup, kIters, [&] { (void)l1.execute(q_plain_scoped, 1, tenant).to_vector(); }), 0});
    rows.push_back({"L1_plus_L2_compile_time",       run_bench(kWarmup, kIters, [&] { (void)l2_ct.execute(q_plain, 1).to_vector(); }), 0});
    rows.push_back({"L1_plus_L2_runtime_policy",     run_bench(kWarmup, kIters, [&] { (void)l2_rt.execute(q_plain, 1).to_vector(); }), 0});
    rows.push_back({"L1_plus_L3_aead_and_blind_ix",  run_bench(kWarmup, kIters, [&] { (void)l3.execute(q_enc_ix_l1, email, tenant).to_vector(); }), 0});
    rows.push_back({"L1_plus_L4_ed25519_batched_64", run_bench(kWarmup, kIters, [&] { (void)l4_ed25519_b.execute(q_plain_scoped, 1, tenant).to_vector(); }), log_bytes_per_1k(*sink_ed25519_b, kTotal)});
    rows.push_back({"L1_plus_L4_ed25519_per_entry",  run_bench(kWarmup, kIters, [&] { (void)l4_ed25519_e.execute(q_plain_scoped, 1, tenant).to_vector(); }), log_bytes_per_1k(*sink_ed25519_e, kTotal)});
    rows.push_back({"L1_plus_L4_ed448_batched_64",   run_bench(kWarmup, kIters, [&] { (void)l4_ed448_b.execute(q_plain_scoped, 1, tenant).to_vector(); }), log_bytes_per_1k(*sink_ed448_b, kTotal)});
    rows.push_back({"L1_plus_L4_ed448_per_entry",    run_bench(kWarmup, kIters, [&] { (void)l4_ed448_e.execute(q_plain_scoped, 1, tenant).to_vector(); }), log_bytes_per_1k(*sink_ed448_e, kTotal)});

#if OPENSSL_VERSION_NUMBER >= 0x30500000L
    auto kp_ml = orm::security::generate_signing_keypair(orm::security::sig_alg::ml_dsa_65);
    auto sink_ml_b   = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_ml_e   = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_h_ml_b = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_h_ml_e = std::make_shared<orm::security::MemoryAuditSink>();

    auto log_ml_b = std::make_shared<orm::security::AuditLogger>(
        sink_ml_b, kp_ml.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 64, kp_ml.alg);
    auto log_ml_e = std::make_shared<orm::security::AuditLogger>(
        sink_ml_e, kp_ml.private_pem, orm::security::audit_signing_mode::per_entry, 1, kp_ml.alg);
    auto log_h_ml_b = std::make_shared<orm::security::AuditLogger>(
        sink_h_ml_b, kp_ml.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 64, kp_ml.alg);
    auto log_h_ml_e = std::make_shared<orm::security::AuditLogger>(
        sink_h_ml_e, kp_ml.private_pem, orm::security::audit_signing_mode::per_entry, 1, kp_ml.alg);

    orm::security::audited_db<orm::db<orm::SQLiteDB>> l4_ml_b{l1, log_ml_b, "sqlite", "bench-admin", "tenant-a"};
    orm::security::audited_db<orm::db<orm::SQLiteDB>> l4_ml_e{l1, log_ml_e, "sqlite", "bench-admin", "tenant-a"};
    orm::security::hardened_db<orm::SQLiteDB, BenchAdmin> h_ml_b{c, kr, log_h_ml_b, "sqlite", "tenant-a"};
    orm::security::hardened_db<orm::SQLiteDB, BenchAdmin> h_ml_e{c, kr, log_h_ml_e, "sqlite", "tenant-a"};

    rows.push_back({"L1_plus_L4_mldsa65_batched_64",  run_bench(kWarmup, kIters, [&] { (void)l4_ml_b.execute(q_plain_scoped, 1, tenant).to_vector(); }), log_bytes_per_1k(*sink_ml_b, kTotal)});
    rows.push_back({"L1_plus_L4_mldsa65_per_entry",   run_bench(kWarmup, kIters, [&] { (void)l4_ml_e.execute(q_plain_scoped, 1, tenant).to_vector(); }), log_bytes_per_1k(*sink_ml_e, kTotal)});
    rows.push_back({"Full_hardened_mldsa65_batched_64", run_bench(kWarmup, kIters, [&] { (void)h_ml_b.execute(q_enc_ix, email).to_vector(); }), log_bytes_per_1k(*sink_h_ml_b, kTotal)});
    rows.push_back({"Full_hardened_mldsa65_per_entry",  run_bench(kWarmup, kIters, [&] { (void)h_ml_e.execute(q_enc_ix, email).to_vector(); }), log_bytes_per_1k(*sink_h_ml_e, kTotal)});
#else
    auto sink_h_e4_b = std::make_shared<orm::security::MemoryAuditSink>();
    auto sink_h_e4_e = std::make_shared<orm::security::MemoryAuditSink>();
    auto log_h_e4_b = std::make_shared<orm::security::AuditLogger>(
        sink_h_e4_b, kp_ed448.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 64, kp_ed448.alg);
    auto log_h_e4_e = std::make_shared<orm::security::AuditLogger>(
        sink_h_e4_e, kp_ed448.private_pem, orm::security::audit_signing_mode::per_entry, 1, kp_ed448.alg);
    orm::security::hardened_db<orm::SQLiteDB, BenchAdmin> h_e4_b{c, kr, log_h_e4_b, "sqlite", "tenant-a"};
    orm::security::hardened_db<orm::SQLiteDB, BenchAdmin> h_e4_e{c, kr, log_h_e4_e, "sqlite", "tenant-a"};
    rows.push_back({"Full_hardened_ed448_batched_64", run_bench(kWarmup, kIters, [&] { (void)h_e4_b.execute(q_enc_ix, email).to_vector(); }), log_bytes_per_1k(*sink_h_e4_b, kTotal)});
    rows.push_back({"Full_hardened_ed448_per_entry",  run_bench(kWarmup, kIters, [&] { (void)h_e4_e.execute(q_enc_ix, email).to_vector(); }), log_bytes_per_1k(*sink_h_e4_e, kTotal)});
#endif

    std::ofstream out(csv_path, std::ios::binary);
    out << "config,iters,warmup,median_us,iqr_us,p95_us,p99_us,log_bytes_per_1k\n";
    std::printf("%-34s %10s %10s %10s %10s %14s\n", "config", "median_us", "iqr_us", "p95_us", "p99_us", "bytes_per_1k");
    for (const auto& r : rows)
    {
        out << r.config << ',' << kIters << ',' << kWarmup << ','
            << r.s.median_us << ',' << r.s.iqr_us << ',' << r.s.p95_us << ',' << r.s.p99_us << ','
            << r.bytes_per_1k << '\n';
        std::printf("%-34s %10.2f %10.2f %10.2f %10.2f %14zu\n",
                    r.config.c_str(), r.s.median_us, r.s.iqr_us, r.s.p95_us, r.s.p99_us, r.bytes_per_1k);
    }
    return 0;
}
