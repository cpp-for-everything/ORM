# Threat model

Scope: the full 4-layer data-access boundary of `ORM`, across seven supported backends. Companion
to [`SECURITY.md`](../SECURITY.md). Where an empirical result comes from the November 2026 Docker
CI run versus the December 2026 local macOS run (or is pending the next Docker CI run), this
document states so explicitly.

---

## 1. Protected assets

1. **Command structure integrity (Layer 1).** Attacker input supplies values, never SQL/CQL/Cypher/
   BSON/RESP syntax, identifiers, or query shape.
2. **Authorization and tenant confidentiality (Layer 2).** Principals only execute granted
   operations on allowed entities, only touch columns within their clearance tier (`public_`,
   `internal`, `pii`, `secret`), and cannot read, modify, or delete another tenant's rows.
3. **Confidentiality and integrity of sensitive fields at rest (Layer 3).** A compromised database
   server, backup, or DBA sees only versioned AES-256-GCM envelopes and keyed HMAC-SHA256 blind
   indexes. Swapping ciphertexts across columns, tables, or tenants fails closed.
4. **Forensic integrity and non-repudiation of access logs (Layer 4).** An append-only audit ledger
   records canonical compile-time query fingerprints and salted parameter digests (zero raw PII),
   chained with SHA-256 and signed with `ML-DSA-65` (FIPS 204 default on OpenSSL >= 3.5) or `Ed448`
   (interim bridge on OpenSSL < 3.5, with legacy `Ed25519` verify-only) against an exportable root
   anchor.

---

## 2. Attacker model

| Level | Capability | Layer | Status |
|---|---|---|---|
| L1 | Controls query values (including blind boolean/time probes and `IN` lists) | Layer 1 | Eliminated by typed placeholders + driver parameter separation |
| L2 | Controls identifiers (table/column/order keys, DDL names) | Layer 1 + Migrate | Queries: eliminated at compile time; DDL: runtime allowlist + quoting (weaker guarantee) |
| L3 | Controls query structure (dynamic filters, raw query strings) | Layer 1 | Eliminated: query IR is a C++ type; `check_query_shape` rejects non-query types |
| L4 | Authenticated low-clearance user or cross-tenant IDOR caller | Layer 2 | Eliminated at compile time in `secure_db`; enforced dynamically in `runtime_policy_db` |
| L5 | Compromised database server, backup dump, or column/tenant swap attacker | Layer 3 | Mitigated by AES-256-GCM + domain-separated AAD + HKDF blind indexes; equality frequency leakage remains |
| L6 | Post-incident log tamperer (modify, delete, insert, reorder, truncate tail, downgrade `sig_alg`) | Layer 4 | Detected by SHA-256 chain + `sig_alg` in canonical body + `ML-DSA-65`/`Ed448` signatures (`EVP_PKEY_is_a` check) + external root anchor via `orm_audit_verify` |

---

## 3. Defects discovered and fixed during security verification

1. **Unbound literal operands (November 2026).** `field<&T::col> == value` compiled and rendered an
   unbound `?` interpreted as NULL (silent wrong results and parameter slot confusion in `UPDATE`).
   Now rejected at compile time by `detail::check_query_shape` (`compile_fail/07` to `13`).
   A comparative study (`security/probes/literal_binding_study.cpp`) also evaluated NTTP constant
   binding (`orm::study::lit`) and confirmed strict placeholder-only rejection remains simpler and
   more auditable.
2. **Unused escaping path (November 2026).** `to_sql_literal` was removed from the MySQL
   connector so zero escaping paths remain.
3. **Unparenthesized SQL compound rules (December 2026).** `sqlite_db.hpp`, `postgresql_live.hpp`,
   and `mysql_live.hpp` rendered `lhs || rhs` as `lhs OR rhs` without outer parentheses. When
   `secure_db` appended a conjunctive `AND tenant_id = ?`, SQL operator precedence bound `AND`
   tighter than `OR`, producing `lhs OR (rhs AND tenant_id = ?)` and enabling cross-tenant escape.
   All three SQL connectors now parenthesize compound rules (`(lhs OP rhs)`). Verified by
   `AccessControlSQLite.OrPredicateCannotEscapeTenantScope`.
4. **Silently dropped explicit `.join()` clauses on SQLite (December 2026).** Discovered by
   `test_blind_multishape_sqlite`: `build_select_sql` only emitted joins for inferred
   relationship queries, causing all 22 explicit `INNER JOIN` differential payloads to throw
   `no such column`. Fixed via `render_explicit_joins_sqlite` and table-qualified raw member
   pointers in `sqlite_db.hpp`.
5. **Untranslated `"&&"` operator in Cassandra (December 2026).** Discovered by the live
   two-parameter `CQL-003`/`CQL-004` differential test on Cassandra 4.1.11: `translate_operator`
   left `"&&"` untranslated instead of mapping it to `"AND"`, causing CQL syntax errors on
   compound `WHERE` clauses. Fixed in `cassandra_live.hpp`.

---

## 4. Layer-by-layer enforcement mechanisms

### Layer 1: Polyglot query syntax integrity
- SQLite (`sqlite3_prepare_v2` + `sqlite3_bind_*`), PostgreSQL (`PQexecParams`), MySQL/MariaDB
  (`MYSQL_BIND`), Cassandra (`cass_statement_bind_*`), MongoDB (BSON builder, no parsed grammar),
  Neo4j (Bolt typed parameters), Redis (hiredis length-prefixed RESP frames).
- `orm::in` / `orm::not_in` expand parameter marker count from list length only.
- `orm::migrate<DB>` validates runtime identifiers (`[A-Za-z_][A-Za-z0-9_]*`, <= 63 bytes) and
  closed type allowlist before running one statement per protocol call.

### Layer 2: Compile-time vs. runtime access control
- Inline classification on `orm::property<T, "name", sensitivity Sens = sensitivity::public_>`.
- `secure_db<DB, Principal, TenantId>` wraps `orm::db<DB>` privately with zero raw escape hatch.
  Checks `entity_policy` (fail-closed default), sensitivity clearance across all clauses
  (projection, `JOIN ON`, `WHERE`, `GROUP BY`, `ORDER BY`, `UPDATE SET`, `INSERT`), blocks manual
  caller references to managed tenant columns, and injects conjunctive tenant scoping.
- `runtime_policy_db<DB>` applies identical rules dynamically for runtime principals.

### Layer 3: Type-level client-side AEAD and blind indexes
- OpenSSL 3+ EVP AES-256-GCM, fresh 96-bit CSPRNG nonce (`RAND_bytes`), 128-bit tag, UTF-8
  envelope `v1:<key_id>:<base64(nonce12 || ct || tag16)>`.
- Domain-separated AAD: `table_name|column_name|tenant_id`.
- HKDF-SHA256 subkeys: `orm-aead-v1` (AEAD) and `orm-bidx-v1` (HMAC-SHA256 blind indexes).
- `check_crypto_predicates` rejects all predicates/ordering/grouping on `encrypted<T>` and all
  non-equality predicates/ordering/grouping on `blind_index<T>`.

### Layer 4: Tamper-evident forensic audit trail
- Compile-time canonical query fingerprints (`query_fingerprint<Query>()`) contain zero attacker
  text.
- Parameter digests hash `orm-param-v1|<seq>|<serialized_params>` with SHA-256 so no raw PII or
  credentials enter the log.
- SHA-256 hash chain + algorithm-agile signing (`ML-DSA-65` default on OpenSSL >= 3.5, `Ed448`
  bridge on OpenSSL < 3.5, legacy `Ed25519` verify-only) aligned with NIST's December 30, 2026
  accelerated transition timelines. Supports `per_entry` or `checkpoint_batched` mode and external
  root anchor export.
- `sig_alg` is bound inside `canonical_body`, and `verify_b64` verifies `EVP_PKEY_is_a` matches the
  declared algorithm to block algorithm-confusion downgrades.
- Layer 3 (`AES-256-GCM`, `HKDF-SHA256`, `HMAC-SHA256`) is unaffected by the December 30, 2026
  NIST transition timelines.
- Offline CLI `orm_audit_verify` supports `--pqc-only` and `--reject-legacy-ed25519`, and detects
  modification (10), invalid signature / wrong key (11), deletion/insertion/chain break (12),
  reordering (13), tail truncation (14), malformed JSONL (15), and disallowed/unknown algorithm (16).

---

## 5. Residual risk and honest limits

1. Dynamic schemas/identifiers are unsupported by design.
2. Application-code second-order injection is out of scope.
3. Compiler, OpenSSL `libcrypto`, and database client drivers are in the trusted computing base.
4. Blind indexes leak equality frequency within a tenant; encrypted strings are not length-padded.
5. `MySQL`/`MariaDB` DDL cannot be rolled back on partial migration failure.
6. `blind_neo4j` (2 constructed Cypher boolean pairs) returned 0/2 naive compromises and is
   reported as inconclusive. All 7 of 7 main differential backends are conclusive (`naive >= 2`,
   `orm == 0`).

---

## 6. Verification evidence map

- Compile-fail suite: `security/compile_fail/00` to `45` (46 tests, 100% pass on both AppleClang 21
  and Ubuntu 24.04 GCC 13.3).
- Full live Docker suite (`test-all`): **114/114 tests passed**, including all 7 main
  differential backends conclusive (Cassandra 4.1.11 via `paired_cql_003_004`), pairwise blind
  oracle (SQLite/PostgreSQL/MariaDB/MongoDB conclusive, Neo4j inconclusive), migrations
  (428 total runs across SQLite/PostgreSQL/MariaDB, 14 naive compromised, 0 ORM unsafe), and
  live `security.layers.{postgresql,mongodb}`.
- Fuzzing (libFuzzer, ASan + UBSan, 60s per target): `security/evidence/fuzz_summary.txt`.
- Ablation and compile-overhead benchmarks: `security/evidence/benchmarks/`.
