#pragma once
// Layer 3: OpenSSL 3+ EVP cryptographic primitives for client-side AEAD field
// encryption, HKDF-SHA256 subkey separation, blind indexes, and SHA-256 /
// algorithm-agile signing helpers (ML-DSA-65, Ed448, legacy Ed25519) shared with
// Layer 4.
//
// Envelope format (UTF-8 text, portable across all 7 backends):
//   v1:<key_id>:<base64(nonce12 || ciphertext || tag16)>
//
// Domain-separated AAD:
//   table_name + "|" + column_name + "|" + tenant_id
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace orm::security {

    struct crypto_error : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };

    using key_bytes = std::array<std::uint8_t, 32>;

    // ── Base64 (RFC 4648, strict decode) ──────────────────────────────────────
    namespace crypto_detail {

        inline constexpr char kB64Table[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

        [[nodiscard]] inline std::string base64_encode(std::span<const std::uint8_t> in)
        {
            std::string out;
            out.reserve(((in.size() + 2) / 3) * 4);
            std::size_t i = 0;
            while (i + 3 <= in.size())
            {
                const std::uint32_t v = (std::uint32_t(in[i]) << 16) |
                                        (std::uint32_t(in[i + 1]) << 8) |
                                        std::uint32_t(in[i + 2]);
                out.push_back(kB64Table[(v >> 18) & 0x3Fu]);
                out.push_back(kB64Table[(v >> 12) & 0x3Fu]);
                out.push_back(kB64Table[(v >> 6) & 0x3Fu]);
                out.push_back(kB64Table[v & 0x3Fu]);
                i += 3;
            }
            if (i < in.size())
            {
                std::uint32_t v = std::uint32_t(in[i]) << 16;
                if (i + 1 < in.size()) v |= std::uint32_t(in[i + 1]) << 8;
                out.push_back(kB64Table[(v >> 18) & 0x3Fu]);
                out.push_back(kB64Table[(v >> 12) & 0x3Fu]);
                out.push_back(i + 1 < in.size() ? kB64Table[(v >> 6) & 0x3Fu] : '=');
                out.push_back('=');
            }
            return out;
        }

        [[nodiscard]] inline int b64_val(unsigned char c) noexcept
        {
            if (c >= 'A' && c <= 'Z') return c - 'A';
            if (c >= 'a' && c <= 'z') return c - 'a' + 26;
            if (c >= '0' && c <= '9') return c - '0' + 52;
            if (c == '+') return 62;
            if (c == '/') return 63;
            return -1;
        }

        [[nodiscard]] inline std::vector<std::uint8_t> base64_decode(std::string_view in)
        {
            if (in.empty() || (in.size() % 4) != 0)
                throw crypto_error("orm::crypto: invalid base64 length");
            std::vector<std::uint8_t> out;
            out.reserve((in.size() / 4) * 3);
            for (std::size_t i = 0; i < in.size(); i += 4)
            {
                const int a = b64_val(static_cast<unsigned char>(in[i]));
                const int b = b64_val(static_cast<unsigned char>(in[i + 1]));
                const bool p2 = (in[i + 2] == '=');
                const bool p3 = (in[i + 3] == '=');
                if (a < 0 || b < 0)
                    throw crypto_error("orm::crypto: invalid base64 character");
                if (p2 && !p3)
                    throw crypto_error("orm::crypto: invalid base64 padding");
                if ((p2 || p3) && (i + 4 != in.size()))
                    throw crypto_error("orm::crypto: unexpected mid-stream base64 padding");
                const int c = p2 ? 0 : b64_val(static_cast<unsigned char>(in[i + 2]));
                const int d = p3 ? 0 : b64_val(static_cast<unsigned char>(in[i + 3]));
                if (c < 0 || d < 0)
                    throw crypto_error("orm::crypto: invalid base64 character");
                const std::uint32_t v = (std::uint32_t(a) << 18) | (std::uint32_t(b) << 12) |
                                        (std::uint32_t(c) << 6) | std::uint32_t(d);
                out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
                if (!p2) out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
                if (!p3) out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
            }
            return out;
        }

        [[nodiscard]] inline std::string to_hex(std::span<const std::uint8_t> bytes)
        {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(bytes.size() * 2);
            for (const auto b : bytes)
            {
                out.push_back(kHex[(b >> 4) & 0x0Fu]);
                out.push_back(kHex[b & 0x0Fu]);
            }
            return out;
        }

        [[nodiscard]] inline bool valid_key_id(std::string_view id) noexcept
        {
            if (id.empty() || id.size() > 64) return false;
            for (char c : id)
            {
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '_' || c == '-';
                if (!ok) return false;
            }
            return true;
        }

        struct CipherCtxDeleter { void operator()(EVP_CIPHER_CTX* p) const { EVP_CIPHER_CTX_free(p); } };
        struct KdfDeleter       { void operator()(EVP_KDF* p) const { EVP_KDF_free(p); } };
        struct KdfCtxDeleter    { void operator()(EVP_KDF_CTX* p) const { EVP_KDF_CTX_free(p); } };
        struct MacDeleter       { void operator()(EVP_MAC* p) const { EVP_MAC_free(p); } };
        struct MacCtxDeleter    { void operator()(EVP_MAC_CTX* p) const { EVP_MAC_CTX_free(p); } };
        struct PkeyDeleter      { void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); } };
        struct PkeyCtxDeleter   { void operator()(EVP_PKEY_CTX* p) const { EVP_PKEY_CTX_free(p); } };
        struct MdCtxDeleter     { void operator()(EVP_MD_CTX* p) const { EVP_MD_CTX_free(p); } };
        struct BioDeleter       { void operator()(BIO* p) const { BIO_free(p); } };

        using CipherCtxPtr = std::unique_ptr<EVP_CIPHER_CTX, CipherCtxDeleter>;
        using KdfPtr       = std::unique_ptr<EVP_KDF, KdfDeleter>;
        using KdfCtxPtr    = std::unique_ptr<EVP_KDF_CTX, KdfCtxDeleter>;
        using MacPtr       = std::unique_ptr<EVP_MAC, MacDeleter>;
        using MacCtxPtr    = std::unique_ptr<EVP_MAC_CTX, MacCtxDeleter>;
        using PkeyPtr      = std::unique_ptr<EVP_PKEY, PkeyDeleter>;
        using PkeyCtxPtr   = std::unique_ptr<EVP_PKEY_CTX, PkeyCtxDeleter>;
        using MdCtxPtr     = std::unique_ptr<EVP_MD_CTX, MdCtxDeleter>;
        using BioPtr       = std::unique_ptr<BIO, BioDeleter>;

    } // namespace crypto_detail

    // ── KeyProvider & InMemoryKeyring (supports seamless key rotation) ────────
    class KeyProvider
    {
    public:
        virtual ~KeyProvider() = default;
        [[nodiscard]] virtual std::string active_key_id() const = 0;
        [[nodiscard]] virtual std::optional<key_bytes> lookup(std::string_view key_id) const = 0;

        [[nodiscard]] key_bytes active_key() const
        {
            const std::string id = active_key_id();
            auto k = lookup(id);
            if (!k) throw crypto_error("orm::crypto: active key id not found in keyring: " + id);
            return *k;
        }
    };

    class InMemoryKeyring final : public KeyProvider
    {
    public:
        void add_key(std::string id, key_bytes key, bool make_active = false)
        {
            if (!crypto_detail::valid_key_id(id))
                throw crypto_error("orm::crypto: invalid key id");
            keys_[id] = key;
            if (make_active || active_.empty()) active_ = std::move(id);
        }

        void set_active(std::string id)
        {
            if (!keys_.count(id))
                throw crypto_error("orm::crypto: cannot activate unknown key id: " + id);
            active_ = std::move(id);
        }

        [[nodiscard]] std::string active_key_id() const override { return active_; }

        [[nodiscard]] std::optional<key_bytes> lookup(std::string_view key_id) const override
        {
            auto it = keys_.find(std::string(key_id));
            if (it == keys_.end()) return std::nullopt;
            return it->second;
        }

    private:
        std::unordered_map<std::string, key_bytes> keys_;
        std::string                                active_;
    };

    // ── SHA-256 hex digest ────────────────────────────────────────────────────
    [[nodiscard]] inline std::string sha256_hex(std::string_view data)
    {
        std::array<std::uint8_t, 32> digest{};
        unsigned int out_len = 0;
        if (EVP_Digest(data.data(), data.size(), digest.data(), &out_len, EVP_sha256(), nullptr) != 1 ||
            out_len != digest.size())
            throw crypto_error("orm::crypto: SHA-256 digest failed");
        return crypto_detail::to_hex(digest);
    }

    // ── HKDF-SHA256 subkey derivation ─────────────────────────────────────────
    [[nodiscard]] inline key_bytes derive_subkey(const key_bytes& master, std::string_view info)
    {
        crypto_detail::KdfPtr kdf{EVP_KDF_fetch(nullptr, "HKDF", nullptr)};
        if (!kdf) throw crypto_error("orm::crypto: EVP_KDF_fetch(HKDF) failed");
        crypto_detail::KdfCtxPtr ctx{EVP_KDF_CTX_new(kdf.get())};
        if (!ctx) throw crypto_error("orm::crypto: EVP_KDF_CTX_new failed");

        char digest_name[] = "SHA256";
        std::vector<std::uint8_t> info_buf(info.begin(), info.end());
        OSSL_PARAM params[] = {
            OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest_name, 0),
            OSSL_PARAM_construct_octet_string(
                OSSL_KDF_PARAM_KEY, const_cast<std::uint8_t*>(master.data()), master.size()),
            OSSL_PARAM_construct_octet_string(
                OSSL_KDF_PARAM_INFO, info_buf.data(), info_buf.size()),
            OSSL_PARAM_construct_end(),
        };

        key_bytes out{};
        if (EVP_KDF_derive(ctx.get(), out.data(), out.size(), params) != 1)
            throw crypto_error("orm::crypto: HKDF derivation failed");
        return out;
    }

    // ── Domain-separated AAD ──────────────────────────────────────────────────
    [[nodiscard]] inline std::string make_aad(std::string_view table_name,
                                              std::string_view column_name,
                                              std::string_view tenant_id = {})
    {
        std::string out;
        out.reserve(table_name.size() + column_name.size() + tenant_id.size() + 2);
        out.append(table_name);
        out.push_back('|');
        out.append(column_name);
        out.push_back('|');
        out.append(tenant_id);
        return out;
    }

    // ── AES-256-GCM AEAD encrypt / decrypt ────────────────────────────────────
    inline constexpr std::size_t kGcmNonceBytes = 12;
    inline constexpr std::size_t kGcmTagBytes   = 16;

    [[nodiscard]] inline std::string aead_encrypt(const key_bytes& master_key,
                                                  std::string_view key_id,
                                                  std::string_view plaintext,
                                                  std::string_view aad)
    {
        if (!crypto_detail::valid_key_id(key_id))
            throw crypto_error("orm::crypto: invalid key id");
        const key_bytes subkey = derive_subkey(master_key, "orm-aead-v1");

        std::array<std::uint8_t, kGcmNonceBytes> nonce{};
        if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1)
            throw crypto_error("orm::crypto: CSPRNG nonce generation failed");

        crypto_detail::CipherCtxPtr ctx{EVP_CIPHER_CTX_new()};
        if (!ctx) throw crypto_error("orm::crypto: EVP_CIPHER_CTX_new failed");
        if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1)
            throw crypto_error("orm::crypto: AES-256-GCM init failed");
        if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                                static_cast<int>(nonce.size()), nullptr) != 1)
            throw crypto_error("orm::crypto: GCM IV length failed");
        if (EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, subkey.data(), nonce.data()) != 1)
            throw crypto_error("orm::crypto: GCM key/nonce init failed");

        int len = 0;
        if (!aad.empty() &&
            EVP_EncryptUpdate(ctx.get(), nullptr, &len,
                              reinterpret_cast<const unsigned char*>(aad.data()),
                              static_cast<int>(aad.size())) != 1)
            throw crypto_error("orm::crypto: GCM AAD update failed");

        std::vector<std::uint8_t> buf(kGcmNonceBytes + plaintext.size() + kGcmTagBytes);
        std::copy(nonce.begin(), nonce.end(), buf.begin());
        int ct_len = 0;
        if (!plaintext.empty() &&
            EVP_EncryptUpdate(ctx.get(), buf.data() + kGcmNonceBytes, &ct_len,
                              reinterpret_cast<const unsigned char*>(plaintext.data()),
                              static_cast<int>(plaintext.size())) != 1)
            throw crypto_error("orm::crypto: GCM encrypt failed");

        int fin_len = 0;
        if (EVP_EncryptFinal_ex(ctx.get(), buf.data() + kGcmNonceBytes + ct_len, &fin_len) != 1)
            throw crypto_error("orm::crypto: GCM finalize failed");
        const std::size_t total_ct = static_cast<std::size_t>(ct_len + fin_len);
        buf.resize(kGcmNonceBytes + total_ct + kGcmTagBytes);

        if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG,
                                static_cast<int>(kGcmTagBytes),
                                buf.data() + kGcmNonceBytes + total_ct) != 1)
            throw crypto_error("orm::crypto: GCM get tag failed");

        return "v1:" + std::string(key_id) + ":" + crypto_detail::base64_encode(buf);
    }

    [[nodiscard]] inline std::string aead_decrypt(const KeyProvider& keyring,
                                                  std::string_view envelope,
                                                  std::string_view aad)
    {
        if (envelope.size() < 5 || envelope.substr(0, 3) != "v1:")
            throw crypto_error("orm::crypto: invalid envelope prefix");
        const std::size_t sep = envelope.find(':', 3);
        if (sep == std::string_view::npos)
            throw crypto_error("orm::crypto: missing key id separator");
        const std::string_view key_id = envelope.substr(3, sep - 3);
        if (!crypto_detail::valid_key_id(key_id))
            throw crypto_error("orm::crypto: invalid envelope key id");
        const auto master_key = keyring.lookup(key_id);
        if (!master_key)
            throw crypto_error("orm::crypto: unknown key id in envelope: " + std::string(key_id));
        const key_bytes subkey = derive_subkey(*master_key, "orm-aead-v1");

        const std::vector<std::uint8_t> raw = crypto_detail::base64_decode(envelope.substr(sep + 1));
        if (raw.size() < kGcmNonceBytes + kGcmTagBytes)
            throw crypto_error("orm::crypto: truncated ciphertext envelope");

        const std::uint8_t* nonce = raw.data();
        const std::uint8_t* ct    = raw.data() + kGcmNonceBytes;
        const std::size_t   ct_sz = raw.size() - kGcmNonceBytes - kGcmTagBytes;
        const std::uint8_t* tag   = raw.data() + kGcmNonceBytes + ct_sz;

        crypto_detail::CipherCtxPtr ctx{EVP_CIPHER_CTX_new()};
        if (!ctx) throw crypto_error("orm::crypto: EVP_CIPHER_CTX_new failed");
        if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1)
            throw crypto_error("orm::crypto: GCM decrypt init failed");
        if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN,
                                static_cast<int>(kGcmNonceBytes), nullptr) != 1)
            throw crypto_error("orm::crypto: GCM IV length failed");
        if (EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, subkey.data(), nonce) != 1)
            throw crypto_error("orm::crypto: GCM key/nonce init failed");

        int len = 0;
        if (!aad.empty() &&
            EVP_DecryptUpdate(ctx.get(), nullptr, &len,
                              reinterpret_cast<const unsigned char*>(aad.data()),
                              static_cast<int>(aad.size())) != 1)
            throw crypto_error("orm::crypto: GCM AAD update failed");

        std::string plain(ct_sz, '\0');
        int pt_len = 0;
        if (ct_sz > 0 &&
            EVP_DecryptUpdate(ctx.get(), reinterpret_cast<unsigned char*>(plain.data()),
                              &pt_len, ct, static_cast<int>(ct_sz)) != 1)
            throw crypto_error("orm::crypto: GCM decrypt update failed");

        if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG,
                                static_cast<int>(kGcmTagBytes),
                                const_cast<std::uint8_t*>(tag)) != 1)
            throw crypto_error("orm::crypto: GCM set tag failed");

        int fin_len = 0;
        if (EVP_DecryptFinal_ex(ctx.get(),
                                reinterpret_cast<unsigned char*>(plain.data()) + pt_len,
                                &fin_len) != 1)
            throw crypto_error("orm::crypto: authentication tag or AAD mismatch");

        plain.resize(static_cast<std::size_t>(pt_len + fin_len));
        return plain;
    }

    // ── Blind index: HKDF-derived HMAC-SHA256 hex ─────────────────────────────
    [[nodiscard]] inline std::string compute_blind_index(const key_bytes& master_key,
                                                         std::string_view domain_ctx,
                                                         std::string_view canonical_value)
    {
        const key_bytes bidx_key = derive_subkey(master_key, "orm-bidx-v1");
        crypto_detail::MacPtr mac{EVP_MAC_fetch(nullptr, "HMAC", nullptr)};
        if (!mac) throw crypto_error("orm::crypto: EVP_MAC_fetch(HMAC) failed");
        crypto_detail::MacCtxPtr ctx{EVP_MAC_CTX_new(mac.get())};
        if (!ctx) throw crypto_error("orm::crypto: EVP_MAC_CTX_new failed");

        char digest_name[] = "SHA256";
        OSSL_PARAM params[] = {
            OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, 0),
            OSSL_PARAM_construct_end(),
        };
        if (EVP_MAC_init(ctx.get(), bidx_key.data(), bidx_key.size(), params) != 1)
            throw crypto_error("orm::crypto: HMAC init failed");
        if (EVP_MAC_update(ctx.get(),
                           reinterpret_cast<const unsigned char*>(domain_ctx.data()),
                           domain_ctx.size()) != 1)
            throw crypto_error("orm::crypto: HMAC update domain failed");
        const unsigned char sep = '|';
        if (EVP_MAC_update(ctx.get(), &sep, 1) != 1)
            throw crypto_error("orm::crypto: HMAC update sep failed");
        if (!canonical_value.empty() &&
            EVP_MAC_update(ctx.get(),
                           reinterpret_cast<const unsigned char*>(canonical_value.data()),
                           canonical_value.size()) != 1)
            throw crypto_error("orm::crypto: HMAC update value failed");

        std::array<std::uint8_t, 32> out{};
        std::size_t out_len = 0;
        if (EVP_MAC_final(ctx.get(), out.data(), &out_len, out.size()) != 1 || out_len != out.size())
            throw crypto_error("orm::crypto: HMAC finalize failed");
        return crypto_detail::to_hex(out);
    }

    // ── Algorithm-agile signing / verification helpers (used by Layer 4) ──────
    // NIST Dec 30, 2026 accelerated transition timelines:
    //   - ML-DSA-65 (FIPS 204): default on OpenSSL >= 3.5.0.
    //   - Ed448: interim bridge acceptable through 2028 on OpenSSL < 3.5.0.
    //   - Ed25519: deprecated, disallowed for new signatures after 2027-12-31;
    //     retained strictly for legacy verification and ablation baselines.
#if OPENSSL_VERSION_NUMBER >= 0x30500000L
    inline constexpr bool kHasMlDsa65 = true;
#else
    inline constexpr bool kHasMlDsa65 = false;
#endif

    enum class sig_alg
    {
        ml_dsa_65,
        ed448,
        ed25519
    };

    [[nodiscard]] inline constexpr std::string_view sig_alg_name(sig_alg alg) noexcept
    {
        switch (alg)
        {
            case sig_alg::ml_dsa_65: return "ML-DSA-65";
            case sig_alg::ed448:     return "Ed448";
            case sig_alg::ed25519:   return "Ed25519";
        }
        return "UNKNOWN";
    }

    [[nodiscard]] inline constexpr const char* ossl_sig_alg_name(sig_alg alg) noexcept
    {
        switch (alg)
        {
            case sig_alg::ml_dsa_65: return "ML-DSA-65";
            case sig_alg::ed448:     return "ED448";
            case sig_alg::ed25519:   return "ED25519";
        }
        return "";
    }

    [[nodiscard]] inline std::optional<sig_alg> parse_sig_alg(std::string_view s) noexcept
    {
        if (s == "ML-DSA-65") return sig_alg::ml_dsa_65;
        if (s == "Ed448")     return sig_alg::ed448;
        if (s == "Ed25519")   return sig_alg::ed25519;
        return std::nullopt;
    }

    [[nodiscard]] inline constexpr bool is_pqc_sig_alg(sig_alg alg) noexcept
    {
        return alg == sig_alg::ml_dsa_65;
    }

    [[nodiscard]] inline constexpr sig_alg default_sig_alg() noexcept
    {
        return kHasMlDsa65 ? sig_alg::ml_dsa_65 : sig_alg::ed448;
    }

    struct SigningKeypair
    {
        sig_alg     alg = default_sig_alg();
        std::string private_pem;
        std::string public_pem;
    };

    [[nodiscard]] inline SigningKeypair generate_signing_keypair(sig_alg alg = default_sig_alg())
    {
        if (alg == sig_alg::ml_dsa_65 && !kHasMlDsa65)
            throw crypto_error("orm::crypto: ML-DSA-65 requires OpenSSL >= 3.5.0");

        crypto_detail::PkeyPtr pkey{EVP_PKEY_Q_keygen(nullptr, nullptr, ossl_sig_alg_name(alg))};
        if (!pkey)
            throw crypto_error(std::string("orm::crypto: keygen failed for ") +
                               std::string(sig_alg_name(alg)));

        crypto_detail::BioPtr priv_bio{BIO_new(BIO_s_mem())};
        crypto_detail::BioPtr pub_bio{BIO_new(BIO_s_mem())};
        if (!priv_bio || !pub_bio ||
            !PEM_write_bio_PrivateKey(priv_bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr) ||
            !PEM_write_bio_PUBKEY(pub_bio.get(), pkey.get()))
            throw crypto_error(std::string("orm::crypto: PEM export failed for ") +
                               std::string(sig_alg_name(alg)));

        auto drain = [](BIO* b) {
            BUF_MEM* mem = nullptr;
            BIO_get_mem_ptr(b, &mem);
            return std::string(mem->data, mem->length);
        };
        return {alg, drain(priv_bio.get()), drain(pub_bio.get())};
    }

    [[nodiscard]] inline std::string sign_b64(sig_alg alg,
                                              std::string_view private_pem,
                                              std::string_view message)
    {
        if (alg == sig_alg::ml_dsa_65 && !kHasMlDsa65)
            throw crypto_error("orm::crypto: ML-DSA-65 requires OpenSSL >= 3.5.0");

        crypto_detail::BioPtr bio{BIO_new_mem_buf(private_pem.data(), static_cast<int>(private_pem.size()))};
        crypto_detail::PkeyPtr pkey{PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr)};
        if (!pkey)
            throw crypto_error(std::string("orm::crypto: failed to load private key for ") +
                               std::string(sig_alg_name(alg)));
        if (EVP_PKEY_is_a(pkey.get(), ossl_sig_alg_name(alg)) != 1)
            throw crypto_error(std::string("orm::crypto: private key algorithm mismatch for ") +
                               std::string(sig_alg_name(alg)));

        crypto_detail::MdCtxPtr mctx{EVP_MD_CTX_new()};
        if (!mctx || EVP_DigestSignInit_ex(mctx.get(), nullptr, nullptr, nullptr, nullptr, pkey.get(), nullptr) != 1)
            throw crypto_error(std::string("orm::crypto: sign init failed for ") +
                               std::string(sig_alg_name(alg)));
        std::size_t sig_len = 0;
        if (EVP_DigestSign(mctx.get(), nullptr, &sig_len,
                           reinterpret_cast<const unsigned char*>(message.data()),
                           message.size()) != 1)
            throw crypto_error(std::string("orm::crypto: sign size failed for ") +
                               std::string(sig_alg_name(alg)));
        std::vector<std::uint8_t> sig(sig_len);
        if (EVP_DigestSign(mctx.get(), sig.data(), &sig_len,
                           reinterpret_cast<const unsigned char*>(message.data()),
                           message.size()) != 1)
            throw crypto_error(std::string("orm::crypto: sign failed for ") +
                               std::string(sig_alg_name(alg)));
        sig.resize(sig_len);
        return crypto_detail::base64_encode(sig);
    }

    [[nodiscard]] inline bool verify_b64(sig_alg alg,
                                         std::string_view public_pem,
                                         std::string_view message,
                                         std::string_view sig_b64) noexcept
    {
        if (alg == sig_alg::ml_dsa_65 && !kHasMlDsa65)
            return false;
        try
        {
            const std::vector<std::uint8_t> sig = crypto_detail::base64_decode(sig_b64);
            crypto_detail::BioPtr bio{BIO_new_mem_buf(public_pem.data(), static_cast<int>(public_pem.size()))};
            if (!bio) return false;
            crypto_detail::PkeyPtr pkey{PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr)};
            if (!pkey) return false;
            // Enforce exact key type match to block algorithm confusion.
            if (EVP_PKEY_is_a(pkey.get(), ossl_sig_alg_name(alg)) != 1) return false;

            crypto_detail::MdCtxPtr mctx{EVP_MD_CTX_new()};
            if (!mctx || EVP_DigestVerifyInit_ex(mctx.get(), nullptr, nullptr, nullptr, nullptr, pkey.get(), nullptr) != 1)
                return false;
            return EVP_DigestVerify(
                       mctx.get(), sig.data(), sig.size(),
                       reinterpret_cast<const unsigned char*>(message.data()),
                       message.size()) == 1;
        }
        catch (...)
        {
            return false;
        }
    }

    // Legacy Ed25519 wrappers retained for backward compatibility and ablation.
    struct Ed25519Keypair
    {
        std::string private_pem;
        std::string public_pem;
    };

    [[nodiscard]] inline Ed25519Keypair generate_ed25519_keypair()
    {
        auto kp = generate_signing_keypair(sig_alg::ed25519);
        return {std::move(kp.private_pem), std::move(kp.public_pem)};
    }

    [[nodiscard]] inline std::string ed25519_sign_b64(std::string_view private_pem,
                                                      std::string_view message)
    {
        return sign_b64(sig_alg::ed25519, private_pem, message);
    }

    [[nodiscard]] inline bool ed25519_verify_b64(std::string_view public_pem,
                                                 std::string_view message,
                                                 std::string_view sig_b64) noexcept
    {
        return verify_b64(sig_alg::ed25519, public_pem, message, sig_b64);
    }

} // namespace orm::security
