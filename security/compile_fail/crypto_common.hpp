#pragma once
#include "ORM/ORM.hpp"
#include "ORM/security/crypto_db.hpp"
#include <string>

struct SecretUser
{
    orm::property<int, "id">                                 id;
    orm::property<orm::encrypted<std::string>, "email">      email;
    orm::property<orm::blind_index<std::string>, "email_ix"> email_ix;
};

namespace orm
{
    template <>
    struct table_name_trait<SecretUser>
    {
        static constexpr std::string_view value = "secret_users";
    };
} // namespace orm

struct DummyConn {};
namespace orm
{
    template <>
    struct connector_trait<DummyConn>
    {
        using supports_list_placeholder = void;
        template <typename T>
        struct wire_type { using type = T; };
        struct cursor_type { bool has_next() const { return false; } };
        template <typename Q, typename... Ps>
        static auto execute(DummyConn&, Q, Ps&&...)
        {
            if constexpr (is_select_query<std::remove_cvref_t<Q>>)
                return result<projected_type<typename std::remove_cvref_t<Q>::response_type>>{};
            else
                return result<std::tuple<>>{};
        }
    };
} // namespace orm
