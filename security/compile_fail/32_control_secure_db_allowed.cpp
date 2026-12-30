// Control: allowed public projection for ViewerRole must compile.
#include "rbac_common.hpp"

int main()
{
    DummyConn c;
    orm::security::secure_db<DummyConn, ViewerRole> db{c, "tenant-a"};
    constexpr auto q = orm::select(orm::field<&Account::id>, orm::field<&Account::display>)
                           .where(orm::field<&Account::id> == orm::Placeholder<int>{});
    (void)db.execute(q, 1);
}
