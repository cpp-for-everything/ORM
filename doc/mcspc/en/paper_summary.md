# 4-Layer Defense-in-Depth at the C++23 Compile-Time Data-Access Boundary

English technical summary extracted from the upgraded MCSPC13 Master's thesis on top of
`cpp-for-everything/ORM`.

## Core research question

How much of the data-access threat surface across heterogeneous data stores can be eliminated at
compile time, and where must compile-time enforcement hand off to cryptographic and runtime
controls?

## Architecture

- **Layer 1 (`orm::db` + `orm::migrate`):** Compile-time query IR with typed placeholders across 7
  backends (SQLite, PostgreSQL, MariaDB, MongoDB, Redis, Cassandra, Neo4j), length-only typed
  `IN`/`NOT IN` lists, and runtime-allowlisted DDL migrations.
- **Layer 2 (`secure_db` + `runtime_policy_db`):** Inline `orm::property` sensitivity tags
  (`public_`, `internal`, `pii`, `secret`), fail-closed `entity_policy`, compile-time AST checks
  across projections, `JOIN ON`, `WHERE`, `GROUP BY`, `ORDER BY`, `UPDATE SET`, and `INSERT`, and
  automatic conjunctive tenant scoping (plus an equivalent runtime-role fallback mode).
- **Layer 3 (`crypto_db`):** OpenSSL 3+ EVP AES-256-GCM field encryption with domain-separated AAD
  (`table|column|tenant_id`), portable UTF-8 envelopes `v1:<key_id>:<b64>`, key rotation via
  `KeyProvider`/`InMemoryKeyring`, HKDF-SHA256 subkey separation, HMAC-SHA256 blind indexes, and
  compile-time rejection of invalid/leaky predicates on ciphertext.
- **Layer 4 (`audited_db` + `orm_audit_verify`):** Canonical compile-time query fingerprints,
  zero-PII salted SHA-256 parameter digests, SHA-256 hash chain, configurable Ed25519 signing
  (`per_entry` or `checkpoint_batched`), external root anchor export, and offline CLI verifier.

## Defects discovered and fixed

1. Unbound literal operands (November 2026): silently read as NULL; now rejected at compile time.
2. Unused `to_sql_literal` escaping path in MySQL (November 2026): removed.
3. Unparenthesized SQL compound rules (December 2026): `lhs OR rhs` combined with conjunctive
   `AND tenant_id = ?` enabled cross-tenant precedence bypass across SQLite, PostgreSQL, and
   MySQL; fixed by parenthesizing compound rules.
4. Dropped explicit `.join()` clauses in SQLite (December 2026): discovered by
   `multishape_sqlite`; fixed via `render_explicit_joins_sqlite` with table-qualified raw member
   pointers.

## Verified empirical results

- **Local suite (macOS, AppleClang 21, LLVM Clang, OpenSSL 3.6.4, SQLite 3.54.0):** 104/104
  `security` tests pass (46 compile checks, Layers 1 to 4 SQLite tests, audit tamper tests, fuzz
  seed replay).
- **SQLite Layer 1 extensions:** blind oracle 5/5 naive compromised vs. 0/5 ORM; multi-shape
  (`UPDATE`/`DELETE`/`JOIN`) 66 pairs, 8 naive compromised vs. 0/66 ORM; migration differential
  140 runs (22 SQL corpus, 5 identifier corpus, 8 constructed), 7 naive compromised vs. 140 refused.
- **Existing server evidence (December 2026 live Docker `test-all`, Ubuntu 24.04, GCC 13.3, OpenSSL 3.0.13):**
  114/114 `security` tests pass (46/46 GCC compile checks, 7/7 conclusive differential backends:
  SQLite 4/22, PostgreSQL 15.18 2/22, MariaDB 10.11.17 2/24, MongoDB 7.0.37 2/15, Redis 7.2.14 2/5,
  Neo4j 5.26.35 2/6, Cassandra 4.1.11 2/4 via `paired_cql_003_004`; 0 ORM effects on all 98 pairs).
  Pairwise blind oracle: SQLite 5/5, PostgreSQL 5/5 (4 bool, 1 time), MariaDB 5/5 (4 bool, 1 time),
  MongoDB 2/2 naive compromised vs. 0 ORM (Neo4j 0/2 inconclusive). Migrations: 428 total runs
  across SQLite/PostgreSQL/MariaDB, 14 naive compromised, 0 ORM unsafe. Live
  `security.layers.{postgresql,mongodb}` passed.
- **Additional defect discovered during live Docker run:** `cassandra_live.hpp` did not translate
  `"&&"` to `"AND"` in `translate_operator`; fixed and re-verified live on Cassandra 4.1.11.
- **libFuzzer (60s/target, ASan + UBSan):**
  - `ddl_allowlist`: 2,336,199 execs (38,298/s), 94 corpus files, 0 crashes.
  - `aead_envelope`: 4,402,586 execs (72,173/s), 150 corpus files, 0 crashes.
  - `audit_verifier`: 14,694,614 execs (240,895/s), 361 corpus files, 0 crashes.
- **Ablation latency (SQLite in-memory, 1,000 iters, microseconds):**
  - L1 baseline: median 1.54 (p99 2.00)
  - L1+L2 compile-time: median 1.50 (p99 1.62)
  - L1+L2 runtime policy: median 1.50 (p99 1.62)
  - L1+L3 AEAD + blind index: median 6.46 (p99 8.12)
  - L1+L4 audit batched (N=64): median 5.17 (p99 51.29)
  - L1+L4 audit per-entry: median 48.29 (p99 67.46)
  - Full `hardened_db` batched (N=64): median 9.42 (p99 51.83)
  - Full `hardened_db` per-entry: median 51.88 (p99 70.88)
- **Compile-time overhead (20 queries, median of 3 runs):**
  - AppleClang: 0.836 s / 185.7 MB (L1), 0.782 s / 189.7 MB (L1+L2), 0.986 s / 211.2 MB (L1-L4)
  - LLVM Clang: 0.965 s / 261.4 MB (L1), 0.969 s / 275.2 MB (L1+L2), 1.203 s / 296.6 MB (L1-L4)

## Two Q1/Q2 research paper candidates for Orch (Track B policy)

Author block (Track B, active regime `option_a`):
- Name: `Alex Tsvetanov`
- ORCID: `0009-0001-8369-150X`
- Affiliation: `Independent Researcher, Sofia, Bulgaria`
- Email: `<personal-domain-email>` (must be supplied before submission; never `@tu-sofia.bg`,
  `@acronis.com`, `@chaos.com`, or `@ieee.org`)
- Funding / venue rule: prefer $0 traditional subscription or hybrid Q1/Q2 routes.

### Paper A: `orm-polyglot-compile-security`
- **Title:** Eliminating Injection and Broken Access Control Across Heterogeneous Data Stores via
  C++23 Compile-Time Query Types
- **Target venues:** `cose` (*Computers & Security*, Q1, $0 hybrid; focus on applied systems
  security, type-level enforcement, differential evaluation, and forensic auditability; avoid pure
  cryptology per COSE scope rules), `jss` (*Journal of Systems and Software*, Q1), `jcl`
  (*Journal of Computer Languages*, Q2).
- **Slice:** `lib/include/ORM/security/{access_control,secure_db,runtime_policy_db}.hpp`,
  `security/compile_fail/`, `security/runtime/differential_*.cpp`.

### Paper B: `orm-security-boundary-cost`
- **Title:** Quantifying the Compile-Time to Runtime Security Boundary in Polyglot Data-Access Layers
- **Target venues:** `jss` (Q1), `jsa` (*Journal of Systems Architecture*, Q1), `spe`
  (*Software: Practice and Experience*, Q2).
- **Slice:** `benchmarks/bench_security_layers.cpp`, `security/tools/measure_compile_overhead.py`,
  `security/fuzz/`, `security/runtime/test_audit_tamper.cpp`, `security/evidence/`.

### Orch registration status
Both papers (`orm-polyglot-compile-security` and `orm-security-boundary-cost`) were registered on
`http://t5600:8470` on 30 Dec 2026 (`track_b`, `stage: extract`, `paused: true`) so they wait until
Alex pushes the new `cpp-for-everything/ORM` commits and fresh evidence to GitHub and clicks Resume.
