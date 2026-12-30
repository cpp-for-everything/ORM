// Must fail: ViewerRole cannot leak PII order via ORDER BY.
#include "rbac_common.hpp"

int main()
{
    DummyConn c;
    orm::security::secure_db<DummyConn, ViewerRole> db{c, "tenant-a"};
    constexpr auto q = orm::select(orm::field<&Account::id>)
                           .order_by<orm::order::direction::asc>(orm::field<&Account::email>);
    (void)(db << q);
}
