#include "ORM/db/migration/ddl.hpp"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const std::string input(reinterpret_cast<const char*>(data), size);
    const bool ok = orm::ddl::is_safe_identifier(input);
    if (ok)
    {
        // Invariant: every accepted identifier is ASCII [A-Za-z_][A-Za-z0-9_]*, <= 63 bytes.
        assert(!input.empty() && input.size() <= orm::ddl::max_identifier_length);
        for (char c : input)
        {
            const bool valid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_';
            assert(valid);
        }
    }
    try
    {
        const std::string checked = orm::ddl::checked_type(input);
        assert(!checked.empty());
    }
    catch (const orm::migration_refused&)
    {
    }
    orm::sql_dialect pg{'"', orm::alter_type_form::alter_column_type, true};
    try
    {
        const std::string q = orm::ddl::quoted(input, pg);
        assert(q.size() >= 3 && q.front() == '"' && q.back() == '"');
    }
    catch (const orm::migration_refused&)
    {
    }
    return 0;
}
