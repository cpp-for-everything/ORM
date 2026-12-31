#include "ORM/security/audit_log.hpp"
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static const orm::security::SigningKeypair kp_default = orm::security::generate_signing_keypair();
    static const orm::security::SigningKeypair kp_ed448   = orm::security::generate_signing_keypair(orm::security::sig_alg::ed448);
    static const orm::security::SigningKeypair kp_ed25519 = orm::security::generate_signing_keypair(orm::security::sig_alg::ed25519);

    if (size == 0) return 0;
    const std::uint8_t mode = data[0];
    const std::string jsonl(reinterpret_cast<const char*>(data + 1), size - 1);

    orm::security::AuditVerifyOptions opts;
    opts.require_pqc_only = (mode & 0x01u) != 0;
    opts.allow_legacy_ed25519 = (mode & 0x02u) == 0;

    const auto& kp = (mode % 3u == 0u) ? kp_default : ((mode % 3u == 1u) ? kp_ed448 : kp_ed25519);
    std::istringstream is(jsonl);
    (void)orm::security::verify_audit_log(is, kp.public_pem, std::nullopt, opts);
    return 0;
}
