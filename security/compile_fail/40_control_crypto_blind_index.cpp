// Control: equality on blind_index<T> and projection of encrypted<T> must compile.
#include "crypto_common.hpp"

int main()
{
    orm::security::InMemoryKeyring kr;
    orm::security::key_bytes k{};
    k[0] = 0x42;
    kr.add_key("k1", k, true);
    DummyConn c;
    orm::security::crypto_db<DummyConn> db{c, kr};
    constexpr auto q = orm::select(orm::field<&SecretUser::id>, orm::field<&SecretUser::email>)
                           .where(orm::field<&SecretUser::email_ix> == orm::Placeholder<std::string>{});
    (void)db.execute(q, std::string("alice@example.com"));
}
