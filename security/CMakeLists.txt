# ─────────────────────────────────────────────────────────────────────────────
#  Security evaluation suite (ORM_ENABLE_SECURITY=ON).
#
#  The evidence behind SECURITY.md and docs/THREAT_MODEL.md, in three parts:
#
#    compile_fail/  programs that must NOT compile, each rejected with a named
#                   diagnostic, plus controls that MUST compile. Evidence that
#                   identifiers and query structure cannot be reached from input
#                   known only at run time.
#    runtime/       SQLite tests of the documented path, and the differential
#                   test: every payload in corpus/payloads.csv sent through a
#                   deliberately naive string built query and through the ORM.
#    evidence/      what the runs produced. Written into the SOURCE tree on
#                   purpose, so a run is a reviewable diff and can be cited.
# ─────────────────────────────────────────────────────────────────────────────
include(FetchContent)
include(GoogleTest)
FetchContent_GetProperties(boost_pfr)

set(ORM_SEC_EVIDENCE "${CMAKE_CURRENT_SOURCE_DIR}/evidence")
file(MAKE_DIRECTORY "${ORM_SEC_EVIDENCE}/compile/${CMAKE_CXX_COMPILER_ID}")

# ── 1. negative compilation tests ────────────────────────────────────────────
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(_orm_sec_inc "${PROJECT_SOURCE_DIR}/lib/include|${boost_pfr_SOURCE_DIR}/include")
    if(DEFINED OPENSSL_INCLUDE_DIR AND OPENSSL_INCLUDE_DIR)
        string(APPEND _orm_sec_inc "|${OPENSSL_INCLUDE_DIR}")
    endif()

    function(orm_compile_check name expect regex)
        add_test(NAME security.compile.${name}
            COMMAND "${CMAKE_COMMAND}"
                "-DCXX=${CMAKE_CXX_COMPILER}"
                "-DCXX_ID=${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}"
                "-DSRC=${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/${name}.cpp"
                "-DINCLUDES=${_orm_sec_inc}"
                "-DROOT=${PROJECT_SOURCE_DIR}"
                "-DEXPECT=${expect}"
                "-DREGEX=${regex}"
                "-DLOG=${ORM_SEC_EVIDENCE}/compile/${CMAKE_CXX_COMPILER_ID}/${name}.log"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_compile.cmake")
        set_tests_properties(security.compile.${name} PROPERTIES LABELS "security;compile")
    endfunction()

    # Controls. They must compile, otherwise every rejection below could be
    # failing for the same unrelated reason and would prove nothing.
    orm_compile_check(00_control_wellformed       pass "")
    orm_compile_check(14_control_null_compare     pass "")
    orm_compile_check(15_control_field_compare    pass "")

    # Level 1, values.
    orm_compile_check(06_placeholder_type_mismatch fail "incompatible")

    # Level 2, identifiers.
    orm_compile_check(01_runtime_column_name        fail "constant expression|not usable in a constant")
    orm_compile_check(16_column_name_from_string    fail "deduction failed|no matching|no viable|could not convert")
    orm_compile_check(02_runtime_table_name         fail "constant expression|constexpr")
    orm_compile_check(04_runtime_member_pointer     fail "constant expression|not usable in a constant|not a valid template argument")
    orm_compile_check(17_columns_are_distinct_types fail "distinct pointer types|incompatible operand types")

    # Level 3, structure.
    orm_compile_check(03_raw_sql_string_execute    fail "this is not a query")
    orm_compile_check(05_where_raw_string          fail "constraint|not satisfied")

    # Literal operands: the defect this work found. One case per entry point.
    foreach(_c 07_literal_where_execute 08_literal_where_stream 09_literal_where_find_one
               10_literal_where_prepared 11_literal_update_set 12_literal_delete_where
               13_literal_constant)
        orm_compile_check(${_c} fail "literal operand")
    endforeach()

    # IN / NOT IN. The list has a control of its own, then one case per way a value
    # could get round the placeholder.
    orm_compile_check(18_control_list               pass "")
    orm_compile_check(19_list_literal_values        fail "no matching|no viable|deduction failed|could not convert")
    orm_compile_check(20_list_element_type          fail "incompatible element type")
    orm_compile_check(21_list_argument_type         fail "incompatible with the")
    orm_compile_check(22_list_scalar_argument       fail "incompatible with the")
    orm_compile_check(23_list_in_update_set         fail "literal operand")
    orm_compile_check(24_list_with_indexed          fail "cannot share a query")
    orm_compile_check(25_list_without_argument      fail "needs its argument")
    orm_compile_check(26_list_unsupported_connector fail "does not support IN")
    orm_compile_check(27_list_equals                fail "incompatible operand types")

    # Migrations.
    orm_compile_check(30_control_migration_declared pass "")
    orm_compile_check(28_migration_runtime_column   fail "no matching function for call to.*entity_meta_of")
    orm_compile_check(29_migration_no_ddl_path      fail "no DDL path")

    # Literal-binding comparative study (isolated prototype).
    orm_compile_check(31_literal_study_runtime_string fail "not a constant expression|cannot be used in a constant|not usable in a constant|no matching function")

    # Layer 2: RBAC, sensitivity clearance, and tenant isolation.
    orm_compile_check(32_control_secure_db_allowed     pass "")
    orm_compile_check(33_rbac_pii_projection_denied    fail "lacks clearance")
    orm_compile_check(34_rbac_secret_where_probe_denied fail "lacks clearance")
    orm_compile_check(35_rbac_order_by_pii_denied      fail "lacks clearance")
    orm_compile_check(36_rbac_update_denied            fail "lacks operation permission")
    orm_compile_check(37_rbac_delete_denied            fail "lacks operation permission")
    orm_compile_check(38_tenant_manual_override_denied fail "tenant column is managed")
    orm_compile_check(39_secure_db_no_raw_escape       fail "no member named|has no member|private")

    # Layer 3: encrypted<T> and blind_index<T> predicate gating.
    if(TARGET orm::security_crypto)
        orm_compile_check(40_control_crypto_blind_index     pass "")
        orm_compile_check(41_crypto_eq_on_encrypted_denied  fail "encrypted<T> column cannot be queried")
        orm_compile_check(42_crypto_range_on_encrypted_denied fail "encrypted<T> column cannot be queried")
        orm_compile_check(43_crypto_like_on_encrypted_denied fail "encrypted<T> column cannot be queried")
        orm_compile_check(44_crypto_order_by_encrypted_denied fail "encrypted<T> column cannot be queried")
        orm_compile_check(45_crypto_range_on_blind_index_denied fail "blind_index<T> supports only equality")
    endif()
else()
    message(STATUS "ORM security: negative compilation tests need GCC or Clang, skipped for ${CMAKE_CXX_COMPILER_ID}.")
endif()

# One migration differential: the corpus and the constructed identifier cases, through
# the four positions described in runtime/migration_differential.hpp.
function(orm_migration_differential name target labels)
    add_executable(security_migration_${name} runtime/differential_migration_${name}.cpp)
    target_link_libraries(security_migration_${name} PRIVATE ${target})
    add_test(NAME security.migration.differential.${name}
        COMMAND security_migration_${name}
            "${CMAKE_CURRENT_SOURCE_DIR}/corpus/payloads.csv"
            "${CMAKE_CURRENT_SOURCE_DIR}/corpus/identifier_cases.csv"
            "${ORM_SEC_EVIDENCE}/migration_${name}.csv"
            "${ORM_SEC_EVIDENCE}/migration_${name}_summary.txt"
            "${CMAKE_CURRENT_SOURCE_DIR}/corpus/identifier_corpus.csv")
    set_tests_properties(security.migration.differential.${name} PROPERTIES
        LABELS "security;migration;differential;${labels}"
        RESOURCE_LOCK "${name}_server"
        TIMEOUT 900)
endfunction()

# ── 2. runtime tests against SQLite ──────────────────────────────────────────
if(TARGET orm::sqlite)
    add_executable(security_sqlite_unit runtime/test_injection_sqlite.cpp)
    target_link_libraries(security_sqlite_unit PRIVATE orm::sqlite GTest::gtest_main)
    gtest_discover_tests(security_sqlite_unit
        TEST_PREFIX "security.sqlite."
        PROPERTIES LABELS "security;sqlite")

    add_executable(security_list_sqlite runtime/test_list_sqlite.cpp)
    target_link_libraries(security_list_sqlite PRIVATE orm::sqlite GTest::gtest_main)
    gtest_discover_tests(security_list_sqlite
        TEST_PREFIX "security.list."
        PROPERTIES LABELS "security;sqlite;list")

    add_executable(security_migration_sqlite_unit runtime/test_migration_sqlite.cpp)
    target_link_libraries(security_migration_sqlite_unit PRIVATE orm::sqlite GTest::gtest_main)
    gtest_discover_tests(security_migration_sqlite_unit
        TEST_PREFIX "security.migration."
        PROPERTIES LABELS "security;sqlite;migration")

    add_executable(security_differential_sqlite runtime/differential_sqlite.cpp)
    target_link_libraries(security_differential_sqlite PRIVATE orm::sqlite)
    add_test(NAME security.differential.sqlite
        COMMAND security_differential_sqlite
            "${CMAKE_CURRENT_SOURCE_DIR}/corpus/payloads.csv"
            "${ORM_SEC_EVIDENCE}/differential_sqlite.csv"
            "${ORM_SEC_EVIDENCE}/differential_sqlite_summary.txt")
    set_tests_properties(security.differential.sqlite PROPERTIES LABELS "security;sqlite;differential")

    orm_migration_differential(sqlite orm::sqlite sqlite)

    add_executable(security_blind_multishape_sqlite runtime/test_blind_multishape_sqlite.cpp)
    target_link_libraries(security_blind_multishape_sqlite PRIVATE orm::sqlite)
    add_test(NAME security.blind_multishape.sqlite
        COMMAND security_blind_multishape_sqlite
            "${CMAKE_CURRENT_SOURCE_DIR}/corpus/blind_pairs.csv"
            "${ORM_SEC_EVIDENCE}/blind_sqlite.csv"
            "${ORM_SEC_EVIDENCE}/blind_sqlite_summary.txt"
            "${CMAKE_CURRENT_SOURCE_DIR}/corpus/payloads.csv"
            "${ORM_SEC_EVIDENCE}/multishape_sqlite.csv"
            "${ORM_SEC_EVIDENCE}/multishape_sqlite_summary.txt")
    set_tests_properties(security.blind_multishape.sqlite PROPERTIES LABELS "security;sqlite;blind;multishape")

    add_executable(security_literal_binding_study probes/literal_binding_study.cpp)
    target_link_libraries(security_literal_binding_study PRIVATE orm::sqlite)
    add_test(NAME security.study.literal_binding
        COMMAND security_literal_binding_study
            "${ORM_SEC_EVIDENCE}/literal_binding_study.txt")
    set_tests_properties(security.study.literal_binding PROPERTIES LABELS "security;sqlite;study")

    add_executable(security_access_control_sqlite runtime/test_access_control_sqlite.cpp)
    target_link_libraries(security_access_control_sqlite PRIVATE orm::sqlite GTest::gtest_main)
    gtest_discover_tests(security_access_control_sqlite
        TEST_PREFIX "security.rbac."
        PROPERTIES LABELS "security;sqlite;rbac")

    if(TARGET orm::security_crypto)
        add_executable(security_crypto_sqlite runtime/test_crypto_sqlite.cpp)
        target_link_libraries(security_crypto_sqlite PRIVATE orm::sqlite orm::security_crypto GTest::gtest_main)
        gtest_discover_tests(security_crypto_sqlite
            TEST_PREFIX "security.crypto."
            PROPERTIES LABELS "security;sqlite;crypto")

        add_executable(security_hardened_e2e_sqlite runtime/test_hardened_e2e_sqlite.cpp)
        target_link_libraries(security_hardened_e2e_sqlite PRIVATE orm::sqlite orm::security_crypto GTest::gtest_main)
        gtest_discover_tests(security_hardened_e2e_sqlite
            TEST_PREFIX "security.hardened."
            PROPERTIES LABELS "security;sqlite;hardened")
    endif()
else()
    message(STATUS "ORM security: runtime tests need ORM_ENABLE_SQLITE=ON, skipped.")
endif()

# ── 2b. Layer 4 audit verifier CLI + tamper tests + fuzz targets ─────────────
if(TARGET orm::security_crypto)
    add_executable(orm_audit_verify tools/orm_audit_verify.cpp)
    target_link_libraries(orm_audit_verify PRIVATE orm::security_crypto)

    add_executable(security_audit_tamper runtime/test_audit_tamper.cpp)
    target_link_libraries(security_audit_tamper PRIVATE orm::security_crypto GTest::gtest_main)
    gtest_discover_tests(security_audit_tamper
        TEST_PREFIX "security.audit."
        PROPERTIES LABELS "security;audit")

    # Deterministic fuzz seed replay (always runs in ctest).
    add_executable(security_fuzz_replay
        fuzz/fuzz_replay.cpp
        fuzz/fuzz_ddl_allowlist.cpp
        fuzz/fuzz_aead_envelope.cpp
        fuzz/fuzz_audit_verifier.cpp)
    set_source_files_properties(fuzz/fuzz_ddl_allowlist.cpp PROPERTIES COMPILE_DEFINITIONS LLVMFuzzerTestOneInput=fuzz_ddl_entry)
    set_source_files_properties(fuzz/fuzz_aead_envelope.cpp PROPERTIES COMPILE_DEFINITIONS LLVMFuzzerTestOneInput=fuzz_aead_entry)
    set_source_files_properties(fuzz/fuzz_audit_verifier.cpp PROPERTIES COMPILE_DEFINITIONS LLVMFuzzerTestOneInput=fuzz_audit_entry)
    target_link_libraries(security_fuzz_replay PRIVATE orm::security_crypto)
    add_test(NAME security.fuzz.replay COMMAND security_fuzz_replay)
    set_tests_properties(security.fuzz.replay PROPERTIES LABELS "security;fuzz")

    option(ORM_ENABLE_FUZZING "Build libFuzzer targets (Clang with libFuzzer required)" OFF)
    if(ORM_ENABLE_FUZZING)
        foreach(_ft ddl_allowlist aead_envelope audit_verifier)
            add_executable(fuzz_${_ft} fuzz/fuzz_${_ft}.cpp)
            target_link_libraries(fuzz_${_ft} PRIVATE orm::security_crypto)
            target_compile_options(fuzz_${_ft} PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -g)
            target_link_options(fuzz_${_ft} PRIVATE -fsanitize=fuzzer,address,undefined)
        endforeach()
    endif()
endif()

# ── 3. differential tests against live servers ───────────────────────────────
#  One harness per backend, registered only when its live connector was built.
#  They need a running server, reached through the same ORM_<BACKEND>_* variables
#  as tests/integration. docker/docker-compose.yml provides them in CI.
#  A server harness fails only when a payload has an effect through the library.
#  If the naive path is never compromised it passes and the summary says the
#  comparison is inconclusive.
foreach(_b postgresql mysql mongodb redis cassandra neo4j)
    if(TARGET orm::${_b}_live)
        add_executable(security_differential_${_b} runtime/differential_${_b}.cpp)
        target_link_libraries(security_differential_${_b} PRIVATE orm::${_b}_live)
        add_test(NAME security.differential.${_b}
            COMMAND security_differential_${_b}
                "${CMAKE_CURRENT_SOURCE_DIR}/corpus/payloads.csv"
                "${ORM_SEC_EVIDENCE}/differential_${_b}.csv"
                "${ORM_SEC_EVIDENCE}/differential_${_b}_summary.txt")
        set_tests_properties(security.differential.${_b} PROPERTIES
            LABELS "security;${_b};differential;server"
            RESOURCE_LOCK "${_b}_server"
            TIMEOUT 900)
    else()
        message(STATUS "ORM security: ${_b} differential skipped, orm::${_b}_live is not built.")
    endif()
endforeach()

foreach(_b postgresql mysql)
    if(TARGET orm::${_b}_live)
        orm_migration_differential(${_b} orm::${_b}_live "${_b};server")
    endif()
endforeach()

foreach(_b postgresql mongodb)
    if(TARGET orm::${_b}_live AND TARGET orm::security_crypto)
        add_executable(security_layers_${_b} runtime/test_layers_${_b}.cpp)
        target_link_libraries(security_layers_${_b} PRIVATE orm::${_b}_live orm::security_crypto)
        add_test(NAME security.layers.${_b} COMMAND security_layers_${_b})
        set_tests_properties(security.layers.${_b} PROPERTIES
            LABELS "security;${_b};layers;server"
            RESOURCE_LOCK "${_b}_server"
            TIMEOUT 180)
    endif()
endforeach()

# ── 4. layout of the thesis PDF ──────────────────────────────────────────────
#  A clean LaTeX build says nothing about a page that holds one stranded line.
#  Needs Python with PyMuPDF. Registered only where that is present.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
    execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import fitz"
                    RESULT_VARIABLE _orm_no_fitz OUTPUT_QUIET ERROR_QUIET)
    if(_orm_no_fitz EQUAL 0)
        set(_orm_doc_tools "${PROJECT_SOURCE_DIR}/doc/mcspc/tools")
        add_test(NAME thesis.layout.selftest
            COMMAND "${Python3_EXECUTABLE}" -m unittest test_check_layout
            WORKING_DIRECTORY "${_orm_doc_tools}")
        add_test(NAME thesis.layout
            COMMAND "${Python3_EXECUTABLE}" "${_orm_doc_tools}/check_layout.py"
                    "${PROJECT_SOURCE_DIR}/doc/mcspc/bg/Main.pdf")
        set_tests_properties(thesis.layout.selftest thesis.layout PROPERTIES LABELS "thesis")
    else()
        message(STATUS "ORM security: thesis layout check needs PyMuPDF, skipped.")
    endif()
endif()
