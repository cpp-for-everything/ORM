#include "ORM/security/crypto_primitives.hpp"
#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static const orm::security::InMemoryKeyring kr = [] {
        orm::security::InMemoryKeyring r;
        orm::security::key_bytes k{};
        k.fill(0x33);
        r.add_key("k1", k, true);
        return r;
    }();
    const std::string env(reinterpret_cast<const char*>(data), size);
    try
    {
        (void)orm::security::aead_decrypt(kr, env, "tbl|col|tenant");
    }
    catch (const orm::security::crypto_error&)
    {
    }
    return 0;
}
