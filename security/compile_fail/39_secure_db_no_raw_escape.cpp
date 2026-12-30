// Must fail: secure_db exposes no raw db() or connection() escape hatch.
#include "rbac_common.hpp"

int main()
{
    DummyConn c;
    orm::security::secure_db<DummyConn, ViewerRole> db{c, "tenant-a"};
    auto& raw = db.connection();
    (void)raw;
}
