#!/usr/bin/env bash
# Reproducible 4-act live defense demo for the MCSPC13 Master's thesis.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
BUILD="${ORM_DEMO_BUILD:-$ROOT/build-security}"

echo "=== Act 1: Compile-time rejections (Layer 1, Layer 2, Layer 3) ==="
ctest --test-dir "$BUILD" -R "security\.compile\.(03_raw_sql_string_execute|33_rbac_pii_projection_denied|43_crypto_like_on_encrypted_denied)$" --output-on-failure

echo ""
echo "=== Act 2: Live SQLite injection & blind oracle (naive compromised vs ORM safe) ==="
ctest --test-dir "$BUILD" -R "security\.(differential|blind_multishape)\.sqlite$" --output-on-failure

echo ""
echo "=== Act 3: Ciphertext-only storage, AAD swap rejection & key rotation ==="
ctest --test-dir "$BUILD" -R "security\.crypto\." --output-on-failure

echo ""
echo "=== Act 4: Forensic audit tamper detection (orm_audit_verify CLI + unit suite) ==="
ctest --test-dir "$BUILD" -R "security\.(audit|hardened)\." --output-on-failure

TMPDIR_DEMO="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_DEMO"' EXIT
printf '{corrupted-json\n' > "$TMPDIR_DEMO/tampered.jsonl"
printf -- '-----BEGIN PUBLIC KEY-----\nMCowBQYDK2VwAyEA\n-----END PUBLIC KEY-----\n' > "$TMPDIR_DEMO/pub.pem"
set +e
"$BUILD/security/orm_audit_verify" --log "$TMPDIR_DEMO/tampered.jsonl" --pubkey "$TMPDIR_DEMO/pub.pem"
RC=$?
set -e
echo "orm_audit_verify returned exit code $RC (expected 15 for malformed JSON)"
test "$RC" -eq 15
echo "=== All 4 defense demo acts completed cleanly ==="
