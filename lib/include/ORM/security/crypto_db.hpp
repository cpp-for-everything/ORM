#pragma once
// Layer 3: Transparent client-side AEAD encryption and blind-index wrapper.
//
// Enforces check_crypto_predicates<Query>() at compile time, encrypts
// encrypted<T> parameters on INSERT/UPDATE with domain-separated AAD
// (table|column|tenant_id), transforms blind_index<T> predicates into
// HKDF-derived HMAC-SHA256 digests, and decrypts encrypted<T> columns on
// SELECT result hydration (failing closed with crypto_error on tamper/AAD swap).
#include "ORM/connector/db.hpp"
#include "ORM/entity/table.hpp"
#include "ORM/security/crypto_primitives.hpp"
#include "ORM/security/encrypted_field.hpp"
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace orm::security {

    namespace crypto_db_detail {

        template <typename FieldTag, typename Val>
        [[nodiscard]] decltype(auto) transform_write_arg(const KeyProvider& keys,
                                                         std::string_view tenant_id,
                                                         Val&& v)
        {
            using Prop  = typename FieldTag::value_type;
            using ColT  = typename Prop::value_type;
            constexpr std::string_view tname = orm::table_name<typename FieldTag::table_type>();
            constexpr std::string_view cname = Prop::column_name();

            if constexpr (is_encrypted_v<ColT>)
            {
                const std::string plain = crypto_meta::serialize_plain(v);
                const std::string aad   = make_aad(tname, cname, tenant_id);
                const std::string env   = aead_encrypt(keys.active_key(), keys.active_key_id(), plain, aad);
                return encrypted<typename ColT::plaintext_type>{env};
            }
            else if constexpr (is_blind_index_v<ColT>)
            {
                const std::string plain = crypto_meta::serialize_plain(v);
                const std::string ctx   = make_aad(tname, cname, tenant_id);
                const std::string hex   = compute_blind_index(keys.active_key(), ctx, plain);
                return blind_index<typename ColT::plaintext_type>{hex};
            }
            else
            {
                return std::forward<Val>(v);
            }
        }

        // Collect (table, column) descriptors for every blind_index predicate placeholder
        // in clause order so execute() can compute the matching domain-separated HMAC.
        template <typename R>
        void collect_rule_bidx_contexts(std::vector<std::string>& out, std::string_view tenant_id)
        {
            // Handled via overload below.
            (void)out;
            (void)tenant_id;
        }

        template <typename T>
        struct rule_ctx_collector
        {
            static void collect(std::vector<std::string>&, std::string_view) {}
        };

        template <typename A, orm::detail::string_literal Op, typename B>
        struct rule_ctx_collector<Rule<A, Op, B>>
        {
            static void collect(std::vector<std::string>& out, std::string_view tenant_id)
            {
                constexpr std::string_view op_sv = static_cast<std::string_view>(Op);
                if constexpr (op_sv == "&&" || op_sv == "||")
                {
                    rule_ctx_collector<A>::collect(out, tenant_id);
                    rule_ctx_collector<B>::collect(out, tenant_id);
                }
                else if constexpr (is_placeholder_v<B> || is_list_placeholder_v<B>)
                {
                    if constexpr (crypto_meta::is_blind_index_operand<A>())
                    {
                        using Info = detail::mp_info<std::remove_cvref_t<A>>;
                        out.push_back(make_aad(orm::table_name<typename Info::table_type>(),
                                               Info::prop_type::column_name(),
                                               tenant_id));
                    }
                    else
                    {
                        out.emplace_back(); // non-blind-index placeholder slot
                    }
                }
            }
        };

        template <typename Tuple>
        struct tuple_ctx_collector;
        template <typename... Rs>
        struct tuple_ctx_collector<orm::detail::orm_tuple<Rs...>>
        {
            static void collect(std::vector<std::string>& out, std::string_view tenant_id)
            {
                (rule_ctx_collector<Rs>::collect(out, tenant_id), ...);
            }
        };

        template <typename Val>
        [[nodiscard]] auto transform_pred_arg(const KeyProvider& keys,
                                              const std::string& bidx_ctx,
                                              Val&& v) -> std::remove_cvref_t<Val>
        {
            using D = std::remove_cvref_t<Val>;
            if (bidx_ctx.empty())
                return std::forward<Val>(v);
            if constexpr (std::is_same_v<D, std::string>)
            {
                return compute_blind_index(keys.active_key(), bidx_ctx, v);
            }
            else if constexpr (std::is_same_v<D, std::vector<std::string>>)
            {
                std::vector<std::string> hashed;
                hashed.reserve(v.size());
                for (const auto& elem : v)
                    hashed.push_back(compute_blind_index(keys.active_key(), bidx_ctx, elem));
                return hashed;
            }
            else
            {
                return std::forward<Val>(v);
            }
        }

        template <typename Response, typename Row, std::size_t... Is>
        void decrypt_row_impl(const KeyProvider& keys,
                              std::string_view tenant_id,
                              Row& row,
                              std::index_sequence<Is...>)
        {
            auto decrypt_one = [&]<std::size_t I>() {
                using FieldTag = typename Response::template orm_type<I>;
                using Prop     = typename FieldTag::value_type;
                using ColT     = typename Prop::value_type;
                if constexpr (is_encrypted_v<ColT>)
                {
                    auto& cell = std::get<I>(row);
                    const std::string aad = make_aad(orm::table_name<typename FieldTag::table_type>(),
                                                     Prop::column_name(),
                                                     tenant_id);
                    const std::string plain = aead_decrypt(keys, cell.wire_, aad);
                    cell.plaintext_ = crypto_meta::deserialize_plain<typename ColT::plaintext_type>(plain);
                    cell.decrypted_ = true;
                }
            };
            (decrypt_one.template operator()<Is>(), ...);
        }

        template <typename Response, typename ResultT>
        auto decrypt_result(const KeyProvider& keys, std::string_view tenant_id, ResultT&& res)
        {
            using Row = typename std::remove_cvref_t<ResultT>::value_type;
            std::vector<Row> rows = res.to_vector();
            for (auto& r : rows)
            {
                decrypt_row_impl<Response>(
                    keys, tenant_id, r,
                    std::make_index_sequence<Response::size>{});
            }
            return result<Row, Response>{std::move(rows)};
        }

    } // namespace crypto_db_detail

    template <typename DB>
        requires is_connector<DB>
    class crypto_db
    {
    public:
        crypto_db(DB& conn, const KeyProvider& keys, std::string tenant_id = {})
            : db_(conn), keys_(&keys), tenant_id_(std::move(tenant_id)) {}

        [[nodiscard]] const std::string& tenant_id() const noexcept { return tenant_id_; }
        [[nodiscard]] const KeyProvider& keys() const noexcept { return *keys_; }

        template <typename Query>
        auto operator<<(Query q)
        {
            orm::detail::check_query_shape<Query>();
            check_crypto_predicates<Query>();
            auto res = db_ << std::move(q);
            if constexpr (is_select_query<std::remove_cvref_t<Query>>)
                return crypto_db_detail::decrypt_result<typename Query::response_type>(
                    *keys_, tenant_id_, std::move(res));
            else
                return res;
        }

        template <typename Query, typename... Params>
        auto execute(Query q, Params&&... params)
        {
            using Q = std::remove_cvref_t<Query>;
            orm::detail::check_query_shape<Q>();
            check_crypto_predicates<Q>();

            if constexpr (is_insert_query<Q>)
            {
                return exec_insert(std::move(q), std::forward<Params>(params)...);
            }
            else if constexpr (is_update_query<Q>)
            {
                return exec_update(std::move(q), std::forward<Params>(params)...);
            }
            else if constexpr (is_select_query<Q>)
            {
                std::vector<std::string> ctxs;
                crypto_db_detail::tuple_ctx_collector<decltype(q.where_clauses())>::collect(ctxs, tenant_id_);
                auto res = invoke_with_pred_ctxs(
                    std::move(q), ctxs, std::make_index_sequence<sizeof...(Params)>{},
                    std::forward<Params>(params)...);
                return crypto_db_detail::decrypt_result<typename Q::response_type>(
                    *keys_, tenant_id_, std::move(res));
            }
            else if constexpr (is_delete_query<Q>)
            {
                std::vector<std::string> ctxs;
                crypto_db_detail::tuple_ctx_collector<decltype(q.wheres())>::collect(ctxs, tenant_id_);
                return invoke_with_pred_ctxs(
                    std::move(q), ctxs, std::make_index_sequence<sizeof...(Params)>{},
                    std::forward<Params>(params)...);
            }
        }

    private:
        orm::db<DB>        db_;
        const KeyProvider* keys_;
        std::string        tenant_id_;

        template <typename Properties, typename... Params>
        auto exec_insert(insert_query<Properties> q, Params&&... params)
        {
            static_assert(Properties::size == sizeof...(Params),
                          "orm::security: INSERT argument count must match declared columns");
            return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                auto args = std::forward_as_tuple(std::forward<Params>(params)...);
                return db_.execute(
                    std::move(q),
                    crypto_db_detail::transform_write_arg<typename Properties::template orm_type<Is>>(
                        *keys_, tenant_id_, std::get<Is>(std::move(args)))...);
            }(std::make_index_sequence<Properties::size>{});
        }

        template <typename Table, typename Stmts, typename Wheres, typename... Params>
        auto exec_update(update_query<Table, Stmts, Wheres> q, Params&&... params)
        {
            std::vector<std::string> w_ctxs;
            crypto_db_detail::tuple_ctx_collector<Wheres>::collect(w_ctxs, tenant_id_);
            return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
                auto args = std::forward_as_tuple(std::forward<Params>(params)...);
                auto transform_slot = [&]<std::size_t I>() {
                    if constexpr (I < Stmts::size)
                    {
                        using Tag = typename Stmts::template orm_type<I>::field_tag;
                        return crypto_db_detail::transform_write_arg<Tag>(
                            *keys_, tenant_id_, std::get<I>(std::move(args)));
                    }
                    else
                    {
                        const std::size_t wi = I - Stmts::size;
                        const std::string& ctx = wi < w_ctxs.size() ? w_ctxs[wi] : std::string{};
                        return crypto_db_detail::transform_pred_arg(
                            *keys_, ctx, std::get<I>(std::move(args)));
                    }
                };
                return db_.execute(std::move(q), transform_slot.template operator()<Is>()...);
            }(std::make_index_sequence<sizeof...(Params)>{});
        }

        template <typename Query, std::size_t... Is, typename... Params>
        auto invoke_with_pred_ctxs(Query q,
                                   const std::vector<std::string>& ctxs,
                                   std::index_sequence<Is...>,
                                   Params&&... params)
        {
            auto args = std::forward_as_tuple(std::forward<Params>(params)...);
            static const std::string empty;
            return db_.execute(
                std::move(q),
                crypto_db_detail::transform_pred_arg(
                    *keys_,
                    Is < ctxs.size() ? ctxs[Is] : empty,
                    std::get<Is>(std::move(args)))...);
        }
    };

} // namespace orm::security
