#pragma once
#include "ORM/ORM.hpp"
#include "ORM/security/secure_db.hpp"
#include <string>

struct Account
{
    orm::property<int, "id", orm::sensitivity::public_>                 id;
    orm::property<std::string, "tenant_id", orm::sensitivity::internal> tenant_id;
    orm::property<std::string, "display", orm::sensitivity::public_>    display;
    orm::property<std::string, "email", orm::sensitivity::pii>          email;
    orm::property<std::string, "tax_id", orm::sensitivity::secret>      tax_id;
};

struct ViewerRole {};
struct AdminRole {};

namespace orm
{
    template <>
    struct table_name_trait<Account>
    {
        static constexpr std::string_view value = "accounts";
    };
} // namespace orm

namespace orm::security
{
    template <>
    struct tenant_column<Account>
    {
        static constexpr bool enabled = true;
        static constexpr auto member  = &Account::tenant_id;
    };

    template <>
    struct principal_traits<ViewerRole>
    {
        static constexpr sensitivity max_clearance = sensitivity::internal;
        static constexpr std::string_view principal_name() noexcept { return "viewer"; }
    };

    template <>
    struct entity_policy<ViewerRole, Account>
    {
        static constexpr op_perm allowed = op_perm::select;
    };

    template <>
    struct principal_traits<AdminRole>
    {
        static constexpr sensitivity max_clearance = sensitivity::secret;
        static constexpr std::string_view principal_name() noexcept { return "admin"; }
    };

    template <>
    struct entity_policy<AdminRole, Account>
    {
        static constexpr op_perm allowed = op_perm::all;
    };
} // namespace orm::security

struct DummyConn {};
namespace orm
{
    template <>
    struct connector_trait<DummyConn>
    {
        template <typename T>
        struct wire_type { using type = T; };
        struct cursor_type { bool has_next() const { return false; } };
        template <typename Q, typename... Ps>
        static result<std::tuple<>> execute(DummyConn&, Q, Ps&&...) { return {}; }
    };
} // namespace orm
