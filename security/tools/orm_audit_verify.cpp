// Standalone offline forensic audit verifier CLI.
//
// Usage:
//   orm_audit_verify --log <file.jsonl> --pubkey <ed25519_pub.pem> [--anchor <anchor.json>]
//
// Exit codes:
//   0  valid ledger
//   2  usage / I/O error
//   10 modified entry hash mismatch
//   11 invalid Ed25519 signature or wrong public key
//   12 sequence gap / deletion / insertion / prev_hash break
//   13 reordered entry
//   14 truncated tail relative to root anchor
//   15 malformed JSONL / anchor
#include "ORM/security/audit_log.hpp"
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

namespace
{
    std::string read_file(const std::string& path)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f) throw std::runtime_error("cannot open file: " + path);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
} // namespace

int main(int argc, char** argv)
{
    std::string log_path, pub_path, anchor_path;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--log" && i + 1 < argc) log_path = argv[++i];
        else if (arg == "--pubkey" && i + 1 < argc) pub_path = argv[++i];
        else if (arg == "--anchor" && i + 1 < argc) anchor_path = argv[++i];
        else
        {
            std::fprintf(stderr, "usage: %s --log <file> --pubkey <pem> [--anchor <file>]\n", argv[0]);
            return 2;
        }
    }
    if (log_path.empty() || pub_path.empty())
    {
        std::fprintf(stderr, "usage: %s --log <file> --pubkey <pem> [--anchor <file>]\n", argv[0]);
        return 2;
    }

    try
    {
        const std::string pub_pem = read_file(pub_path);
        std::ifstream log_in(log_path, std::ios::binary);
        if (!log_in) throw std::runtime_error("cannot open audit log: " + log_path);

        std::optional<orm::security::AuditAnchor> anchor;
        if (!anchor_path.empty())
        {
            const std::string raw = read_file(anchor_path);
            orm::security::AuditAnchor a;
            if (!orm::security::audit_detail::parse_anchor_json(raw, a))
            {
                std::fprintf(stderr, "FAIL [15]: malformed anchor JSON\n");
                return 15;
            }
            anchor = a;
        }

        const auto res = orm::security::verify_audit_log(log_in, pub_pem, anchor);
        if (res.status == orm::security::AuditVerifyStatus::ok)
        {
            std::printf("OK: verified %llu entries\n",
                        static_cast<unsigned long long>(res.entries_verified));
            return 0;
        }
        std::fprintf(stderr, "FAIL [%d] seq=%llu: %s\n",
                     static_cast<int>(res.status),
                     static_cast<unsigned long long>(res.failed_seq),
                     res.reason.c_str());
        return static_cast<int>(res.status);
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "ERROR: %s\n", e.what());
        return 2;
    }
}
