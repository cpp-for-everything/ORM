// Must fail: pattern/LIKE predicate on raw encrypted<T> is forbidden.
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
                           .where(orm::Rule<decltype(&SecretUser::email), "LIKE", orm::Placeholder<std::string>>{
                               &SecretUser::email, orm::Placeholder<std::string>{}});
    (void)db.execute(q, std::string("%@example.com"));
}
