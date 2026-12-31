#pragma once
// Layer 4: Tamper-evident forensic audit trail.
//
// Features:
//   - Canonical compile-time query fingerprints derived purely from C++ IR types.
//   - Zero-PII salted parameter digests (SHA-256 over sequence + values).
//   - SHA-256 hash chain (prev_hash -> entry_hash).
//   - Algorithm-agile signing (ML-DSA-65 default on OpenSSL >= 3.5, Ed448
//     bridge on OpenSSL < 3.5, legacy Ed25519 verify-only): per_entry or
//     checkpoint_batched.
//   - External root anchor export to detect tail truncation.
//   - Reusable verifier returning distinct AuditVerifyStatus codes.
#include "ORM/entity/table.hpp"
#include "ORM/query/delete.hpp"
#include "ORM/query/insert.hpp"
#include "ORM/query/select.hpp"
#include "ORM/query/update.hpp"
#include "ORM/security/access_control.hpp"
#include "ORM/security/crypto_primitives.hpp"
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace orm::security {

    enum class audit_signing_mode
    {
        per_entry,
        checkpoint_batched
    };

    enum class AuditVerifyStatus
    {
        ok = 0,
        modified_entry = 10,
        invalid_signature = 11,
        sequence_or_chain_break = 12,
        reordered_entry = 13,
        truncated_tail = 14,
        malformed_json = 15,
        disallowed_algorithm = 16
    };

    struct AuditVerifyOptions
    {
        bool require_pqc_only = false;
        bool allow_legacy_ed25519 = true;
    };

    struct AuditVerifyResult
    {
        AuditVerifyStatus        status = AuditVerifyStatus::ok;
        std::uint64_t            failed_seq = 0;
        std::uint64_t            entries_verified = 0;
        std::string              reason;
        std::vector<std::string> algorithms_seen;
    };

    struct AuditAnchor
    {
        std::uint64_t seq = 0;
        std::string   entry_hash;
        std::string   sig_alg;
        std::string   sig_b64;
    };

    struct AuditEntry
    {
        std::uint64_t seq = 0;
        std::uint64_t ts_ns = 0;
        std::string   backend;
        std::string   op;
        std::string   fingerprint;
        std::string   principal;
        std::string   tenant;
        std::string   mode;
        std::string   sig_alg;
        std::string   param_digest;
        std::string   outcome;
        std::int64_t  rows = 0;
        std::int64_t  duration_us = 0;
        bool          is_checkpoint = false;
        std::string   prev_hash;
        std::string   entry_hash;
        std::string   sig_b64;
    };

    // ── Canonical compile-time query fingerprint ──────────────────────────────
    namespace audit_detail {

        template <typename Operand>
        std::string operand_skel()
        {
            using T = std::remove_cvref_t<Operand>;
            if constexpr (detail::mp_info<T>::is_mp)
                return std::string(detail::mp_info<T>::prop_type::column_name());
            else if constexpr (is_list_placeholder_v<T>)
                return "[?]";
            else if constexpr (is_placeholder_v<T>)
                return "?";
            else if constexpr (std::is_same_v<T, std::nullptr_t>)
                return "NULL";
            else
                return "_";
        }

        template <typename R>
        std::string rule_skel()
        {
            return "_";
        }

        template <typename A, orm::detail::string_literal Op, typename B>
        struct rule_skel_impl
        {
            static std::string build()
            {
                constexpr std::string_view op_sv = static_cast<std::string_view>(Op);
                if constexpr (op_sv == "&&" || op_sv == "||")
                    return "(" + rule_skel_impl<A, "", void>::build() + std::string(op_sv) +
                           rule_skel_impl<B, "", void>::build() + ")";
                else
                    return operand_skel<A>() + std::string(op_sv) + operand_skel<B>();
            }
        };

        template <typename A, orm::detail::string_literal Op, typename B>
        struct rule_skel_impl<Rule<A, Op, B>, "", void> : rule_skel_impl<A, Op, B> {};

        template <typename Tuple>
        std::string field_list_skel()
        {
            std::string out;
            [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                std::size_t i = 0;
                ((out += (i++ > 0 ? "," : "") +
                         std::string(Tuple::template orm_type<Is>::column_name())), ...);
            }(std::make_index_sequence<Tuple::size>{});
            return out;
        }

        template <typename Tuple>
        std::string where_list_skel()
        {
            if constexpr (Tuple::size == 0) return {};
            std::string out;
            [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                std::size_t i = 0;
                ((out += (i++ > 0 ? "&&" : "") +
                         rule_skel_impl<typename Tuple::template orm_type<Is>, "", void>::build()), ...);
            }(std::make_index_sequence<Tuple::size>{});
            return out;
        }

        // Strict minimal JSON string escaping (no external JSON dependency).
        [[nodiscard]] inline std::string json_escape(std::string_view s)
        {
            std::string out;
            out.reserve(s.size() + 4);
            for (unsigned char c : s)
            {
                switch (c)
                {
                    case '"':  out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\b': out += "\\b";  break;
                    case '\f': out += "\\f";  break;
                    case '\n': out += "\\n";  break;
                    case '\r': out += "\\r";  break;
                    case '\t': out += "\\t";  break;
                    default:
                        if (c < 0x20)
                        {
                            static constexpr char kHex[] = "0123456789abcdef";
                            out += "\\u00";
                            out.push_back(kHex[(c >> 4) & 0xFu]);
                            out.push_back(kHex[c & 0xFu]);
                        }
                        else
                        {
                            out.push_back(static_cast<char>(c));
                        }
                }
            }
            return out;
        }

        [[nodiscard]] inline std::string canonical_body(const AuditEntry& e, bool include_sig_alg = true)
        {
            std::ostringstream os;
            os << e.seq << '|' << e.ts_ns << '|' << e.backend << '|' << e.op << '|'
               << e.fingerprint << '|' << e.principal << '|' << e.tenant << '|'
               << e.mode << '|';
            if (include_sig_alg) os << e.sig_alg << '|';
            os << e.param_digest << '|' << e.outcome << '|'
               << e.rows << '|' << e.duration_us << '|' << (e.is_checkpoint ? '1' : '0') << '|'
               << e.prev_hash;
            return os.str();
        }

        [[nodiscard]] inline std::string entry_to_json(const AuditEntry& e)
        {
            std::ostringstream os;
            os << "{\"seq\":" << e.seq
               << ",\"ts_ns\":" << e.ts_ns
               << ",\"backend\":\"" << json_escape(e.backend) << "\""
               << ",\"op\":\"" << json_escape(e.op) << "\""
               << ",\"fingerprint\":\"" << json_escape(e.fingerprint) << "\""
               << ",\"principal\":\"" << json_escape(e.principal) << "\""
               << ",\"tenant\":\"" << json_escape(e.tenant) << "\""
               << ",\"mode\":\"" << json_escape(e.mode) << "\""
               << ",\"sig_alg\":\"" << json_escape(e.sig_alg) << "\""
               << ",\"param_digest\":\"" << json_escape(e.param_digest) << "\""
               << ",\"outcome\":\"" << json_escape(e.outcome) << "\""
               << ",\"rows\":" << e.rows
               << ",\"duration_us\":" << e.duration_us
               << ",\"is_checkpoint\":" << (e.is_checkpoint ? "true" : "false")
               << ",\"prev_hash\":\"" << json_escape(e.prev_hash) << "\""
               << ",\"entry_hash\":\"" << json_escape(e.entry_hash) << "\""
               << ",\"sig_b64\":\"" << json_escape(e.sig_b64) << "\"}";
            return os.str();
        }

        // Strict flat JSON object parser tailored to AuditEntry / AuditAnchor.
        [[nodiscard]] inline bool parse_json_str(std::string_view& in, std::string& out)
        {
            if (in.empty() || in.front() != '"') return false;
            in.remove_prefix(1);
            out.clear();
            while (!in.empty())
            {
                const char c = in.front();
                in.remove_prefix(1);
                if (c == '"') return true;
                if (c == '\\')
                {
                    if (in.empty()) return false;
                    const char esc = in.front();
                    in.remove_prefix(1);
                    switch (esc)
                    {
                        case '"':  out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/':  out.push_back('/'); break;
                        case 'b':  out.push_back('\b'); break;
                        case 'f':  out.push_back('\f'); break;
                        case 'n':  out.push_back('\n'); break;
                        case 'r':  out.push_back('\r'); break;
                        case 't':  out.push_back('\t'); break;
                        default:   return false;
                    }
                }
                else
                {
                    if (static_cast<unsigned char>(c) < 0x20) return false;
                    out.push_back(c);
                }
            }
            return false;
        }

        inline void skip_ws(std::string_view& in) noexcept
        {
            while (!in.empty() && (in.front() == ' ' || in.front() == '\t' ||
                                   in.front() == '\r' || in.front() == '\n'))
                in.remove_prefix(1);
        }

        [[nodiscard]] inline bool parse_entry_json(std::string_view line, AuditEntry& e, bool* saw_sig_alg = nullptr)
        {
            skip_ws(line);
            if (line.empty() || line.front() != '{') return false;
            line.remove_prefix(1);
            std::size_t seen = 0;
            bool has_sig_alg = false;
            while (true)
            {
                skip_ws(line);
                if (line.empty()) return false;
                if (line.front() == '}')
                {
                    line.remove_prefix(1);
                    skip_ws(line);
                    if (!line.empty()) return false;
                    if (seen >= 17 && has_sig_alg)
                    {
                        if (saw_sig_alg) *saw_sig_alg = true;
                        return true;
                    }
                    if (seen == 16 && !has_sig_alg)
                    {
                        e.sig_alg = "Ed25519";
                        if (saw_sig_alg) *saw_sig_alg = false;
                        return true;
                    }
                    return false;
                }
                if (seen > 0)
                {
                    if (line.front() != ',') return false;
                    line.remove_prefix(1);
                    skip_ws(line);
                }
                std::string key;
                if (!parse_json_str(line, key)) return false;
                skip_ws(line);
                if (line.empty() || line.front() != ':') return false;
                line.remove_prefix(1);
                skip_ws(line);

                auto parse_u64 = [&](std::uint64_t& dst) -> bool {
                    std::size_t n = 0;
                    while (n < line.size() && line[n] >= '0' && line[n] <= '9') ++n;
                    if (n == 0) return false;
                    try { dst = std::stoull(std::string(line.substr(0, n))); }
                    catch (...) { return false; }
                    line.remove_prefix(n);
                    return true;
                };
                auto parse_i64 = [&](std::int64_t& dst) -> bool {
                    std::size_t n = 0;
                    if (n < line.size() && line[n] == '-') ++n;
                    const std::size_t start = n;
                    while (n < line.size() && line[n] >= '0' && line[n] <= '9') ++n;
                    if (n == start) return false;
                    try { dst = std::stoll(std::string(line.substr(0, n))); }
                    catch (...) { return false; }
                    line.remove_prefix(n);
                    return true;
                };

                bool ok = false;
                if      (key == "seq")          ok = parse_u64(e.seq);
                else if (key == "ts_ns")        ok = parse_u64(e.ts_ns);
                else if (key == "rows")         ok = parse_i64(e.rows);
                else if (key == "duration_us")  ok = parse_i64(e.duration_us);
                else if (key == "is_checkpoint") {
                    if (line.starts_with("true")) { e.is_checkpoint = true; line.remove_prefix(4); ok = true; }
                    else if (line.starts_with("false")) { e.is_checkpoint = false; line.remove_prefix(5); ok = true; }
                }
                else if (key == "backend")      ok = parse_json_str(line, e.backend);
                else if (key == "op")           ok = parse_json_str(line, e.op);
                else if (key == "fingerprint")  ok = parse_json_str(line, e.fingerprint);
                else if (key == "principal")    ok = parse_json_str(line, e.principal);
                else if (key == "tenant")       ok = parse_json_str(line, e.tenant);
                else if (key == "mode")         ok = parse_json_str(line, e.mode);
                else if (key == "sig_alg")      { ok = parse_json_str(line, e.sig_alg); has_sig_alg = ok; }
                else if (key == "param_digest") ok = parse_json_str(line, e.param_digest);
                else if (key == "outcome")      ok = parse_json_str(line, e.outcome);
                else if (key == "prev_hash")    ok = parse_json_str(line, e.prev_hash);
                else if (key == "entry_hash")   ok = parse_json_str(line, e.entry_hash);
                else if (key == "sig_b64")      ok = parse_json_str(line, e.sig_b64);
                else return false;
                if (!ok) return false;
                ++seen;
            }
        }

        [[nodiscard]] inline bool parse_anchor_json(std::string_view line, AuditAnchor& a)
        {
            skip_ws(line);
            if (line.empty() || line.front() != '{') return false;
            line.remove_prefix(1);
            std::size_t seen = 0;
            bool has_sig_alg = false;
            while (true)
            {
                skip_ws(line);
                if (line.empty()) return false;
                if (line.front() == '}')
                {
                    line.remove_prefix(1);
                    skip_ws(line);
                    if (!line.empty()) return false;
                    if (seen == 4 && has_sig_alg) return true;
                    if (seen == 3 && !has_sig_alg)
                    {
                        a.sig_alg = "Ed25519";
                        return true;
                    }
                    return false;
                }
                if (seen > 0)
                {
                    if (line.front() != ',') return false;
                    line.remove_prefix(1);
                    skip_ws(line);
                }
                std::string key;
                if (!parse_json_str(line, key)) return false;
                skip_ws(line);
                if (line.empty() || line.front() != ':') return false;
                line.remove_prefix(1);
                skip_ws(line);
                if (key == "seq")
                {
                    std::size_t n = 0;
                    while (n < line.size() && line[n] >= '0' && line[n] <= '9') ++n;
                    if (n == 0) return false;
                    try { a.seq = std::stoull(std::string(line.substr(0, n))); }
                    catch (...) { return false; }
                    line.remove_prefix(n);
                }
                else if (key == "entry_hash")
                {
                    if (!parse_json_str(line, a.entry_hash)) return false;
                }
                else if (key == "sig_alg")
                {
                    if (!parse_json_str(line, a.sig_alg)) return false;
                    has_sig_alg = true;
                }
                else if (key == "sig_b64")
                {
                    if (!parse_json_str(line, a.sig_b64)) return false;
                }
                else return false;
                ++seen;
            }
        }

        inline std::string serialize_one_param(const std::string& s) { return s; }
        inline std::string serialize_one_param(std::string_view s) { return std::string(s); }
        inline std::string serialize_one_param(const char* s) { return s ? std::string(s) : std::string{}; }
        inline std::string serialize_one_param(bool v) { return v ? "1" : "0"; }
        template <typename T>
            requires std::is_arithmetic_v<T>
        inline std::string serialize_one_param(T v) { return std::to_string(v); }
        template <typename T>
        inline std::string serialize_one_param(const std::vector<T>& vec)
        {
            std::string out = "[";
            for (std::size_t i = 0; i < vec.size(); ++i)
            {
                if (i > 0) out.push_back(',');
                out += serialize_one_param(vec[i]);
            }
            out.push_back(']');
            return out;
        }
        template <typename T>
            requires requires(const T& x) { { x.wire() } -> std::convertible_to<std::string_view>; }
        inline std::string serialize_one_param(const T& x) { return std::string(x.wire()); }

    } // namespace audit_detail

    // ── Compile-time query metadata helpers ───────────────────────────────────
    template <typename Query>
    [[nodiscard]] std::string query_op_name()
    {
        using Q = std::remove_cvref_t<Query>;
        if constexpr (is_select_query<Q>) return "SELECT";
        else if constexpr (is_insert_query<Q>) return "INSERT";
        else if constexpr (is_update_query<Q>) return "UPDATE";
        else if constexpr (is_delete_query<Q>) return "DELETE";
        else return "DDL";
    }

    template <typename Query>
    [[nodiscard]] std::string query_fingerprint()
    {
        using Q = std::remove_cvref_t<Query>;
        using Entity = detail::primary_entity_t<Q>;
        const std::string tname(orm::table_name<Entity>());
        if constexpr (is_select_query<Q>)
        {
            std::string fp = "SELECT:" + tname + "[" +
                             audit_detail::field_list_skel<typename Q::response_type>() + "]";
            const std::string w = audit_detail::where_list_skel<decltype(std::declval<Q>().where_clauses())>();
            if (!w.empty()) fp += ":WHERE(" + w + ")";
            return fp;
        }
        else if constexpr (is_insert_query<Q>)
        {
            return "INSERT:" + tname + "[" +
                   audit_detail::field_list_skel<typename Q::properties>() + "]";
        }
        else if constexpr (is_update_query<Q>)
        {
            std::string fp = "UPDATE:" + tname;
            const std::string w = audit_detail::where_list_skel<decltype(std::declval<Q>().wheres())>();
            if (!w.empty()) fp += ":WHERE(" + w + ")";
            return fp;
        }
        else if constexpr (is_delete_query<Q>)
        {
            std::string fp = "DELETE:" + tname;
            const std::string w = audit_detail::where_list_skel<decltype(std::declval<Q>().wheres())>();
            if (!w.empty()) fp += ":WHERE(" + w + ")";
            return fp;
        }
        return "UNKNOWN:" + tname;
    }

    template <typename... Params>
    [[nodiscard]] std::string hash_params(std::uint64_t seq, const Params&... params)
    {
        std::string buf = "orm-param-v1|" + std::to_string(seq);
        ((buf.push_back('|'), buf += audit_detail::serialize_one_param(params)), ...);
        return sha256_hex(buf);
    }

    // ── Audit sinks ───────────────────────────────────────────────────────────
    class AuditSink
    {
    public:
        virtual ~AuditSink() = default;
        virtual void write_line(const std::string& json_line) = 0;
        virtual void flush() {}
    };

    class MemoryAuditSink final : public AuditSink
    {
    public:
        void write_line(const std::string& json_line) override { lines_.push_back(json_line); }
        [[nodiscard]] const std::vector<std::string>& lines() const noexcept { return lines_; }
        [[nodiscard]] std::string to_jsonl() const
        {
            std::string out;
            for (const auto& l : lines_) { out += l; out.push_back('\n'); }
            return out;
        }
    private:
        std::vector<std::string> lines_;
    };

    class JsonlAuditSink final : public AuditSink
    {
    public:
        explicit JsonlAuditSink(const std::string& path)
            : out_(path, std::ios::binary | std::ios::app)
        {
            if (!out_) throw crypto_error("orm::audit: cannot open audit log for append: " + path);
        }
        void write_line(const std::string& json_line) override
        {
            out_ << json_line << '\n';
        }
        void flush() override { out_.flush(); }
    private:
        std::ofstream out_;
    };

    // ── AuditLogger ───────────────────────────────────────────────────────────
    class AuditLogger
    {
    public:
        AuditLogger(std::shared_ptr<AuditSink> sink,
                    std::string private_pem,
                    audit_signing_mode mode = audit_signing_mode::checkpoint_batched,
                    std::uint64_t checkpoint_interval = 64,
                    sig_alg alg = default_sig_alg())
            : sink_(std::move(sink)),
              priv_pem_(std::move(private_pem)),
              alg_(alg),
              mode_(mode),
              checkpoint_interval_(checkpoint_interval == 0 ? 1 : checkpoint_interval),
              prev_hash_(64, '0') {}

        [[nodiscard]] std::uint64_t next_seq() const noexcept { return seq_; }
        [[nodiscard]] sig_alg algorithm() const noexcept { return alg_; }

        AuditEntry append(AuditEntry e)
        {
            std::lock_guard<std::mutex> lk(mu_);
            e.seq = seq_;
            e.ts_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            e.mode = (mode_ == audit_signing_mode::per_entry) ? "per_entry" : "checkpoint_batched";
            e.sig_alg = std::string(sig_alg_name(alg_));
            e.prev_hash = prev_hash_;
            const bool should_sign = (mode_ == audit_signing_mode::per_entry) ||
                                     e.is_checkpoint ||
                                     (((seq_ + 1) % checkpoint_interval_) == 0);
            if (should_sign) e.is_checkpoint = true;
            e.entry_hash = sha256_hex(audit_detail::canonical_body(e, true));
            if (should_sign)
                e.sig_b64 = sign_b64(alg_, priv_pem_, e.entry_hash);
            sink_->write_line(audit_detail::entry_to_json(e));
            if (should_sign) sink_->flush();

            prev_hash_ = e.entry_hash;
            last_entry_ = e;
            ++seq_;
            return e;
        }

        // Emits a signed checkpoint anchor at the current tail (defeats truncation).
        AuditAnchor write_anchor(const std::string& path = {})
        {
            AuditEntry tip;
            {
                std::lock_guard<std::mutex> lk(mu_);
                tip = last_entry_;
            }
            if (tip.sig_b64.empty())
            {
                AuditEntry cp;
                cp.backend = tip.backend;
                cp.op = "CHECKPOINT";
                cp.fingerprint = "CHECKPOINT";
                cp.principal = "system";
                cp.outcome = "OK";
                cp.param_digest = sha256_hex("checkpoint");
                cp.is_checkpoint = true;
                tip = append(std::move(cp));
            }
            AuditAnchor a{tip.seq, tip.entry_hash, tip.sig_alg, tip.sig_b64};
            if (!path.empty())
            {
                std::ofstream out(path, std::ios::binary | std::ios::trunc);
                out << "{\"seq\":" << a.seq
                    << ",\"entry_hash\":\"" << audit_detail::json_escape(a.entry_hash) << "\""
                    << ",\"sig_alg\":\"" << audit_detail::json_escape(a.sig_alg) << "\""
                    << ",\"sig_b64\":\"" << audit_detail::json_escape(a.sig_b64) << "\"}\n";
            }
            return a;
        }

    private:
        std::mutex                 mu_;
        std::shared_ptr<AuditSink> sink_;
        std::string                priv_pem_;
        sig_alg                    alg_;
        audit_signing_mode         mode_;
        std::uint64_t              checkpoint_interval_;
        std::uint64_t              seq_ = 0;
        std::string                prev_hash_;
        AuditEntry                 last_entry_;
    };

    // ── Offline / programmatic verifier ───────────────────────────────────────
    [[nodiscard]] inline AuditVerifyResult verify_audit_log(
        std::istream& jsonl,
        std::string_view public_pem,
        std::optional<AuditAnchor> anchor = std::nullopt,
        AuditVerifyOptions opts = {})
    {
        AuditVerifyResult res;
        std::string expected_prev(64, '0');
        std::uint64_t expected_seq = 0;
        std::string line;
        std::string last_hash;
        std::uint64_t last_seq = 0;
        bool saw_any = false;

        auto record_alg = [&](const std::string& name) {
            for (const auto& existing : res.algorithms_seen)
                if (existing == name) return;
            res.algorithms_seen.push_back(name);
        };

        auto check_alg_policy = [&](std::string_view alg_str, std::uint64_t seq, std::optional<sig_alg>& out_alg) -> bool {
            const auto parsed = parse_sig_alg(alg_str);
            if (!parsed)
            {
                res.status = AuditVerifyStatus::disallowed_algorithm;
                res.failed_seq = seq;
                res.reason = "unknown signature algorithm '" + std::string(alg_str) + "'";
                return false;
            }
            if (opts.require_pqc_only && !is_pqc_sig_alg(*parsed))
            {
                res.status = AuditVerifyStatus::disallowed_algorithm;
                res.failed_seq = seq;
                res.reason = "algorithm '" + std::string(alg_str) + "' rejected by pqc-only policy";
                return false;
            }
            if (!opts.allow_legacy_ed25519 && *parsed == sig_alg::ed25519)
            {
                res.status = AuditVerifyStatus::disallowed_algorithm;
                res.failed_seq = seq;
                res.reason = "legacy Ed25519 signature rejected by verifier policy";
                return false;
            }
            out_alg = *parsed;
            return true;
        };

        while (std::getline(jsonl, line))
        {
            if (line.empty() || line == "\r") continue;
            AuditEntry e;
            bool saw_sig_alg = false;
            if (!audit_detail::parse_entry_json(line, e, &saw_sig_alg))
            {
                res.status = AuditVerifyStatus::malformed_json;
                res.failed_seq = expected_seq;
                res.reason = "malformed JSONL entry at expected seq " + std::to_string(expected_seq);
                return res;
            }
            saw_any = true;

            if (e.seq != expected_seq)
            {
                if (e.seq < expected_seq)
                    res.status = AuditVerifyStatus::reordered_entry;
                else
                    res.status = AuditVerifyStatus::sequence_or_chain_break;
                res.failed_seq = e.seq;
                res.reason = "expected seq " + std::to_string(expected_seq) +
                             ", got " + std::to_string(e.seq);
                return res;
            }
            if (e.prev_hash != expected_prev)
            {
                res.status = AuditVerifyStatus::sequence_or_chain_break;
                res.failed_seq = e.seq;
                res.reason = "prev_hash mismatch at seq " + std::to_string(e.seq);
                return res;
            }

            std::optional<sig_alg> entry_alg;
            if (!check_alg_policy(e.sig_alg, e.seq, entry_alg))
                return res;

            const std::string recomputed = sha256_hex(audit_detail::canonical_body(e, saw_sig_alg));
            if (recomputed != e.entry_hash)
            {
                res.status = AuditVerifyStatus::modified_entry;
                res.failed_seq = e.seq;
                res.reason = "entry_hash mismatch at seq " + std::to_string(e.seq);
                return res;
            }

            if (e.mode == "per_entry" || e.is_checkpoint || !e.sig_b64.empty())
            {
                if (e.sig_b64.empty() || !verify_b64(*entry_alg, public_pem, e.entry_hash, e.sig_b64))
                {
                    res.status = AuditVerifyStatus::invalid_signature;
                    res.failed_seq = e.seq;
                    res.reason = std::string(sig_alg_name(*entry_alg)) +
                                 " signature verification failed at seq " + std::to_string(e.seq);
                    return res;
                }
                record_alg(std::string(sig_alg_name(*entry_alg)));
            }

            expected_prev = e.entry_hash;
            last_hash = e.entry_hash;
            last_seq = e.seq;
            ++expected_seq;
            ++res.entries_verified;
        }

        if (anchor.has_value())
        {
            std::optional<sig_alg> anchor_alg;
            if (!check_alg_policy(anchor->sig_alg, anchor->seq, anchor_alg))
                return res;
            if (!verify_b64(*anchor_alg, public_pem, anchor->entry_hash, anchor->sig_b64))
            {
                res.status = AuditVerifyStatus::invalid_signature;
                res.failed_seq = anchor->seq;
                res.reason = "anchor " + std::string(sig_alg_name(*anchor_alg)) + " signature invalid";
                return res;
            }
            record_alg(std::string(sig_alg_name(*anchor_alg)));
            if (!saw_any || last_seq < anchor->seq)
            {
                res.status = AuditVerifyStatus::truncated_tail;
                res.failed_seq = anchor->seq;
                res.reason = "ledger truncated before anchored seq " + std::to_string(anchor->seq);
                return res;
            }
            if (last_seq == anchor->seq && last_hash != anchor->entry_hash)
            {
                res.status = AuditVerifyStatus::modified_entry;
                res.failed_seq = anchor->seq;
                res.reason = "ledger tip hash differs from anchor";
                return res;
            }
        }

        return res;
    }

} // namespace orm::security
