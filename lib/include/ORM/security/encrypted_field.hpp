#pragma once
// Layer 3: Type-level wrappers for encrypted<T> and blind_index<T> columns,
// plus compile-time rejection of invalid/leaky predicates on ciphertext.
#include "ORM/connector/param_check.hpp"
#include "ORM/query/delete.hpp"
#include "ORM/query/field.hpp"
#include "ORM/query/insert.hpp"
#include "ORM/query/join_rule.hpp"
#include "ORM/query/rules.hpp"
#include "ORM/query/select.hpp"
#include "ORM/query/update.hpp"
#include "ORM/security/access_control.hpp"
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace orm {

    // Stores a UTF-8 AEAD envelope (`v1:<key_id>:<b64>`) on the wire and carries
    // plaintext_type statically so crypto_db can encrypt/decrypt transparently.
    template <typename T>
    struct encrypted
    {
        using plaintext_type = T;
        std::string wire_{};
        T           plaintext_{};
        bool        decrypted_{false};

        encrypted() = default;
        explicit encrypted(std::string wire) : wire_(std::move(wire)) {}

        [[nodiscard]] const std::string& wire() const noexcept { return wire_; }
        [[nodiscard]] bool is_decrypted() const noexcept { return decrypted_; }
        [[nodiscard]] const T& get() const noexcept { return plaintext_; }
        [[nodiscard]] T& get() noexcept { return plaintext_; }

        bool operator==(const encrypted& o) const noexcept { return wire_ == o.wire_; }
    };

    // Stores a keyed HMAC-SHA256 hex blind index for exact equality / IN lookups
    // without revealing plaintext or ciphertext order.
    template <typename T>
    struct blind_index
    {
        using plaintext_type = T;
        std::string wire_{};

        blind_index() = default;
        explicit blind_index(std::string wire) : wire_(std::move(wire)) {}

        [[nodiscard]] const std::string& wire() const noexcept { return wire_; }
        bool operator==(const blind_index& o) const noexcept { return wire_ == o.wire_; }
    };

    template <typename T>
    struct is_encrypted_trait : std::false_type {};
    template <typename T>
    struct is_encrypted_trait<encrypted<T>> : std::true_type {};
    template <typename T>
    inline constexpr bool is_encrypted_v = is_encrypted_trait<std::remove_cvref_t<T>>::value;

    template <typename T>
    struct is_blind_index_trait : std::false_type {};
    template <typename T>
    struct is_blind_index_trait<blind_index<T>> : std::true_type {};
    template <typename T>
    inline constexpr bool is_blind_index_v = is_blind_index_trait<std::remove_cvref_t<T>>::value;

    template <typename T>
    inline constexpr bool is_crypto_wire_v = is_encrypted_v<T> || is_blind_index_v<T>;

    // Allow comparing Placeholder<T> against blind_index<T> / encrypted<T> at
    // rule-construction time so check_crypto_predicates can emit a precise
    // security static_assert (or allow equality for blind_index<T>).
    namespace detail {
        template <typename T>
        struct scalar_wire_compat
        {
            using type = T;
        };
        template <typename T>
        struct scalar_wire_compat<encrypted<T>>
        {
            using type = T;
        };
        template <typename T>
        struct scalar_wire_compat<blind_index<T>>
        {
            using type = T;
        };
    } // namespace detail

} // namespace orm

namespace orm::security {

    namespace crypto_meta {

        template <typename T>
        [[nodiscard]] inline std::string serialize_plain(const T& v)
        {
            using D = std::remove_cvref_t<T>;
            if constexpr (std::is_same_v<D, std::string>)
                return v;
            else if constexpr (std::is_same_v<D, const char*> || std::is_same_v<D, char*>)
                return std::string(v);
            else if constexpr (std::is_same_v<D, bool>)
                return v ? "1" : "0";
            else if constexpr (std::is_arithmetic_v<D>)
                return std::to_string(v);
            else
                return std::string(v);
        }

        template <typename T>
        [[nodiscard]] inline T deserialize_plain(const std::string& s)
        {
            using D = std::remove_cvref_t<T>;
            if constexpr (std::is_same_v<D, std::string>)
                return s;
            else if constexpr (std::is_same_v<D, bool>)
                return s == "1" || s == "true";
            else if constexpr (std::is_same_v<D, double>)
                return std::stod(s);
            else if constexpr (std::is_same_v<D, float>)
                return std::stof(s);
            else if constexpr (std::is_integral_v<D>)
                return static_cast<D>(std::stoll(s));
            else
                return D{};
        }

        template <typename Operand>
        consteval bool is_encrypted_operand() noexcept
        {
            using T = std::remove_cvref_t<Operand>;
            if constexpr (detail::mp_info<T>::is_mp)
            {
                using Prop = typename detail::mp_info<T>::prop_type;
                if constexpr (requires { typename Prop::value_type; })
                    return is_encrypted_v<typename Prop::value_type>;
            }
            return false;
        }

        template <typename Operand>
        consteval bool is_blind_index_operand() noexcept
        {
            using T = std::remove_cvref_t<Operand>;
            if constexpr (detail::mp_info<T>::is_mp)
            {
                using Prop = typename detail::mp_info<T>::prop_type;
                if constexpr (requires { typename Prop::value_type; })
                    return is_blind_index_v<typename Prop::value_type>;
            }
            return false;
        }

        consteval bool is_equality_op(std::string_view op) noexcept
        {
            return op == "==" || op == "!=" || op == "IN" || op == "NOT IN";
        }

        template <typename R>
        struct rule_crypto_ok
        {
            static constexpr bool no_encrypted = true;
            static constexpr bool bidx_eq_only = true;
        };

        template <typename A, orm::detail::string_literal Op, typename B>
        struct rule_crypto_ok<Rule<A, Op, B>>
        {
            static constexpr std::string_view op_sv = static_cast<std::string_view>(Op);
            static constexpr bool is_logic = (op_sv == "&&" || op_sv == "||");
            static constexpr bool no_encrypted = is_logic
                ? (rule_crypto_ok<A>::no_encrypted && rule_crypto_ok<B>::no_encrypted)
                : (!is_encrypted_operand<A>() && !is_encrypted_operand<B>());
            static constexpr bool bidx_eq_only = is_logic
                ? (rule_crypto_ok<A>::bidx_eq_only && rule_crypto_ok<B>::bidx_eq_only)
                : ((!is_blind_index_operand<A>() && !is_blind_index_operand<B>()) ||
                   is_equality_op(op_sv));
        };

        template <typename Tuple>
        struct all_rules_no_enc : std::true_type {};
        template <typename... Rs>
        struct all_rules_no_enc<orm::detail::orm_tuple<Rs...>>
            : std::bool_constant<(rule_crypto_ok<Rs>::no_encrypted && ...)> {};

        template <typename Tuple>
        struct all_rules_bidx_ok : std::true_type {};
        template <typename... Rs>
        struct all_rules_bidx_ok<orm::detail::orm_tuple<Rs...>>
            : std::bool_constant<(rule_crypto_ok<Rs>::bidx_eq_only && ...)> {};

        template <typename Tuple>
        struct all_order_group_no_crypto : std::true_type {};
        template <typename... Ts>
        struct all_order_group_no_crypto<orm::detail::orm_tuple<Ts...>>
            : std::bool_constant<((!is_encrypted_operand<std::remove_cvref_t<decltype(Ts::member)>>() &&
                                   !is_blind_index_operand<std::remove_cvref_t<decltype(Ts::member)>>()) && ...)> {};

        template <typename Tuple>
        struct all_order_no_enc : std::true_type {};
        template <typename... Ts>
        struct all_order_no_enc<orm::detail::orm_tuple<Ts...>>
            : std::bool_constant<((!is_encrypted_operand<std::remove_cvref_t<decltype(Ts::member)>>()) && ...)> {};

        template <typename Tuple>
        struct all_order_no_bidx : std::true_type {};
        template <typename... Ts>
        struct all_order_no_bidx<orm::detail::orm_tuple<Ts...>>
            : std::bool_constant<((!is_blind_index_operand<std::remove_cvref_t<decltype(Ts::member)>>()) && ...)> {};

    } // namespace crypto_meta

    // Compile-time rejection of invalid/leaky predicates on encrypted<T> and blind_index<T>.
    template <typename Query>
    constexpr void check_crypto_predicates()
    {
        using Q = std::remove_cvref_t<Query>;
        if constexpr (is_select_query<Q>)
        {
            static_assert(
                crypto_meta::all_rules_no_enc<decltype(std::declval<Q>().where_clauses())>::value &&
                    crypto_meta::all_order_no_enc<decltype(std::declval<Q>().order_clauses())>::value &&
                    crypto_meta::all_order_no_enc<decltype(std::declval<Q>().group_clauses())>::value,
                "orm::security: encrypted<T> column cannot be queried or ordered directly; "
                "use a blind_index<T> column for equality");
            static_assert(
                crypto_meta::all_rules_bidx_ok<decltype(std::declval<Q>().where_clauses())>::value &&
                    crypto_meta::all_order_no_bidx<decltype(std::declval<Q>().order_clauses())>::value &&
                    crypto_meta::all_order_no_bidx<decltype(std::declval<Q>().group_clauses())>::value,
                "orm::security: blind_index<T> supports only equality (==, !=, IN, NOT IN)");
        }
        else if constexpr (is_update_query<Q>)
        {
            static_assert(
                crypto_meta::all_rules_no_enc<decltype(std::declval<Q>().wheres())>::value,
                "orm::security: encrypted<T> column cannot be queried or ordered directly; "
                "use a blind_index<T> column for equality");
            static_assert(
                crypto_meta::all_rules_bidx_ok<decltype(std::declval<Q>().wheres())>::value,
                "orm::security: blind_index<T> supports only equality (==, !=, IN, NOT IN)");
        }
        else if constexpr (is_delete_query<Q>)
        {
            static_assert(
                crypto_meta::all_rules_no_enc<decltype(std::declval<Q>().wheres())>::value,
                "orm::security: encrypted<T> column cannot be queried or ordered directly; "
                "use a blind_index<T> column for equality");
            static_assert(
                crypto_meta::all_rules_bidx_ok<decltype(std::declval<Q>().wheres())>::value,
                "orm::security: blind_index<T> supports only equality (==, !=, IN, NOT IN)");
        }
    }

} // namespace orm::security
