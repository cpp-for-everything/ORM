#include "ORM/security/audit_log.hpp"
#include <gtest/gtest.h>
#include <sstream>
#include <string>
#include <vector>

namespace
{
    std::pair<std::string, orm::security::Ed25519Keypair> make_sample_log(
        orm::security::audit_signing_mode mode, std::uint64_t interval, int count)
    {
        auto kp = orm::security::generate_ed25519_keypair();
        auto sink = std::make_shared<orm::security::MemoryAuditSink>();
        orm::security::AuditLogger logger(sink, kp.private_pem, mode, interval);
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
    auto kp = orm::security::generate_ed25519_keypair();
    auto sink = std::make_shared<orm::security::MemoryAuditSink>();
    orm::security::AuditLogger logger(sink, kp.private_pem,
                                      orm::security::audit_signing_mode::checkpoint_batched, 4);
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
    auto other_kp = orm::security::generate_ed25519_keypair();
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
    auto kp = orm::security::generate_ed25519_keypair();
    auto sink = std::make_shared<orm::security::MemoryAuditSink>();
    orm::security::AuditLogger logger(sink, kp.private_pem, orm::security::audit_signing_mode::per_entry);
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
    auto kp = orm::security::generate_ed25519_keypair();
    std::istringstream is("{not valid json\n");
    const auto res = orm::security::verify_audit_log(is, kp.public_pem);
    EXPECT_EQ(res.status, orm::security::AuditVerifyStatus::malformed_json);
}
