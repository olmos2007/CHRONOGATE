# Host build: portable core, unit tests and the host simulation tool.
# The QNX processes are built with qnx/Makefile (qcc), not with this file.
cmake_minimum_required(VERSION 3.16)
project(chronogate C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

add_compile_definitions(_POSIX_C_SOURCE=200809L)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror)
endif()

option(CG_SANITIZE "Build tests with address/undefined sanitizers" ON)

add_library(cg_core STATIC
  core/cg_events.c
  core/cg_sequence.c
  core/cg_clock.c
  core/cg_config.c
  core/cg_alignment.c
  core/cg_core.c
  core/cg_dispatch.c
  core/cg_log.c
  core/cg_time.c
  core/cg_sha256.c
  core/cg_summary.c
  core/cg_runio.c
  core/cg_client.c
  core/cg_client_fsm.c
  core/cg_calib.c
  core/cg_generation.c
  core/cg_budget.c
  core/cg_ring.c
  simulator/cg_scenario.c
  replay/cg_scenario_io.c
  replay/cg_batcher.c
)
target_include_directories(cg_core PUBLIC include)

if(CG_SANITIZE AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(cg_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(cg_core PUBLIC -fsanitize=address,undefined)
endif()

add_executable(cg_host_sim host/cg_host_sim.c)
target_link_libraries(cg_host_sim PRIVATE cg_core)
# Test-only mutant: ties between two member samples go to the later one. Used by the run_diff test as a
# known implementation change that moves selections without changing the totals.
get_target_property(CG_CORE_SOURCES cg_core SOURCES)
add_executable(cg_host_sim_tie_later host/cg_host_sim.c ${CG_CORE_SOURCES})
target_include_directories(cg_host_sim_tie_later PRIVATE include)
target_compile_definitions(cg_host_sim_tie_later PRIVATE CG_TEST_TIE_LATER=1)
if(CG_SANITIZE AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(cg_host_sim_tie_later PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(cg_host_sim_tie_later PRIVATE -fsanitize=address,undefined)
endif()
add_executable(cg_runcheck tools/cg_runcheck.c)
target_link_libraries(cg_runcheck PRIVATE cg_core)

add_executable(cg_monotime tools/cg_monotime.c)

# Command arbiter for an untrusted controller (docs/avionics.md): a separate library and process.
# It does not link the monitor core and the monitor does not link it; it only reads verdicts.
add_library(cg_arbiter STATIC arbiter/cg_arbiter.c arbiter/cg_arbiter_wire.c)
target_include_directories(cg_arbiter PUBLIC include)
if(CG_SANITIZE AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(cg_arbiter PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(cg_arbiter PUBLIC -fsanitize=address,undefined)
endif()
add_executable(cg_arbiter_host arbiter/cg_arbiter_host.c)
target_link_libraries(cg_arbiter_host PRIVATE cg_arbiter)

enable_testing()
foreach(t protocol sequence clock alignment core dispatch config scenario time client summary p1 swiss budget log lifecycle client_fsm generation)
  add_executable(test_${t} tests/unit/test_${t}.c)
  target_link_libraries(test_${t} PRIVATE cg_core)
  target_include_directories(test_${t} PRIVATE tests/unit)
  add_test(NAME ${t} COMMAND test_${t} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
endforeach()
# V3.3 B2: split/batch differential fuzz with automatic assertions (3000 seeded scenarios)
add_executable(test_split_fuzz tests/unit/test_split_fuzz.c)
target_link_libraries(test_split_fuzz PRIVATE cg_core)
target_include_directories(test_split_fuzz PRIVATE tests/unit)
add_test(NAME split_fuzz COMMAND test_split_fuzz 3000 WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(split_fuzz PROPERTIES LABELS "slow")
# Hardening: seeded wire fuzzing of both ends of the protocol (dispatcher invariants, client reply checks)
add_executable(test_wire_fuzz tests/unit/test_wire_fuzz.c)
target_link_libraries(test_wire_fuzz PRIVATE cg_core)
target_include_directories(test_wire_fuzz PRIVATE tests/unit)
add_test(NAME wire_fuzz COMMAND test_wire_fuzz 100000 WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
# Command arbiter: every rule on hand-made frames, the float boundary, invariants over 200000 random frames
add_executable(test_arbiter tests/unit/test_arbiter.c)
target_link_libraries(test_arbiter PRIVATE cg_arbiter m)
target_include_directories(test_arbiter PRIVATE tests/unit)
add_test(NAME arbiter COMMAND test_arbiter WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
# Shared-memory request ring of the optional QNX "ring" transport: protocol, hostile peers, two threads
find_package(Threads REQUIRED)
add_executable(test_async_log tests/unit/test_async_log.c core/cg_async_log.c)
target_link_libraries(test_async_log PRIVATE cg_core Threads::Threads)
add_test(NAME async_log COMMAND test_async_log)
add_executable(test_ring tests/unit/test_ring.c)
target_link_libraries(test_ring PRIVATE cg_core Threads::Threads)
target_include_directories(test_ring PRIVATE tests/unit)
add_test(NAME ring COMMAND test_ring 200000 WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# ---------------------------------------------------------------------------
# End-to-end host cases (tests/e2e/run_case.cmake): pass/fail is decided by the exit code,
# sanitizer output and cg_runcheck - never by matching text on stdout (audit P0-07).
set(CG_SAN_ENV "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1;ASAN_OPTIONS=halt_on_error=1:detect_leaks=1")

function(cg_add_e2e name expect)
  cmake_parse_arguments(E "" "PREP;EXPECT_STDERR;ANOMALIES" "ARGS" ${ARGN})
  set(out ${CMAKE_BINARY_DIR}/e2e/${name})
  # ';' would split the -D argument inside add_test(); pass lists with '|' instead
  string(REPLACE ";" "|" args "${E_ARGS};-o;${out};-r;${name}")
  set(check_args "--host")
  if(DEFINED E_ANOMALIES)
    set(check_args "--host|--expect-anomalies|${E_ANOMALIES}")
  endif()
  set(cmd ${CMAKE_COMMAND} -DSIM=$<TARGET_FILE:cg_host_sim> "-DARGS=${args}" -DOUT=${out} -DEXPECT=${expect}
          -DCHECK=$<TARGET_FILE:cg_runcheck> "-DCHECK_ARGS=${check_args}")
  if(E_PREP)
    list(APPEND cmd -DPREP=${E_PREP})
  endif()
  if(E_EXPECT_STDERR)
    list(APPEND cmd "-DEXPECT_STDERR=${E_EXPECT_STDERR}")
  endif()
  list(APPEND cmd -P ${CMAKE_SOURCE_DIR}/tests/e2e/run_case.cmake)
  add_test(NAME e2e_${name} COMMAND ${cmd} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(e2e_${name} PROPERTIES ENVIRONMENT "${CG_SAN_ENV}")
endfunction()

# Positive runs: exit 0, COMPLETE summaries, cg_runcheck accepts, exact anomaly count.
cg_add_e2e(normal success ARGS -c config/normal.conf ANOMALIES 1)
cg_add_e2e(demo success ARGS -c config/demo.conf ANOMALIES 31)
cg_add_e2e(demo_batched success ARGS -c config/demo.conf -p 20 -b 8)
# A capture 20 s before the run start is anomalous but representable: the run completes.
cg_add_e2e(p0_01_capture_before_epoch success ARGS -c config/normal.conf -s tests/fixtures/p0_01_capture_before_epoch.csv)

# P0-01: unrepresentable scenario times stop the run before it starts, without UB.
cg_add_e2e(p0_01_capture_int64_max failure ARGS -c config/normal.conf -s tests/fixtures/p0_01_capture_int64_max.csv
           EXPECT_STDERR "capture_offset")
cg_add_e2e(p0_01_capture_int64_min failure ARGS -c config/normal.conf -s tests/fixtures/p0_01_capture_int64_min.csv
           EXPECT_STDERR "capture_offset")
cg_add_e2e(p0_01_send_uint64_max failure ARGS -c config/normal.conf -s tests/fixtures/p0_01_send_uint64_max.csv
           EXPECT_STDERR "send_offset")
# P0-06/P0-07: a real write error (ENOSPC) must fail the run although STATS is printed.
if(EXISTS /dev/full)
  cg_add_e2e(p0_06_io_failure_devfull failure PREP devfull ARGS -c config/normal.conf)
endif()

# cg_runcheck must reject damaged or inconsistent run directories (T12, T18).
add_test(NAME runcheck_negative
         COMMAND ${CMAKE_COMMAND} -DSIM=$<TARGET_FILE:cg_host_sim> -DCHECK=$<TARGET_FILE:cg_runcheck>
                 -DWORK=${CMAKE_BINARY_DIR}/e2e/runcheck_negative -P ${CMAKE_SOURCE_DIR}/tests/e2e/runcheck_negative.cmake
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(runcheck_negative PROPERTIES ENVIRONMENT "${CG_SAN_ENV}")
# Two runs of the same scenario give the same logical results (T16).
add_test(NAME determinism
         COMMAND ${CMAKE_COMMAND} -DSIM=$<TARGET_FILE:cg_host_sim> -DWORK=${CMAKE_BINARY_DIR}/e2e/determinism
                 -P ${CMAKE_SOURCE_DIR}/tests/e2e/determinism.cmake
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(determinism PROPERTIES ENVIRONMENT "${CG_SAN_ENV}")

# scripts/run_qnx.sh watchdogs, exercised with stand-in programs (POSIX sh; ~30 s).
find_program(CG_SH sh)
if(CG_SH)
  add_test(NAME run_qnx_script COMMAND ${CG_SH} ${CMAKE_SOURCE_DIR}/tests/script/test_run_qnx.sh
           ${CMAKE_BINARY_DIR}/script_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(run_qnx_script PROPERTIES TIMEOUT 120 LABELS slow ENVIRONMENT "CG_MONOTIME=$<TARGET_FILE:cg_monotime>")
  # scripts/run_qnx_bench.sh matrix runner with stand-in programs (records every cell)
  add_test(NAME run_qnx_bench COMMAND ${CG_SH} ${CMAKE_SOURCE_DIR}/tests/script/test_run_qnx_bench.sh
           ${CMAKE_BINARY_DIR}/bench_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(run_qnx_bench PROPERTIES TIMEOUT 180 LABELS slow ENVIRONMENT "CG_MONOTIME=$<TARGET_FILE:cg_monotime>")
endif()

# tools/analyze_run.py: strict mode and provisional fault attribution on real host runs (T18, T19)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME analyze_run
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_analyze_run.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/analyze
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(analyze_run PROPERTIES ENVIRONMENT "${CG_SAN_ENV}")
  add_test(NAME analysis_budget COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_analysis_budget.py)
  set_tests_properties(analysis_budget PROPERTIES TIMEOUT 10)
  # P0-02: the same damaged run directories must be rejected by cg_runcheck --verify and analyze_run
  add_test(NAME manifest_verify
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_manifest_verify.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/manifest_verify
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(manifest_verify PROPERTIES ENVIRONMENT "${CG_SAN_ENV}")
  # P1-12: charts only from verified runs
  add_test(NAME plot_metrics
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_plot_metrics.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/plot_metrics
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(plot_metrics PROPERTIES ENVIRONMENT "${CG_SAN_ENV}")
endif()

# Optional offline intelligence layer: no link or runtime dependency from the Monitor.
if(Python3_Interpreter_FOUND)
  add_test(NAME intelligence COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_intelligence.py
           $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck>)
  set_tests_properties(intelligence PROPERTIES TIMEOUT 90 ENVIRONMENT "${CG_SAN_ENV}")
endif()

# Independent host-only reference model (no production parser or scenario generator).
if(Python3_Interpreter_FOUND)
  add_test(NAME skew_bounds COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_skew_bounds.py)
  add_executable(alignment_oracle_driver tests/unit/alignment_oracle_driver.c)
  target_link_libraries(alignment_oracle_driver PRIVATE cg_core)
  add_executable(calib_driver tests/unit/calib_driver.c)
  target_link_libraries(calib_driver PRIVATE cg_core)
  # V3.3 stage F1: interval clock calibration against ground truth and an exact rational oracle
  add_executable(calib_driver_small tests/unit/calib_driver.c core/cg_calib.c)
  target_include_directories(calib_driver_small PRIVATE include)
  target_compile_definitions(calib_driver_small PRIVATE CG_CALIB_MAX_VERTICES=4)
  target_link_libraries(calib_driver_small PRIVATE cg_core)
  add_test(NAME calib COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_calib.py
           $<TARGET_FILE:calib_driver> $<TARGET_FILE:calib_driver_small>)
  set_tests_properties(calib PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  add_test(NAME alignment_oracle COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_alignment_oracle.py $<TARGET_FILE:alignment_oracle_driver>)
  set_tests_properties(alignment_oracle PROPERTIES TIMEOUT 45 ENVIRONMENT "${CG_SAN_ENV}")
  # Optional formal oracle (z3-solver). Exit 77 = SKIPPED, reported as such, never as PASS.
  # V3.3 B5: multi-window lifecycle against the ideal reference model; SMT bounded model of the drop rule
  add_executable(lifecycle_trace_driver tests/unit/lifecycle_trace_driver.c)
  target_link_libraries(lifecycle_trace_driver PRIVATE cg_core)
  add_test(NAME lifecycle_reference COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_lifecycle_reference.py
           $<TARGET_FILE:lifecycle_trace_driver>)
  set_tests_properties(lifecycle_reference PROPERTIES TIMEOUT 600 LABELS slow ENVIRONMENT "${CG_SAN_ENV}")
  add_test(NAME lifecycle_smt COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_lifecycle_smt.py
           $<TARGET_FILE:lifecycle_trace_driver>)
  set_tests_properties(lifecycle_smt PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 LABELS formal ENVIRONMENT "${CG_SAN_ENV}")
  # Command arbiter: the C process against the independent reference (60000 frames), and SMT proofs
  add_test(NAME arbiter_diff COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_arbiter_formal.py diff
           $<TARGET_FILE:cg_arbiter_host> ${CMAKE_SOURCE_DIR}/config/avionics/arbiter.conf 200)
  set_tests_properties(arbiter_diff PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  add_test(NAME arbiter_smt COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_arbiter_formal.py smt
           ${CMAKE_SOURCE_DIR}/config/avionics/arbiter.conf)
  set_tests_properties(arbiter_smt PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 LABELS formal)
  # one long frame file through the process in batch mode, as on the target (qnx/cg_arbiter/target_check.sh)
  add_test(NAME arbiter_stream COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_arbiter_formal.py
           stream $<TARGET_FILE:cg_arbiter_host> ${CMAKE_SOURCE_DIR}/config/avionics/arbiter.conf 100)
  set_tests_properties(arbiter_stream PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # Avionics demonstrations (docs/avionics.md): arbiter, reconfiguration and engine twin end to end
  add_test(NAME twin_health COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_twin_health.py)
  add_test(NAME avionics
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_avionics.py
                   ${CMAKE_BINARY_DIR} ${CMAKE_BINARY_DIR}/avionics
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(avionics PROPERTIES TIMEOUT 600 ENVIRONMENT "${CG_SAN_ENV}")
  add_test(NAME skew_bounds_smt COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_skew_bounds_smt.py $<TARGET_FILE:alignment_oracle_driver>)
  set_tests_properties(skew_bounds_smt PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 LABELS formal ENVIRONMENT "${CG_SAN_ENV}")
endif()
if(Python3_Interpreter_FOUND)
  add_test(NAME strict_pressure COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_strict_pressure.py $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck>)
  set_tests_properties(strict_pressure PROPERTIES TIMEOUT 60 ENVIRONMENT "${CG_SAN_ENV}")
endif()
if(Python3_Interpreter_FOUND)
  # V3.3 schema /3: legacy /2 runs are read only (evidence UNKNOWN) and regenerated by rerun_legacy.py
  # V3.3 stage C / S32-01: retention envelope checked before the start, GPS blackout end to end
  add_test(NAME resource_envelope
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_resource_envelope.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/resource_envelope
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(resource_envelope PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # V3.3 stage D1 / S-08: final receipt outside the run directory, published once
  add_test(NAME run_receipt
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_run_receipt.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/run_receipt
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(run_receipt PROPERTIES TIMEOUT 120 ENVIRONMENT "${CG_SAN_ENV}")
  # V3.3 stage D2: temporal contracts, offline == online == brute force
  add_test(NAME contracts
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_contracts.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/contracts 3000
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(contracts PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # V3.3 stage D3: streaming verifier == exact reader, bounded memory on a 600 s run
  add_test(NAME stream_verify
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_stream_verify.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/stream_verify
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(stream_verify PROPERTIES TIMEOUT 600 LABELS slow ENVIRONMENT "${CG_SAN_ENV}")
  # V3.3 stage E: failure propagation graph, diagnosis (SMT vs brute force), restoration (MILP vs exhaustive)
  add_test(NAME tfpg
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_tfpg.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/tfpg 400
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(tfpg PROPERTIES TIMEOUT 600 ENVIRONMENT "${CG_SAN_ENV}")
  # V3.3 stage F3: signed receipts and trust statuses (skips without the cryptography package)
  add_test(NAME receipt_sign
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_receipt_sign.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/receipt_sign
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(receipt_sign PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77 ENVIRONMENT "${CG_SAN_ENV}")
  # Demonstration episodes end to end: scripts/reproduce.sh, window cards, HTML report, JUnit
  add_test(NAME episodes
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_episodes.py
                   ${CMAKE_BINARY_DIR} ${CMAKE_BINARY_DIR}/episodes
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(episodes PROPERTIES TIMEOUT 600 ENVIRONMENT "${CG_SAN_ENV}")
  # Use-case scenarios (config/usecases/, docs/usecases.md) end to end
  add_test(NAME usecases
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_usecases.py
                   ${CMAKE_BINARY_DIR} ${CMAKE_BINARY_DIR}/usecases
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(usecases PROPERTIES TIMEOUT 900 ENVIRONMENT "${CG_SAN_ENV}")
  # Stage G1 integrated: early warning calibrated on a normal run (experimental, Intelligence)
  add_test(NAME early_warning
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_early_warning.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/early_warning
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(early_warning PROPERTIES TIMEOUT 600 ENVIRONMENT "${CG_SAN_ENV}")
  # Stage G3 integrated: guaranteed holdover interval (F1) and the experimental RC forecast beside it
  add_test(NAME holdover
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_holdover.py
                   $<TARGET_FILE:calib_driver> ${CMAKE_BINARY_DIR}/holdover_work)
  set_tests_properties(holdover PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # Observation overhead benchmark (ci/overhead.c; full matrix: scripts/overhead.sh, docs/overhead_host.md)
  add_executable(overhead ci/overhead.c)
  target_include_directories(overhead PRIVATE tests/unit)
  target_link_libraries(overhead PRIVATE cg_core)
  add_test(NAME overhead
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_overhead.py
                   $<TARGET_FILE:overhead> ${CMAKE_BINARY_DIR}/overhead_work)
  set_tests_properties(overhead PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # Run-to-run comparison keyed by reference events; a tie-break mutant is the known implementation change
  add_test(NAME run_diff
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_run_diff.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_host_sim_tie_later> $<TARGET_FILE:cg_runcheck>
                   ${CMAKE_BINARY_DIR}/run_diff
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(run_diff PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # ROS 2 / MCAP import of two topics and comparison with header-only pairing (synthetic recording)
  add_test(NAME mcap_import
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_mcap_import.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/mcap_import
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(mcap_import PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77 ENVIRONMENT "${CG_SAN_ENV}")

  # Corpus v1: recording -> transform -> expected result (synthetic), hidden injection log
  add_test(NAME corpus
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_corpus.py
                   $<TARGET_FILE:cg_host_sim> ${CMAKE_BINARY_DIR}/corpus_work)
  set_tests_properties(corpus PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # CG-201: baselines B0-B3 against CHRONOGATE on the corpus; scores must equal the QNX record
  add_test(NAME temporal_baselines
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_temporal_baselines.py
                   $<TARGET_FILE:cg_host_sim> ${CMAKE_BINARY_DIR}/baselines_work)
  set_tests_properties(temporal_baselines PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # Research programs 1-3: host scaffolds on synthetic data (docs/research_programs.md)
  add_test(NAME research_programs
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_research_programs.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:calib_driver> ${CMAKE_BINARY_DIR}/research_programs
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(research_programs PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  # Stage G: research experiments, smoke run only (full numbers in research/results/g_results.json)
  add_test(NAME research_g
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_research_g.py
                   $<TARGET_FILE:cg_host_sim>
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(research_g PROPERTIES TIMEOUT 600 SKIP_RETURN_CODE 77 LABELS slow ENVIRONMENT "${CG_SAN_ENV}")
  # B4 / S32-03: one validation contract, C and Python must agree on every mutation
  add_test(NAME validator_parity
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_validator_parity.py
                   $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck> ${CMAKE_BINARY_DIR}/validator_parity
           WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  set_tests_properties(validator_parity PROPERTIES TIMEOUT 300 ENVIRONMENT "${CG_SAN_ENV}")
  add_test(NAME legacy_schema COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/tools/test_legacy.py
           $<TARGET_FILE:cg_host_sim> $<TARGET_FILE:cg_runcheck>)
  set_tests_properties(legacy_schema PROPERTIES TIMEOUT 60 ENVIRONMENT "${CG_SAN_ENV}")
endif()
