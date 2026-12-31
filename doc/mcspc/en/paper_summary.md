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
  zero-PII salted SHA-256 parameter digests, SHA-256 hash chain, algorithm-agile signing aligned
  with NIST's December 30, 2026 transition timelines (`ML-DSA-65` FIPS 204 default on OpenSSL >= 3.5,
  `Ed448` interim bridge on OpenSSL < 3.5, legacy `Ed25519` verify-only), `sig_alg` bound inside
  the canonical body + `EVP_PKEY_is_a` anti-confusion check, external root anchor export, and
  offline CLI verifier (`--pqc-only`, `--reject-legacy-ed25519`, exit codes 10 to 16).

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

- **Local suite (macOS, AppleClang 21, LLVM Clang, OpenSSL 3.6.4, SQLite 3.54.0):** 108/108
  `security` tests pass (46 compile checks, Layers 1 to 4 SQLite tests, `ML-DSA-65`/`Ed448`/legacy
  `Ed25519` + algorithm-confusion audit tests, fuzz seed replay).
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
  - `audit_verifier`: 13,349,174 execs (218,838/s), 376 corpus files, 0 crashes (`ML-DSA-65`, `Ed448`, legacy `Ed25519`, policy flags).
- **Ablation latency & log size (SQLite in-memory, 1,000 iters, microseconds, bytes per 1,000 entries):**
  - L1 baseline: median 1.67 (p99 2.04)
  - L1+L2 compile-time: median 1.62 (p99 2.25)
  - L1+L2 runtime policy: median 1.58 (p99 2.04)
  - L1+L3 AEAD + blind index: median 6.58 (p99 8.33)
  - L1+L4 `Ed25519` batched (N=64) / per-entry: 5.29 (p99 51.79, 564 KB/1k) / 49.04 (p99 76.50, 641 KB/1k)
  - L1+L4 `Ed448` batched (N=64) / per-entry: 5.33 (p99 85.50, 563 KB/1k) / 82.88 (p99 110.92, 703 KB/1k)
  - L1+L4 `ML-DSA-65` batched (N=64) / per-entry: 5.21 (p99 357.79, 633 KB/1k) / 465.54 (IQR 320.00, p99 1,585.71, 4,967 KB/1k)
  - Full `hardened_db` (`ML-DSA-65`) batched (N=64): median 9.50 (p99 410.17, 621 KB/1k)
  - Full `hardened_db` (`ML-DSA-65`) per-entry: median 461.75 (IQR 324.63, p99 1,635.58, 4,955 KB/1k)
  - Checkpoint batching (`N=64`) cuts `ML-DSA-65` median latency **48.6x** and log size **8.0x**.
- **Compile-time overhead (20 queries, median of 3 runs, prior quiet-CPU baseline):**
  - AppleClang: 0.836 s / 185.7 MB (L1), 0.782 s / 189.7 MB (L1+L2), 0.986 s / 211.2 MB (L1-L4)
  - LLVM Clang: 0.965 s / 261.4 MB (L1), 0.969 s / 275.2 MB (L1+L2), 1.203 s / 296.6 MB (L1-L4)
  - Note: post-PQC re-run executed under high external host load (load average 88 to 105); peak RSS remained unchanged (176 to 211 MB AppleClang, 262 to 295 MB LLVM Clang). Re-run when host is idle for refreshed wall-clock figures.
- **OpenSSL 3.0.13 `Ed448` fallback verification (clean `ubuntu:24.04` Docker container, GCC 13.3, OpenSSL 3.0.13, 31 Dec 2026):** 12/12 Layer 4, hardened E2E, and fuzz-replay tests passed (including `Ed448BridgeAndPqcOnlyRejection`, `LegacyEd25519VerifyAndRejectPolicy`, and `DetectsAlgorithmConfusionDowngrade`), `orm_audit_verify --pqc-only --reject-legacy-ed25519` returned exit 15 on malformed JSONL, and `bench_security_layers` executed the `Full_hardened_ed448_*` fallback path.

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
