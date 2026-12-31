#!/usr/bin/env python3
"""Measure compile-time wall-clock and peak RSS overhead across security layers."""
import argparse
import csv
import os
import resource
import subprocess
import tempfile
import time

HEADER = r"""
#include "ORM/ORM.hpp"
#include "ORM/security/secure_db.hpp"
#include "ORM/security/crypto_db.hpp"
#include "ORM/security/hardened_db.hpp"
#include <string>

struct U {
    orm::property<int, "id", orm::sensitivity::public_> id;
    orm::property<std::string, "tenant_id", orm::sensitivity::internal> tenant_id;
    orm::property<std::string, "name", orm::sensitivity::public_> name;
    orm::property<orm::encrypted<std::string>, "email", orm::sensitivity::pii> email;
    orm::property<orm::blind_index<std::string>, "email_ix", orm::sensitivity::internal> email_ix;
};
struct Admin {};
namespace orm {
template<> struct table_name_trait<U> { static constexpr std::string_view value = "u"; };
}
namespace orm::security {
template<> struct tenant_column<U> { static constexpr bool enabled = true; static constexpr auto member = &U::tenant_id; };
template<> struct principal_traits<Admin> { static constexpr sensitivity max_clearance = sensitivity::secret; static constexpr std::string_view principal_name() noexcept { return "admin"; } };
template<> struct entity_policy<Admin, U> { static constexpr op_perm allowed = op_perm::all; };
}
struct Dummy {};
namespace orm {
template<> struct connector_trait<Dummy> {
    template<typename T> struct wire_type { using type = T; };
    struct cursor_type { bool has_next() const { return false; } };
    template<typename Q, typename... Ps> static result<std::tuple<>> execute(Dummy&, Q, Ps&&...) { return {}; }
};
}
"""

def gen_tu(layer: int) -> str:
    body = [HEADER, "int main() { Dummy c;"]
    if layer == 1:
        body.append("orm::db<Dummy> db{c};")
    elif layer == 2:
        body.append('orm::security::secure_db<Dummy, Admin> db{c, "t1"};')
    else:
        body.append('orm::security::InMemoryKeyring kr; orm::security::key_bytes k{}; kr.add_key("k1", k, true);')
        body.append('auto kp = orm::security::generate_signing_keypair();')
        body.append('auto log = std::make_shared<orm::security::AuditLogger>(std::make_shared<orm::security::MemoryAuditSink>(), kp.private_pem, orm::security::audit_signing_mode::checkpoint_batched, 64, kp.alg);')
        body.append('orm::security::hardened_db<Dummy, Admin> db{c, kr, log, "dummy", "t1"};')
    for i in range(20):
        body.append(
            f'constexpr auto q{i} = orm::select(orm::field<&U::id>, orm::field<&U::name>)'
            f'.where(orm::field<&U::id> == orm::Placeholder<int>{{}});'
            f'(void)db.execute(q{i}, {i});'
        )
    body.append("return 0; }\n")
    return "\n".join(body)

def compile_once(cxx, includes, src, obj):
    cmd = [cxx, "-std=c++23", "-O2", "-c", src, "-o", obj]
    for inc in includes:
        cmd.extend(["-I", inc])
    t0 = time.perf_counter()
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"compile failed ({cxx}):\n{res.stderr}")
    dt = time.perf_counter() - t0
    r1 = resource.getrusage(resource.RUSAGE_CHILDREN)
    rss_kb = r1.ru_maxrss
    if os.uname().sysname == "Darwin":
        rss_kb = rss_kb / 1024.0
    return dt, rss_kb

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cxx", default="clang++")
    ap.add_argument("--include", action="append", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--reps", type=int, default=3)
    args = ap.parse_args()

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    rows = []
    with tempfile.TemporaryDirectory() as td:
        for layer, label in [(1, "L1_orm_db"), (2, "L1_L2_secure_db"), (4, "L1_L2_L3_L4_hardened_db")]:
            src = os.path.join(td, f"tu_{layer}.cpp")
            obj = os.path.join(td, f"tu_{layer}.o")
            with open(src, "w", encoding="utf-8") as f:
                f.write(gen_tu(layer))
            times, rsss = [], []
            for _ in range(args.reps):
                dt, rss = compile_once(args.cxx, args.include, src, obj)
                times.append(dt)
                rsss.append(rss)
            times.sort()
            rsss.sort()
            med_t = times[len(times) // 2]
            med_r = rsss[len(rsss) // 2]
            rows.append((label, args.cxx, f"{med_t:.3f}", f"{med_r:.0f}"))
            print(f"{label:26s} cxx={args.cxx} median_s={med_t:.3f} peak_rss_mb={med_r/1024:.1f}")

    with open(args.out, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["config", "compiler", "median_compile_s", "peak_rss_kb"])
        w.writerows(rows)

if __name__ == "__main__":
    main()
