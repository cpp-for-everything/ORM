// Must fail: ViewerRole (SELECT only) cannot UPDATE Account.
#include "rbac_common.hpp"

int main()
{
    DummyConn c;
    orm::security::secure_db<DummyConn, ViewerRole> db{c, "tenant-a"};
    constexpr auto q = orm::update<Account>()
                           .set(orm::field<&Account::display>, orm::Placeholder<std::string>{})
                           .where(orm::field<&Account::id> == orm::Placeholder<int>{});
    (void)db.execute(q, std::string("hack"), 1);
}
