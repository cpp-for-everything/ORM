#pragma once
// Layer 2 (comparison mode): Runtime RBAC, sensitivity gating, and tenant scoping.
//
// Evaluates the exact same policy rules as compile-time secure_db<DB, Principal>,
// but dynamically against a RuntimePrincipal loaded at runtime. Used to measure
// the security-boundary and latency difference between compile-time and runtime
// policy enforcement.
#include "ORM/connector/db.hpp"
#include "ORM/entity/table.hpp"
#include "ORM/security/access_control.hpp"
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace orm::security {

    struct access_denied : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };

    struct RuntimePrincipal
    {
        std::string                               id;
        sensitivity                               clearance = sensitivity::public_;
        std::string                               tenant_id;
        std::unordered_map<std::string, op_perm>  entity_ops;

        [[nodiscard]] bool can(std::string_view entity, op_perm op) const
        {
            auto it = entity_ops.find(std::string(entity));
            return it != entity_ops.end() && has_op(it->second, op);
        }

        [[nodiscard]] bool cleared_for(sensitivity s) const noexcept
        {
            return has_clearance(clearance, s);
        }
    };

    namespace rt_detail {

        template <typename Operand>
        void check_operand(const RuntimePrincipal& p)
        {
            using T = std::remove_cvref_t<Operand>;
            if constexpr (detail::mp_info<T>::is_mp)
            {
                using Prop = typename detail::mp_info<T>::prop_type;
                constexpr sensitivity s = detail::prop_sensitivity<Prop>();
                if (!p.cleared_for(s))
                    throw access_denied(
                        "orm::security (runtime): principal '" + p.id +
                        "' lacks clearance for column '" + std::string(Prop::column_name()) + "'");
            }
        }

        template <typename T>
        void check_rule(const RuntimePrincipal& p)
        {
            check_operand<T>(p);
        }

        template <typename A, orm::detail::string_literal Op, typename B>
        void check_rule_ast(const RuntimePrincipal& p, const Rule<A, Op, B>& r)
        {
            if constexpr (is_rule<A>) check_rule_ast(p, r.lhs_);
            else check_operand<A>(p);
            if constexpr (is_rule<B>) check_rule_ast(p, r.rhs_);
            else check_operand<B>(p);
        }

        template <typename T>
        void check_operand_no_tenant(const RuntimePrincipal& p)
        {
            using D = std::remove_cvref_t<T>;
            if constexpr (detail::mp_info<D>::is_mp)
            {
                using E = typename detail::mp_info<D>::table_type;
                using Prop = typename detail::mp_info<D>::prop_type;
                if constexpr (detail::is_tenant_col_prop<E, Prop>())
                    throw access_denied(
                        "orm::security (runtime): principal '" + p.id +
                        "' attempted to reference managed tenant column '" +
                        std::string(Prop::column_name()) + "'");
            }
        }

        template <typename A, orm::detail::string_literal Op, typename B>
        void check_rule_no_tenant(const RuntimePrincipal& p, const Rule<A, Op, B>& r)
        {
            if constexpr (is_rule<A>) check_rule_no_tenant(p, r.lhs_);
            else check_operand_no_tenant<A>(p);
            if constexpr (is_rule<B>) check_rule_no_tenant(p, r.rhs_);
            else check_operand_no_tenant<B>(p);
        }

        template <typename Tuple>
        void check_fields(const RuntimePrincipal& p, const Tuple&)
        {
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
                (check_operand<typename Tuple::template orm_type<Is>>(p), ...);
            }(std::make_index_sequence<Tuple::size>{});
        }

        template <typename Tuple>
        void check_wheres(const RuntimePrincipal& p, const Tuple& w)
        {
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
                ((check_rule_ast(p, w.template get<Is>()),
                  check_rule_no_tenant(p, w.template get<Is>())), ...);
            }(std::make_index_sequence<Tuple::size>{});
        }

        template <typename Tuple>
        void check_joins(const RuntimePrincipal& p, const Tuple& j)
        {
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
                ([&]()
                {
                    using JR = typename Tuple::template orm_type<Is>;
                    const std::string_view tname = orm::table_name<typename JR::table_type>();
                    if (!p.can(tname, op_perm::select))
                        throw access_denied("orm::security (runtime): lacks SELECT on joined entity '" + std::string(tname) + "'");
                    check_rule_ast(p, j.template get<Is>().to_rule());
                    check_rule_no_tenant(p, j.template get<Is>().to_rule());
                }(), ...);
            }(std::make_index_sequence<Tuple::size>{});
        }

        template <typename Tuple>
        void check_orders(const RuntimePrincipal& p, const Tuple&)
        {
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
                (check_operand<std::remove_cvref_t<decltype(Tuple::template orm_type<Is>::member)>>(p), ...);
            }(std::make_index_sequence<Tuple::size>{});
        }

        template <typename Tuple>
        void check_groups(const RuntimePrincipal& p, const Tuple&)
        {
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
                (check_operand<std::remove_cvref_t<decltype(Tuple::template orm_type<Is>::member)>>(p), ...);
            }(std::make_index_sequence<Tuple::size>{});
        }

        template <typename Tuple>
        void check_stmts(const RuntimePrincipal& p, const Tuple&)
        {
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
                ((check_operand<typename Tuple::template orm_type<Is>::field_tag>(p),
                  check_operand_no_tenant<typename Tuple::template orm_type<Is>::field_tag>(p)), ...);
            }(std::make_index_sequence<Tuple::size>{});
        }

    } // namespace rt_detail

    template <typename DB>
        requires is_connector<DB>
    class runtime_policy_db
    {
    public:
        runtime_policy_db(DB& conn, RuntimePrincipal principal)
            : db_(conn), principal_(std::move(principal)) {}

        runtime_policy_db(const runtime_policy_db&)            = delete;
        runtime_policy_db& operator=(const runtime_policy_db&) = delete;

        [[nodiscard]] const RuntimePrincipal& principal() const noexcept { return principal_; }

        template <typename Query>
        void verify(const Query& q) const
        {
            using Q = std::remove_cvref_t<Query>;
            orm::detail::check_query_shape<Q>();
            using Entity = detail::primary_entity_t<Q>;
            const std::string_view tname = orm::table_name<Entity>();

            if constexpr (is_select_query<Q>)
            {
                if (!principal_.can(tname, op_perm::select))
                    throw access_denied("orm::security (runtime): lacks SELECT on '" + std::string(tname) + "'");
                rt_detail::check_fields(principal_, q.selected_properties());
                rt_detail::check_joins(principal_, q.join_clauses());
                rt_detail::check_wheres(principal_, q.where_clauses());
                rt_detail::check_groups(principal_, q.group_clauses());
                rt_detail::check_orders(principal_, q.order_clauses());
            }
            else if constexpr (is_update_query<Q>)
            {
                if (!principal_.can(tname, op_perm::update))
                    throw access_denied("orm::security (runtime): lacks UPDATE on '" + std::string(tname) + "'");
                rt_detail::check_stmts(principal_, q.updates());
                rt_detail::check_wheres(principal_, q.wheres());
            }
            else if constexpr (is_delete_query<Q>)
            {
                if (!principal_.can(tname, op_perm::delete_))
                    throw access_denied("orm::security (runtime): lacks DELETE on '" + std::string(tname) + "'");
                rt_detail::check_wheres(principal_, q.wheres());
            }
            else if constexpr (is_insert_query<Q>)
            {
                if (!principal_.can(tname, op_perm::insert))
                    throw access_denied("orm::security (runtime): lacks INSERT on '" + std::string(tname) + "'");
                rt_detail::check_fields(principal_, q.signature());
                [&]<std::size_t... Is>(std::index_sequence<Is...>)
                {
                    (rt_detail::check_operand_no_tenant<typename Q::properties::template orm_type<Is>>(principal_), ...);
                }(std::make_index_sequence<Q::properties::size>{});
            }
        }

        template <typename Query>
        auto operator<<(Query q)
        {
            verify(q);
            using Entity = detail::primary_entity_t<Query>;
            if constexpr (tenant_column<Entity>::enabled)
            {
                constexpr auto t_ptr = tenant_column<Entity>::member;
                auto scoped = q.where(orm::field<t_ptr> == orm::Placeholder<std::string>{});
                return db_.execute(std::move(scoped), principal_.tenant_id);
            }
            else
            {
                return db_ << std::move(q);
            }
        }

        template <typename Query, typename... Params>
        auto execute(Query q, Params&&... params)
        {
            verify(q);
            using Entity = detail::primary_entity_t<Query>;
            if constexpr (tenant_column<Entity>::enabled)
            {
                constexpr auto t_ptr = tenant_column<Entity>::member;
                if constexpr (is_insert_query<std::remove_cvref_t<Query>>)
                {
                    auto extended = orm::detail::tuple_cat(
                        q.signature(),
                        orm::detail::orm_tuple<mem_ptr<t_ptr>>{orm::field<t_ptr>});
                    auto scoped = insert_query<decltype(extended)>{std::move(extended)};
                    return db_.execute(std::move(scoped), std::forward<Params>(params)..., principal_.tenant_id);
                }
                else
                {
                    auto scoped = q.where(orm::field<t_ptr> == orm::Placeholder<std::string>{});
                    return db_.execute(std::move(scoped), std::forward<Params>(params)..., principal_.tenant_id);
                }
            }
            else
            {
                return db_.execute(std::move(q), std::forward<Params>(params)...);
            }
        }

    private:
        orm::db<DB>      db_;
        RuntimePrincipal principal_;
    };

} // namespace orm::security
