// Deterministic seed-corpus replay runner so all three fuzz targets are
// regression-tested under standard ctest on both macOS and Linux.
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

extern "C" int fuzz_ddl_entry(const std::uint8_t*, std::size_t);
extern "C" int fuzz_aead_entry(const std::uint8_t*, std::size_t);
extern "C" int fuzz_audit_entry(const std::uint8_t*, std::size_t);

namespace
{
    void run_seeds(const char* label,
                   int (*fn)(const std::uint8_t*, std::size_t),
                   const std::vector<std::string>& seeds)
    {
        for (const auto& s : seeds)
            (void)fn(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
        std::printf("[fuzz-replay] %s: %zu seeds ok\n", label, seeds.size());
    }
} // namespace

int main()
{
    run_seeds("ddl_allowlist", fuzz_ddl_entry, {
        "", "valid_col", "order", "1bad", "x; DROP TABLE users;--",
        std::string(70, 'a'), "VARCHAR(40)", "VARCHAR(0)", "VARCHAR(999999)",
        "INTEGER", "TEXT; --", "x\"y", "x`y", "xʼy"
    });
    run_seeds("aead_envelope", fuzz_aead_entry, {
        "", "v1:", "v1:k1:", "v2:k1:AAAA", "v1:unknown:AAAA",
        "v1:k1:!!!", "v1:k1:AAAA", "v1:k1:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
        "v1:k1:" + std::string(200, 'A')
    });
    run_seeds("audit_verifier", fuzz_audit_entry, {
        "\x00", "\x00{", "\x00{}", "\x00{\"seq\":0}", "\x00{bad\n",
        "\x00{\"seq\":0,\"ts_ns\":1,\"backend\":\"sqlite\",\"op\":\"SELECT\",\"fingerprint\":\"f\","
        "\"principal\":\"p\",\"tenant\":\"t\",\"mode\":\"per_entry\",\"sig_alg\":\"ML-DSA-65\","
        "\"param_digest\":\"d\",\"outcome\":\"OK\",\"rows\":0,\"duration_us\":1,"
        "\"is_checkpoint\":true,\"prev_hash\":\"0\",\"entry_hash\":\"0\",\"sig_b64\":\"AAAA\"}\n",
        "\x01{\"seq\":0,\"ts_ns\":1,\"backend\":\"sqlite\",\"op\":\"SELECT\",\"fingerprint\":\"f\","
        "\"principal\":\"p\",\"tenant\":\"t\",\"mode\":\"per_entry\",\"sig_alg\":\"Ed448\","
        "\"param_digest\":\"d\",\"outcome\":\"OK\",\"rows\":0,\"duration_us\":1,"
        "\"is_checkpoint\":true,\"prev_hash\":\"0\",\"entry_hash\":\"0\",\"sig_b64\":\"AAAA\"}\n",
        "\x02{\"seq\":0,\"ts_ns\":1,\"backend\":\"sqlite\",\"op\":\"SELECT\",\"fingerprint\":\"f\","
        "\"principal\":\"p\",\"tenant\":\"t\",\"mode\":\"per_entry\",\"param_digest\":\"d\","
        "\"outcome\":\"OK\",\"rows\":0,\"duration_us\":1,\"is_checkpoint\":true,"
        "\"prev_hash\":\"0\",\"entry_hash\":\"0\",\"sig_b64\":\"AAAA\"}\n",
        std::string("\x03") + std::string(512, '{')
    });
    return 0;
}
