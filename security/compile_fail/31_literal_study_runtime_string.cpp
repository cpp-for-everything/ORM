// Negative compilation test for the literal-binding comparative study:
// attempting to pass a runtime std::string into orm::study::lit<V>() must fail.
#include "../probes/literal_binding_proto.hpp"
#include <string>

int main()
{
    std::string runtime_val = "banana";
    auto bad = orm::study::lit<runtime_val>();
    (void)bad;
}
