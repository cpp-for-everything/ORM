// Must fail: ViewerRole (clearance=internal) cannot project sensitivity::pii column.
#include "rbac_common.hpp"

int main()
{
    DummyConn c;
    orm::security::secure_db<DummyConn, ViewerRole> db{c, "tenant-a"};
    constexpr auto q = orm::select(orm::field<&Account::id>, orm::field<&Account::email>);
    (void)(db << q);
}
