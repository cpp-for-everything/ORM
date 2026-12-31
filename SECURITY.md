# Security policy

## Reporting a vulnerability

Open a [private security advisory](https://github.com/cpp-for-everything/ORM/security/advisories/new)
rather than a public issue. Include the backend, a minimal reproducing entity and query, and the
version or commit.

Please report anything that lets attacker controlled input change the **structure** of a query,
bypass access or tenant isolation policy, leak plaintext from an `encrypted<T>` column, or alter
a signed audit ledger without detection.

## Four-layer defense-in-depth architecture

This library enforces four composable security layers at the data-access boundary. Each layer can
be used standalone or composed through `orm::security::hardened_db<DB, Principal, TenantId>`.

| Layer | Component | Guarantee | Enforcement time |
|---|---|---|---|
| 1 | `orm::db` + `orm::migrate` | Structural query integrity across 7 heterogeneous backends; typed `IN`/`NOT IN` lists; allowlisted DDL | Compile time (queries), run time (DDL) |
| 2 | `orm::security::secure_db` (`runtime_policy_db` comparison mode) | RBAC operation permissions, inline `orm::property` sensitivity gating, automatic conjunctive tenant scoping | Compile time (`secure_db`), run time (`runtime_policy_db`) |
| 3 | `orm::security::crypto_db` | AES-256-GCM field encryption with domain-separated AAD (`table|column|tenant_id`), key rotation, HKDF-SHA256 blind indexes | Compile time (predicate rules), cryptographic run time |
| 4 | `orm::security::audited_db` + `orm_audit_verify` | Canonical compile-time query fingerprints, zero-PII SHA-256 parameter digests, SHA-256 hash chain, algorithm-agile signing (`ML-DSA-65` default on OpenSSL >= 3.5, `Ed448` interim bridge on OpenSSL < 3.5, legacy `Ed25519` verify-only), external root anchor | Compile time (fingerprints), cryptographic run time / offline |

## Layer 1: Query syntax integrity

> **Attacker controlled input can supply values to a query. It cannot change the query's shape,
> its target table, its projected columns, or the command being issued.**

| Part of a query | Origin | Can runtime input reach it? |
|---|---|---|
| Table and column names | `constexpr` member pointer metadata | **No** |
| Query shape (select, where, join, order) | C++ types in the query IR | **No** |
| Values | typed positional placeholders, `orm::Placeholder<T>` / `orm::ph<T, _N>` | **Yes, as data only** |
| List marker count (`IN` / `NOT IN`) | `std::vector<T>::size()` for `orm::PlaceholderList<T>` | **Length only, never elements** |

Each connector uses the strongest separation mechanism its driver provides:

| Backend | Mechanism | Kind |
|---|---|---|
| PostgreSQL | `PQexecParams` with parameter arrays | server side binding |
| MySQL (MariaDB) | `MYSQL_BIND` prepared statements | server side binding |
| SQLite | `sqlite3_prepare_v2` plus `sqlite3_bind_*` | server side binding |
| Cassandra | `cass_statement_bind_*` | server side binding |
| MongoDB | bsoncxx/libmongoc document builder | structural, no query text is parsed |
| Neo4j | Bolt parameters via `neo4j_map_entry` | driver level typed parameters |
| Redis | hiredis `%s` and argv forms | protocol level, length prefixed encoding |

### Gaps found and closed

1. **Unbound literal operands (November 2026).** Writing `field<&T::col> == value` compiled and
   rendered an unbound marker read as NULL. Rejected at compile time by
   `detail::check_query_shape` (`connector/param_check.hpp`).
2. **Unused escaping path (November 2026).** `to_sql_literal` in the MySQL connector was removed.
   No connector contains an escaping path.
3. **Unparenthesized SQL compound rules (December 2026).** `render_rule` in `sqlite_db.hpp`,
   `postgresql_live.hpp`, and `mysql_live.hpp` emitted `lhs OR rhs` without parentheses, allowing
   a caller `OR` predicate to break precedence against an appended conjunctive `AND tenant_id = ?`
   filter. Compound rules are now parenthesized across all three SQL connectors.
4. **Dropped explicit `.join()` clauses on SQLite (December 2026).** Caught by the new
   multi-shape differential harness (`multishape_sqlite`). `build_select_sql` now emits explicit
   `.join()` clauses with table-qualified raw member pointers.
5. **Untranslated `"&&"` operator in Cassandra (December 2026).** Caught by the new two-parameter
   live Cassandra differential test (`paired_cql_003_004`). `cass_live_detail::translate_operator`
   now maps `"&&"` to `"AND"`.

## Layer 2: Access control, PII gating, and tenant isolation

`orm::property<T, "name", sensitivity Sens = sensitivity::public_>` adds an optional inline
classification tier (`public_`, `internal`, `pii`, `secret`). Existing two-argument declarations
remain source-compatible.

`orm::security::secure_db<DB, Principal, TenantId>` wraps `orm::db<DB>` privately (no public
`db()` or `connection()` escape hatch). It checks entity operation permissions (`entity_policy`,
fail-closed by default), column clearance across projections, `JOIN ON`, `WHERE`, `GROUP BY`,
`ORDER BY`, `UPDATE SET`, and `INSERT`, rejects manual references to managed tenant columns, and
appends a conjunctive tenant predicate (and stamps `tenant_id` on `INSERT`).

`orm::security::runtime_policy_db<DB>` evaluates the identical policy dynamically for runtime
principals, throwing `orm::security::access_denied` on violation.

## Layer 3: Client-side AEAD encryption and blind indexes

`orm::encrypted<T>` stores a portable UTF-8 envelope
`v1:<key_id>:<base64(nonce12 || ciphertext || tag16)>` using OpenSSL 3+ EVP AES-256-GCM with a
fresh 96-bit CSPRNG nonce per write and domain-separated AAD `table_name|column_name|tenant_id`.
Key rotation is supported via `KeyProvider` / `InMemoryKeyring`.

`orm::blind_index<T>` stores a lowercase 64-char hex HMAC-SHA256 digest using an HKDF-SHA256
subkey distinct from the AEAD subkey (`orm-bidx-v1` vs. `orm-aead-v1`).

Compile-time rules (`check_crypto_predicates`):
- Any predicate (`==`, `!=`, `<`, `<=`, `>`, `>=`, `LIKE`, `IN`, `NOT IN`), `ORDER BY`, or
  `GROUP BY` on raw `encrypted<T>` is rejected at compile time.
- Only equality (`==`, `!=`, `IN`, `NOT IN`) is permitted on `blind_index<T>`; ordering, pattern
  matching, `ORDER BY`, and `GROUP BY` are rejected at compile time.

Wire hooks (duck-typed `.wire()`) are wired in SQLite, PostgreSQL, and MongoDB.

## Layer 4: Tamper-evident forensic audit trail

`orm::security::AuditLogger` records append-only JSONL entries containing:
- canonical compile-time query fingerprint (`SELECT:table[cols]:WHERE(...)`),
- salted SHA-256 parameter digest (never raw PII or credentials),
- principal, tenant, outcome (`OK`, `ACCESS_DENIED`, `CRYPTO_ERROR`, `MIGRATION_REFUSED`, `ERROR`),
  row count, and duration,
- SHA-256 hash chain (`prev_hash` -> `entry_hash`),
- algorithm-agile signing aligned with NIST's December 30, 2026 accelerated transition timelines:
  - `ML-DSA-65` (FIPS 204): default on OpenSSL >= 3.5.0, acceptable across all horizons.
  - `Ed448`: interim bridge on OpenSSL < 3.5.0 (acceptable through 2028, deprecated from 2029).
  - `Ed25519`: deprecated now, disallowed for new signatures after December 31, 2027; retained
    strictly for legacy verification and ablation baselines.
- Each JSONL entry and anchor records `"sig_alg"` inside the hashed canonical body, and
  `verify_b64` checks `EVP_PKEY_is_a` to block algorithm-confusion downgrades.
- Signing supports `per_entry` or `checkpoint_batched` mode (plus exportable root anchor JSON).
  Because `ML-DSA-65` signatures are 3,309 bytes (versus 64 bytes for `Ed25519`), batching at
  `N = 64` reduces log size 8.0x (4.96 MB to 0.62 MB per 1,000 entries) and median latency 48.6x.

Layer 3 (`AES-256-GCM`, `HKDF-SHA256`, `HMAC-SHA256`) is unaffected by the December 30, 2026
NIST transition timelines.

The standalone offline verifier `orm_audit_verify` checks logs against a public key and
optional anchor, supports `--pqc-only` and `--reject-legacy-ed25519` policy flags, prints the
verified algorithm list on success, and returns distinct exit codes for modification (10), invalid
signature (11), sequence/chain break (12), reordering (13), tail truncation (14), malformed JSONL
(15), and disallowed/unknown signature algorithm (16).

## Migrations and DDL

`orm::migrate<DB>` treats all identifier and type inputs (including names read back from a live
database) as untrusted: identifiers must match `[A-Za-z_][A-Za-z0-9_]*` (<= 63 bytes) and are
quoted; types must come from a closed allowlist (`INTEGER`, `BIGINT`, `SMALLINT`, `REAL`,
`DOUBLE PRECISION`, `BOOLEAN`, `TEXT`, `BLOB`, `VARCHAR(n)`). Statements execute one per protocol
call, and `DROP COLUMN` requires `destructive_ops::allow`. Available on SQLite, PostgreSQL, and
MySQL.

## Known boundaries

1. **Dynamic schemas and runtime-chosen identifiers** remain unsupported by design.
2. **Application-level second-order injection** (reading data and interpolating it elsewhere) is
   outside the ORM boundary. The library's own migration read-back path is covered.
3. **Trusted computing base:** compiler, OpenSSL 3+ `libcrypto`, and database client drivers are
   trusted. Key management outside `InMemoryKeyring` (HSM/KMS) is out of scope.
4. **Access patterns and leakage:** blind indexes intentionally leak equality frequency within a
   tenant. Encrypted column lengths are not padded.
5. **Denial of service** via expensive queries is out of scope.

## Verification status

### Verified locally (macOS, AppleClang 21 + Homebrew LLVM Clang, OpenSSL 3.6.4, SQLite 3.54.0)

- **108 of 108 `security` ctest cases pass:**
  - **46 compile checks** (including controls and named diagnostics across Layer 1, literal
    study, Layer 2 RBAC/tenant, and Layer 3 crypto predicates).
  - **SQLite Layer 1 differential:** 22 applicable payloads, 4 naive compromised, 0 ORM effects.
  - **SQLite pairwise blind oracle:** 5 pairs, 5 naive `COMPROMISED_BLIND_BOOL`, 0 ORM.
  - **SQLite multi-shape (`UPDATE`, `DELETE`, `JOIN`):** 66 pairs, 8 naive compromised, 0 ORM.
  - **SQLite migration differential:** 35 inputs (22 SQL corpus, 5 identifier corpus, 8 constructed)
    times 4 positions = 140 runs; 7 naive compromised (constructed), 140 refused by ORM.
  - **Literal binding study:** `security/evidence/literal_binding_study.txt`.
  - **Layer 2 RBAC/tenant/OR-non-bypass SQLite suite:** 4/4 tests pass.
  - **Layer 3 AEAD/AAD-swap/key-rotation/blind-index SQLite suite:** 4/4 tests pass.
  - **Layer 4 audit tamper suite (`ML-DSA-65`, `Ed448`, legacy `Ed25519`, algorithm-confusion
    rejection, policy flags) + Hardened E2E SQLite suite:** 12/12 tests pass.
  - **Deterministic fuzz seed replay:** passes for all 3 runtime boundaries.
- **Ablation benchmarks:** `security/evidence/benchmarks/ablation_sqlite.csv`,
  `compile_overhead_appleclang.csv`, `compile_overhead_llvm_clang.csv`.
- **libFuzzer (60s per target, ASan + UBSan):** see `security/evidence/fuzz_summary.txt`.

### Verified live server evidence (Docker `test-all`, Ubuntu 24.04, GCC 13.3, OpenSSL 3.0.13, December 2026)

All **114 of 114** `security` ctest cases passed (46/46 GCC compile checks, SQLite, all 6 live
server differentials, 3 migration differentials, and live PostgreSQL/MongoDB Layers 2 to 4):

| Backend (server) | Applicable | Naive compromised | Library with any effect | Conclusive |
|---|---|---|---|---|
| SQLite 3.45.1 | 22 | 4 | 0 | yes |
| PostgreSQL 15.18 | 22 | 2 | 0 | yes |
| MySQL (MariaDB 10.11.17) | 24 | 2 | 0 | yes |
| MongoDB 7.0.37 | 15 | 2 | 0 | yes |
| Redis 7.2.14 | 5 | 2 | 0 | yes |
| Cassandra 4.1.11 | 4 | 2 (`paired_cql_003_004`) | 0 | yes |
| Neo4j 5.26.35 | 6 | 2 (`LOAD CSV`) | 0 | yes |

**Pairwise blind-injection oracle (live Docker):**
- SQLite 3.45.1: 5/5 naive `COMPROMISED_BLIND_BOOL`, 0/5 ORM.
- PostgreSQL 15.18: 5/5 naive (4 bool, 1 time), 0/5 ORM.
- MariaDB 10.11.17: 5/5 naive (4 bool, 1 time), 0/5 ORM.
- MongoDB 7.0.37: 2/2 naive `COMPROMISED_BLIND_BOOL`, 0/2 ORM.
- Neo4j 5.26.35: 0/2 naive, 0/2 ORM (**inconclusive**).

**Migration differentials (live Docker, SQL + sourced identifier + constructed inputs):**
- SQLite 3.45.1: 140 runs, 7 naive compromised (constructed), 140/140 refused by ORM.
- PostgreSQL 15.18: 140 runs, 4 naive compromised (constructed, incl. 1 second-order), 140/140 refused.
- MariaDB 10.11.17: 148 runs, 3 naive compromised (constructed, incl. 1 second-order), 145 refused / 3 skipped.

**Live Layers 2 to 4 end-to-end (`hardened_db`):**
- `security.layers.postgresql`: **PASSED** (ciphertext-only storage, OR non-bypass, blind index, zero-PII audit).
- `security.layers.mongodb`: **PASSED** (ciphertext-only storage, OR non-bypass, blind index, zero-PII audit).

**OpenSSL 3.0.13 `Ed448` fallback verification (clean `ubuntu:24.04` Docker container, GCC 13.3, OpenSSL 3.0.13, December 31, 2026):**
- **12 of 12** Layer 4, hardened E2E, and fuzz-replay tests **PASSED** (`HardenedE2ESQLite.AllFourLayersComposeCleanly`, all 10 `AuditTamper.*` tests including `Ed448BridgeAndPqcOnlyRejection`, `LegacyEd25519VerifyAndRejectPolicy`, and `DetectsAlgorithmConfusionDowngrade`, plus `security.fuzz.replay`).
- `orm_audit_verify --pqc-only --reject-legacy-ed25519` smoke check returned exit code 15 on malformed JSONL.
- `bench_security_layers` executed the `Full_hardened_ed448_{batched_64,per_entry}` fallback path cleanly.

Full threat model analysis is in [`docs/THREAT_MODEL.md`](docs/THREAT_MODEL.md).
