// Must fail: ViewerRole cannot probe sensitivity::secret column in WHERE.
#include "rbac_common.hpp"

int main()
{
    DummyConn c;
    orm::security::secure_db<DummyConn, ViewerRole> db{c, "tenant-a"};
    constexpr auto q = orm::select(orm::field<&Account::id>)
                           .where(orm::field<&Account::tax_id> == orm::Placeholder<std::string>{});
    (void)db.execute(q, std::string("123"));
}
