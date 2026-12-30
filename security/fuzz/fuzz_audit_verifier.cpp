#include "ORM/security/audit_log.hpp"
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static const orm::security::Ed25519Keypair kp = orm::security::generate_ed25519_keypair();
    const std::string jsonl(reinterpret_cast<const char*>(data), size);
    std::istringstream is(jsonl);
    (void)orm::security::verify_audit_log(is, kp.public_pem);
    return 0;
}
