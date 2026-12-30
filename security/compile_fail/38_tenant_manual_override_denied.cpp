// Must fail: caller cannot reference managed tenant_id column in WHERE.
#include "rbac_common.hpp"

int main()
{
    DummyConn c;
    orm::security::secure_db<DummyConn, AdminRole> db{c, "tenant-a"};
    constexpr auto q = orm::select(orm::field<&Account::id>)
                           .where(orm::field<&Account::tenant_id> == orm::Placeholder<std::string>{});
    (void)db.execute(q, std::string("tenant-b"));
}
