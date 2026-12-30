// Must fail: ORDER BY on raw encrypted<T> is forbidden.
#include "crypto_common.hpp"

int main()
{
    orm::security::InMemoryKeyring kr;
    orm::security::key_bytes k{};
    k[0] = 0x42;
    kr.add_key("k1", k, true);
    DummyConn c;
    orm::security::crypto_db<DummyConn> db{c, kr};
    constexpr auto q = orm::select(orm::field<&SecretUser::id>)
                           .order_by<orm::order::direction::asc>(orm::field<&SecretUser::email>);
    (void)(db << q);
}
