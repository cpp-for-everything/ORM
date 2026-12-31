#include "ORM/security/audit_log.hpp"
#include <gtest/gtest.h>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    std::pair<std::string, orm::security::SigningKeypair> make_sample_log(
        orm::security::audit_signing_mode mode,
        std::uint64_t interval,
        int count,
        orm::security::sig_alg alg = orm::security::default_sig_alg())
    {
        auto kp = orm::security::generate_signing_keypair(alg);
        auto sink = std::make_shared<orm::security::MemoryAuditSink>();
        orm::security::AuditLogger logger(sink, kp.private_pem, mode, interval, kp.alg);
        for (int i = 0; i < count; ++i)
        {
            orm::security::AuditEntry e;
            e.backend = "sqlite";
            e.op = "SELECT";
            e.fingerprint = "SELECT:accounts[id,display]:WHERE(id==?)";
            e.principal = "viewer";
            e.tenant = "tenant-a";
            e.param_digest = orm::security::hash_params(static_cast<std::uint64_t>(i), "secret-ssn-123-45-6789");
            e.outcome = "OK";
            e.rows = 1;
            e.duration_us = 42;
            logger.append(std::move(e));
        }
        return {sink->to_jsonl(), kp};
    }

    std::vector<std::string> split_lines(const std::string& s)
    {
        std::vector<std::string> lines;
        std::istringstream is(s);
        std::string l;
        while (std::getline(is, l))
            if (!l.empty()) lines.push_back(l);
        return lines;
    }

    std::string join_lines(const std::vector<std::string>& lines)
    {
        std::string out;
        for (const auto& l : lines) { out += l; out.push_back('\n'); }
        return out;
    }
} // namespace

TEST(AuditTamper, ValidPerEntryAndNoPiiLeakage)
{
    auto [jsonl, kp] = make_sample_log(orm::security::audit_signing_mode::per_entry, 64, 5);
    EXPECT_EQ(jsonl.find("secret-ssn-123-45-6789"), std::string::npos);

    std::istringstream is(jsonl);
    const auto res = orm::security::verify_audit_log(is, kp.public_pem);
    EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::ok);
    EXPECT_EQ(res.entries_verified, 5u);
}

TEST(AuditTamper, ValidCheckpointBatchedWithAnchor)
{
    auto kp = orm::security::generate_signing_keypair();
    auto sink = std::make_shared<orm::security::MemoryAuditSink>();
    orm::security::AuditLogger logger(sink, kp.private_pem,
                                      orm::security::audit_signing_mode::checkpoint_batched, 4, kp.alg);
    for (int i = 0; i < 6; ++i)
    {
        orm::security::AuditEntry e;
        e.backend = "sqlite";
        e.op = "SELECT";
        e.fingerprint = "SELECT:items[id]";
        e.principal = "admin";
        e.param_digest = orm::security::hash_params(static_cast<std::uint64_t>(i), i);
        e.outcome = "OK";
        logger.append(std::move(e));
    }
    const auto anchor = logger.write_anchor();
    std::istringstream is(sink->to_jsonl());
    const auto res = orm::security::verify_audit_log(is, kp.public_pem, anchor);
    EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::ok);
    EXPECT_EQ(res.entries_verified, 7u);
}

TEST(AuditTamper, DetectsFieldModification)
{
    auto [jsonl, kp] = make_sample_log(orm::security::audit_signing_mode::per_entry, 64, 4);
    const auto pos = jsonl.find("\"rows\":1");
    ASSERT_NE(pos, std::string::npos);
    jsonl.replace(pos, 8, "\"rows\":9");

    std::istringstream is(jsonl);
    const auto res = orm::security::verify_audit_log(is, kp.public_pem);
    EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::modified_entry);
}

TEST(AuditTamper, DetectsWrongPublicKeyOrForgedSignature)
{
    auto [jsonl, kp] = make_sample_log(orm::security::audit_signing_mode::per_entry, 64, 3);
    auto other_kp = orm::security::generate_signing_keypair();
    std::istringstream is(jsonl);
    const auto res = orm::security::verify_audit_log(is, other_kp.public_pem);
    EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::invalid_signature);
}

TEST(AuditTamper, DetectsDeletionAndReordering)
{
    auto [jsonl, kp] = make_sample_log(orm::security::audit_signing_mode::per_entry, 64, 5);
    auto lines = split_lines(jsonl);

    // Deletion of middle entry.
    auto deleted = lines;
    deleted.erase(deleted.begin() + 2);
    {
        std::istringstream is(join_lines(deleted));
        const auto res = orm::security::verify_audit_log(is, kp.public_pem);
        EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::sequence_or_chain_break);
    }

    // Reordering entries 1 and 2.
    auto reordered = lines;
    std::swap(reordered[1], reordered[2]);
    {
        std::istringstream is(join_lines(reordered));
        const auto res = orm::security::verify_audit_log(is, kp.public_pem);
        EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::sequence_or_chain_break);
    }
}

TEST(AuditTamper, DetectsTailTruncationViaAnchor)
{
    auto kp = orm::security::generate_signing_keypair();
    auto sink = std::make_shared<orm::security::MemoryAuditSink>();
    orm::security::AuditLogger logger(sink, kp.private_pem, orm::security::audit_signing_mode::per_entry, 64, kp.alg);
    for (int i = 0; i < 4; ++i)
    {
        orm::security::AuditEntry e;
        e.backend = "sqlite";
        e.op = "INSERT";
        e.fingerprint = "INSERT:items[id]";
        e.principal = "admin";
        e.param_digest = orm::security::hash_params(static_cast<std::uint64_t>(i), i);
        e.outcome = "OK";
        logger.append(std::move(e));
    }
    const auto anchor = logger.write_anchor();
    auto lines = split_lines(sink->to_jsonl());
    lines.pop_back(); // attacker strips tail entry
    std::istringstream is(join_lines(lines));
    const auto res = orm::security::verify_audit_log(is, kp.public_pem, anchor);
    EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::truncated_tail);
}

TEST(AuditTamper, DetectsMalformedJson)
{
    auto kp = orm::security::generate_signing_keypair();
    std::istringstream is("{not valid json\n");
    const auto res = orm::security::verify_audit_log(is, kp.public_pem);
    EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::malformed_json);
}

#if OPENSSL_VERSION_NUMBER >= 0x30500000L
TEST(AuditTamper, MlDsa65PerEntryAndBatchedAnchor)
{
    auto [jsonl, kp] = make_sample_log(
        orm::security::audit_signing_mode::per_entry, 64, 4, orm::security::sig_alg::ml_dsa_65);
    EXPECT_NE(jsonl.find("\"sig_alg\":\"ML-DSA-65\""), std::string::npos);

    orm::security::AuditVerifyOptions pqc_opts;
    pqc_opts.require_pqc_only = true;
    pqc_opts.allow_legacy_ed25519 = false;
    std::istringstream is(jsonl);
    const auto res = orm::security::verify_audit_log(is, kp.public_pem, std::nullopt, pqc_opts);
    EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::ok);
    EXPECT_EQ(res.entries_verified, 4u);
    ASSERT_EQ(res.algorithms_seen.size(), 1u);
    EXPECT_EQ(res.algorithms_seen[0], "ML-DSA-65");

    // Batched checkpoint anchor with ML-DSA-65.
    auto kp_b = orm::security::generate_signing_keypair(orm::security::sig_alg::ml_dsa_65);
    auto sink = std::make_shared<orm::security::MemoryAuditSink>();
    orm::security::AuditLogger logger(
        sink, kp_b.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 4, kp_b.alg);
    for (int i = 0; i < 6; ++i)
    {
        orm::security::AuditEntry e;
        e.backend = "sqlite";
        e.op = "SELECT";
        e.fingerprint = "SELECT:items[id]";
        e.principal = "admin";
        e.param_digest = orm::security::hash_params(static_cast<std::uint64_t>(i), i);
        e.outcome = "OK";
        logger.append(std::move(e));
    }
    const auto anchor = logger.write_anchor();
    EXPECT_EQ(anchor.sig_alg, "ML-DSA-65");
    std::istringstream is_b(sink->to_jsonl());
    const auto res_b = orm::security::verify_audit_log(is_b, kp_b.public_pem, anchor, pqc_opts);
    EXPECT_EQ(res_b.status, orm::security::AuditVerifyStatus::ok);
    EXPECT_EQ(res_b.entries_verified, 7u);
}
#endif

TEST(AuditTamper, Ed448BridgeAndPqcOnlyRejection)
{
    auto [jsonl, kp] = make_sample_log(
        orm::security::audit_signing_mode::per_entry, 64, 3, orm::security::sig_alg::ed448);
    EXPECT_NE(jsonl.find("\"sig_alg\":\"Ed448\""), std::string::npos);

    // Accepted under default policy and when legacy Ed25519 is rejected.
    orm::security::AuditVerifyOptions bridge_opts;
    bridge_opts.allow_legacy_ed25519 = false;
    {
        std::istringstream is(jsonl);
        const auto res = orm::security::verify_audit_log(is, kp.public_pem, std::nullopt, bridge_opts);
        EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::ok);
        ASSERT_EQ(res.algorithms_seen.size(), 1u);
        EXPECT_EQ(res.algorithms_seen[0], "Ed448");
    }

    // Rejected under --pqc-only policy.
    orm::security::AuditVerifyOptions pqc_opts;
    pqc_opts.require_pqc_only = true;
    {
        std::istringstream is(jsonl);
        const auto res = orm::security::verify_audit_log(is, kp.public_pem, std::nullopt, pqc_opts);
        EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::disallowed_algorithm);
    }
}

TEST(AuditTamper, LegacyEd25519VerifyAndRejectPolicy)
{
    auto [jsonl, kp] = make_sample_log(
        orm::security::audit_signing_mode::per_entry, 64, 3, orm::security::sig_alg::ed25519);

    // Legacy verify succeeds under default options.
    {
        std::istringstream is(jsonl);
        const auto res = orm::security::verify_audit_log(is, kp.public_pem);
        EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::ok);
        ASSERT_EQ(res.algorithms_seen.size(), 1u);
        EXPECT_EQ(res.algorithms_seen[0], "Ed25519");
    }

    // Rejected when allow_legacy_ed25519 is false.
    orm::security::AuditVerifyOptions strict;
    strict.allow_legacy_ed25519 = false;
    {
        std::istringstream is(jsonl);
        const auto res = orm::security::verify_audit_log(is, kp.public_pem, std::nullopt, strict);
        EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::disallowed_algorithm);
    }
}

TEST(AuditTamper, DetectsAlgorithmConfusionDowngrade)
{
    auto [jsonl, kp] = make_sample_log(
        orm::security::audit_signing_mode::per_entry, 64, 2, orm::security::sig_alg::ed448);

    // Attempt to rewrite sig_alg to Ed25519 (both hash mismatch and key mismatch).
    const auto pos = jsonl.find("\"sig_alg\":\"Ed448\"");
    ASSERT_NE(pos, std::string::npos);
    std::string tampered = jsonl;
    tampered.replace(pos, 17, "\"sig_alg\":\"Ed25519\"");
    {
        std::istringstream is(tampered);
        const auto res = orm::security::verify_audit_log(is, kp.public_pem);
        EXPECT_NE(res.status, orm::security::AuditVerifyStatus::ok);
    }

    // Verify with wrong key type (Ed25519 pubkey against Ed448 ledger).
    auto ed25519_kp = orm::security::generate_signing_keypair(orm::security::sig_alg::ed25519);
    {
        std::istringstream is(jsonl);
        const auto res = orm::security::verify_audit_log(is, ed25519_kp.public_pem);
        EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::invalid_signature);
    }

    // Signer rejects mismatched key type.
    EXPECT_THROW(
        (void)orm::security::sign_b64(orm::security::sig_alg::ed448, ed25519_kp.private_pem, "abc"),
        orm::security::crypto_error);
}
