#pragma once
// Layer 2: Compile-time RBAC, PII column gating, and tenant-column enforcement.
//
// Every column sensitivity tier lives inline on orm::property<T, "name", Sens>.
// Policies are opt-in specializations of principal_traits<Principal>,
// entity_policy<Principal, Entity>, and tenant_column<Entity>.
// Default entity_policy is fail-closed (op_perm::none).
#include "ORM/connector/param_check.hpp"
#include "ORM/details/member_pointer.hpp"
#include "ORM/details/orm_tuple.hpp"
#include "ORM/entity/property.hpp"
#include "ORM/query/delete.hpp"
#include "ORM/query/field.hpp"
#include "ORM/query/insert.hpp"
#include "ORM/query/join_rule.hpp"
#include "ORM/query/rules.hpp"
#include "ORM/query/select.hpp"
#include "ORM/query/update.hpp"
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace orm::security {

    // ── Operation permissions bitmask ─────────────────────────────────────────
    enum class op_perm : std::uint32_t
    {
        none    = 0u,
        select  = 1u << 0,
        insert  = 1u << 1,
        update  = 1u << 2,
        delete_ = 1u << 3,
        migrate = 1u << 4,
        all     = select | insert | update | delete_ | migrate
    };

    [[nodiscard]] constexpr op_perm operator|(op_perm a, op_perm b) noexcept
    {
        return static_cast<op_perm>(static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b));
    }

    [[nodiscard]] constexpr op_perm operator&(op_perm a, op_perm b) noexcept
    {
        return static_cast<op_perm>(static_cast<std::uint32_t>(a) & static_cast<std::uint32_t>(b));
    }

    [[nodiscard]] constexpr bool has_op(op_perm granted, op_perm required) noexcept
    {
        return (static_cast<std::uint32_t>(granted) & static_cast<std::uint32_t>(required)) != 0u;
    }

    [[nodiscard]] constexpr bool has_clearance(sensitivity principal_max, sensitivity col_sens) noexcept
    {
        return static_cast<unsigned char>(principal_max) >= static_cast<unsigned char>(col_sens);
    }

    // ── Policy customization traits ───────────────────────────────────────────
    template <typename Principal>
    struct principal_traits
    {
        static constexpr sensitivity max_clearance = sensitivity::public_;
        [[nodiscard]] static constexpr std::string_view principal_name() noexcept { return "anonymous"; }
    };

    // Fail-closed by default: a principal has no permissions on an entity until
    // explicitly granted via a specialization of entity_policy.
    template <typename Principal, typename Entity>
    struct entity_policy
    {
        static constexpr op_perm allowed = op_perm::none;
    };

    // Opt-in multi-tenant scoping: declare which column holds the tenant ID.
    // Specializations must provide:
    //   static constexpr bool enabled = true;
    //   static constexpr auto member = &Entity::tenant_id;
    template <typename Entity>
    struct tenant_column
    {
        static constexpr bool enabled = false;
    };

    // ── Member-pointer metadata extraction ────────────────────────────────────
    namespace detail {

        template <typename T>
        struct mp_info
        {
            static constexpr bool is_mp = false;
        };

        template <typename Prop, typename Tbl>
        struct mp_info<Prop Tbl::*>
        {
            static constexpr bool is_mp = true;
            using table_type = Tbl;
            using prop_type  = Prop;
        };

        template <auto Ptr>
        struct mp_info<mem_ptr<Ptr>>
        {
            static constexpr bool is_mp = true;
            using table_type = typename mem_ptr<Ptr>::table_type;
            using prop_type  = typename mem_ptr<Ptr>::value_type;
        };

        template <auto Ptr>
        struct mp_info<opt_mem_ptr<Ptr>>
        {
            static constexpr bool is_mp = true;
            using table_type = typename opt_mem_ptr<Ptr>::table_type;
            using prop_type  = typename opt_mem_ptr<Ptr>::value_type;
        };

        template <typename Prop>
        consteval sensitivity prop_sensitivity() noexcept
        {
            if constexpr (requires { Prop::column_sensitivity; })
                return Prop::column_sensitivity;
            else
                return sensitivity::public_;
        }

        template <typename Entity, typename Prop>
        consteval bool is_tenant_col_prop() noexcept
        {
            if constexpr (tenant_column<Entity>::enabled)
            {
                using TenantMP = std::remove_cvref_t<decltype(tenant_column<Entity>::member)>;
                using TenantProp = typename mp_info<TenantMP>::prop_type;
                return std::is_same_v<Prop, TenantProp> &&
                       Prop::column_name() == TenantProp::column_name();
            }
            else
            {
                return false;
            }
        }

        template <typename Entity, auto Ptr>
        consteval bool is_tenant_col_ptr() noexcept
        {
            if constexpr (tenant_column<Entity>::enabled)
            {
                if constexpr (std::is_same_v<std::remove_cvref_t<decltype(Ptr)>,
                                             std::remove_cvref_t<decltype(tenant_column<Entity>::member)>>)
                    return Ptr == tenant_column<Entity>::member;
                else
                    return false;
            }
            else
            {
                return false;
            }
        }

        // ── Primary entity extraction ─────────────────────────────────────────
        template <typename Q>
        struct primary_entity;

        template <typename Response, typename J, typename W, typename L, typename G, typename O>
        struct primary_entity<select_query<Response, J, W, L, G, O>>
        {
            using type = typename Response::template orm_type<0>::table_type;
        };

        template <typename Table, typename S, typename W>
        struct primary_entity<update_query<Table, S, W>>
        {
            using type = Table;
        };

        template <typename Table, typename W>
        struct primary_entity<delete_query<Table, W>>
        {
            using type = Table;
        };

        template <typename Properties>
        struct primary_entity<insert_query<Properties>>
        {
            using type = typename Properties::template orm_type<0>::table_type;
        };

        template <typename Q>
        using primary_entity_t = typename primary_entity<std::remove_cvref_t<Q>>::type;

        // ── Column sensitivity check across operands and ASTs ─────────────────
        template <typename Principal, typename Operand>
        consteval bool operand_clearance_ok() noexcept
        {
            using T = std::remove_cvref_t<Operand>;
            if constexpr (mp_info<T>::is_mp)
                return has_clearance(principal_traits<Principal>::max_clearance,
                                     prop_sensitivity<typename mp_info<T>::prop_type>());
            else
                return true;
        }

        template <typename Principal, typename Operand>
        consteval bool operand_no_tenant_ref() noexcept
        {
            using T = std::remove_cvref_t<Operand>;
            if constexpr (mp_info<T>::is_mp)
                return !is_tenant_col_prop<typename mp_info<T>::table_type,
                                           typename mp_info<T>::prop_type>();
            else
                return true;
        }

        template <typename Principal, typename T>
        struct rule_clearance_ok : std::bool_constant<operand_clearance_ok<Principal, T>()> {};

        template <typename Principal, typename A, orm::detail::string_literal Op, typename B>
        struct rule_clearance_ok<Principal, Rule<A, Op, B>>
            : std::bool_constant<rule_clearance_ok<Principal, A>::value &&
                                 rule_clearance_ok<Principal, B>::value> {};

        template <typename T>
        struct rule_no_tenant_ref : std::bool_constant<operand_no_tenant_ref<void, T>()> {};

        template <typename A, orm::detail::string_literal Op, typename B>
        struct rule_no_tenant_ref<Rule<A, Op, B>>
            : std::bool_constant<rule_no_tenant_ref<A>::value && rule_no_tenant_ref<B>::value> {};

        // Tuple visitors
        template <typename Principal, typename Tuple>
        struct all_fields_clearance_ok : std::true_type {};

        template <typename Principal, typename... Fs>
        struct all_fields_clearance_ok<Principal, orm::detail::orm_tuple<Fs...>>
            : std::bool_constant<(operand_clearance_ok<Principal, Fs>() && ...)> {};

        template <typename Principal, typename Tuple>
        struct all_rules_clearance_ok : std::true_type {};

        template <typename Principal, typename... Rs>
        struct all_rules_clearance_ok<Principal, orm::detail::orm_tuple<Rs...>>
            : std::bool_constant<(rule_clearance_ok<Principal, Rs>::value && ...)> {};

        template <typename Tuple>
        struct all_rules_no_tenant_ref : std::true_type {};

        template <typename... Rs>
        struct all_rules_no_tenant_ref<orm::detail::orm_tuple<Rs...>>
            : std::bool_constant<(rule_no_tenant_ref<Rs>::value && ...)> {};

        template <typename Principal, typename Tuple>
        struct all_joins_clearance_ok : std::true_type {};

        template <typename Principal, typename... Js>
        struct all_joins_clearance_ok<Principal, orm::detail::orm_tuple<Js...>>
            : std::bool_constant<(rule_clearance_ok<Principal, decltype(std::declval<Js>().to_rule())>::value && ...)> {};

        template <typename Principal, typename Tuple>
        struct all_joins_ops_ok : std::true_type {};

        template <typename Principal, typename... Js>
        struct all_joins_ops_ok<Principal, orm::detail::orm_tuple<Js...>>
            : std::bool_constant<(has_op(entity_policy<Principal, typename Js::table_type>::allowed, op_perm::select) && ...)> {};

        template <typename Tuple>
        struct all_joins_no_tenant_ref : std::true_type {};

        template <typename... Js>
        struct all_joins_no_tenant_ref<orm::detail::orm_tuple<Js...>>
            : std::bool_constant<(rule_no_tenant_ref<decltype(std::declval<Js>().to_rule())>::value && ...)> {};

        template <typename Principal, typename Tuple>
        struct all_groups_clearance_ok : std::true_type {};

        template <typename Principal, typename... Gs>
        struct all_groups_clearance_ok<Principal, orm::detail::orm_tuple<Gs...>>
            : std::bool_constant<(operand_clearance_ok<Principal, std::remove_cvref_t<decltype(Gs::member)>>() && ...)> {};

        template <typename Principal, typename Tuple>
        struct all_orders_clearance_ok : std::true_type {};

        template <typename Principal, typename... Os>
        struct all_orders_clearance_ok<Principal, orm::detail::orm_tuple<Os...>>
            : std::bool_constant<(operand_clearance_ok<Principal, std::remove_cvref_t<decltype(Os::member)>>() && ...)> {};

        template <typename Principal, typename Tuple>
        struct all_stmts_clearance_ok : std::true_type {};

        template <typename Principal, typename... Ss>
        struct all_stmts_clearance_ok<Principal, orm::detail::orm_tuple<Ss...>>
            : std::bool_constant<(operand_clearance_ok<Principal, typename Ss::field_tag>() && ...)> {};

        template <typename Tuple>
        struct all_stmts_no_tenant_ref : std::true_type {};

        template <typename... Ss>
        struct all_stmts_no_tenant_ref<orm::detail::orm_tuple<Ss...>>
            : std::bool_constant<(operand_no_tenant_ref<void, typename Ss::field_tag>() && ...)> {};

        template <typename Principal, typename Tuple>
        struct all_insert_tables_ok : std::true_type {};

        template <typename Principal, typename... Fs>
        struct all_insert_tables_ok<Principal, orm::detail::orm_tuple<Fs...>>
            : std::bool_constant<(has_op(entity_policy<Principal, typename Fs::table_type>::allowed, op_perm::insert) && ...)> {};

        template <typename Principal, typename Tuple>
        struct all_select_tables_ok : std::true_type {};

        template <typename Principal, typename... Fs>
        struct all_select_tables_ok<Principal, orm::detail::orm_tuple<Fs...>>
            : std::bool_constant<(has_op(entity_policy<Principal, typename Fs::table_type>::allowed, op_perm::select) && ...)> {};

        template <typename Tuple>
        struct all_fields_no_tenant_ref : std::true_type {};

        template <typename... Fs>
        struct all_fields_no_tenant_ref<orm::detail::orm_tuple<Fs...>>
            : std::bool_constant<(operand_no_tenant_ref<void, Fs>() && ...)> {};

    } // namespace detail

    // ── Entry point: verify RBAC, sensitivity clearance, and tenant safety ────
    template <typename Principal, typename Query>
    constexpr void check_access_policy()
    {
        using Q = std::remove_cvref_t<Query>;
        orm::detail::check_query_shape<Q>();

        if constexpr (is_select_query<Q>)
        {
            static_assert(
                detail::all_select_tables_ok<Principal, typename Q::response_type>::value &&
                    detail::all_joins_ops_ok<Principal, decltype(std::declval<Q>().join_clauses())>::value,
                "orm::security: principal lacks operation permission on entity (SELECT)");
            static_assert(
                detail::all_fields_clearance_ok<Principal, typename Q::response_type>::value &&
                    detail::all_joins_clearance_ok<Principal, decltype(std::declval<Q>().join_clauses())>::value &&
                    detail::all_rules_clearance_ok<Principal, decltype(std::declval<Q>().where_clauses())>::value &&
                    detail::all_groups_clearance_ok<Principal, decltype(std::declval<Q>().group_clauses())>::value &&
                    detail::all_orders_clearance_ok<Principal, decltype(std::declval<Q>().order_clauses())>::value,
                "orm::security: principal lacks clearance for column sensitivity");
            static_assert(
                detail::all_rules_no_tenant_ref<decltype(std::declval<Q>().where_clauses())>::value &&
                    detail::all_joins_no_tenant_ref<decltype(std::declval<Q>().join_clauses())>::value,
                "orm::security: tenant column is managed by secure_db and cannot be referenced in caller query");
        }
        else if constexpr (is_update_query<Q>)
        {
            using Entity = typename Q::table_type;
            static_assert(
                has_op(entity_policy<Principal, Entity>::allowed, op_perm::update),
                "orm::security: principal lacks operation permission on entity (UPDATE)");
            static_assert(
                detail::all_stmts_clearance_ok<Principal, decltype(std::declval<Q>().updates())>::value &&
                    detail::all_rules_clearance_ok<Principal, decltype(std::declval<Q>().wheres())>::value,
                "orm::security: principal lacks clearance for column sensitivity");
            static_assert(
                detail::all_stmts_no_tenant_ref<decltype(std::declval<Q>().updates())>::value &&
                    detail::all_rules_no_tenant_ref<decltype(std::declval<Q>().wheres())>::value,
                "orm::security: tenant column is managed by secure_db and cannot be referenced in caller query");
        }
        else if constexpr (is_delete_query<Q>)
        {
            using Entity = typename Q::table;
            static_assert(
                has_op(entity_policy<Principal, Entity>::allowed, op_perm::delete_),
                "orm::security: principal lacks operation permission on entity (DELETE)");
            static_assert(
                detail::all_rules_clearance_ok<Principal, decltype(std::declval<Q>().wheres())>::value,
                "orm::security: principal lacks clearance for column sensitivity");
            static_assert(
                detail::all_rules_no_tenant_ref<decltype(std::declval<Q>().wheres())>::value,
                "orm::security: tenant column is managed by secure_db and cannot be referenced in caller query");
        }
        else if constexpr (is_insert_query<Q>)
        {
            static_assert(
                detail::all_insert_tables_ok<Principal, typename Q::properties>::value,
                "orm::security: principal lacks operation permission on entity (INSERT)");
            static_assert(
                detail::all_fields_clearance_ok<Principal, typename Q::properties>::value,
                "orm::security: principal lacks clearance for column sensitivity");
            static_assert(
                detail::all_fields_no_tenant_ref<typename Q::properties>::value,
                "orm::security: tenant column is managed by secure_db and cannot be referenced in caller query");
        }
    }

} // namespace orm::security
