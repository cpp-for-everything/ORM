// Must fail: ViewerRole (SELECT only) cannot DELETE Account.
#include "rbac_common.hpp"

int main()
{
    DummyConn c;
    orm::security::secure_db<DummyConn, ViewerRole> db{c, "tenant-a"};
    constexpr auto q = orm::deleteq<Account>()
                           .where(orm::field<&Account::id> == orm::Placeholder<int>{});
    (void)db.execute(q, 1);
}
