# Experimental native integration. Enabled explicitly by DUCKDB_VCS_EXPERIMENTAL.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "The experimental versioned storage backend requires Linux")
endif()
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

add_library(duckdb_vcs_history STATIC store.cpp block_manifest.cpp
  checkpoint_archive.cpp checkpoint_overlay.cpp versioned_file_system.cpp)
target_include_directories(duckdb_vcs_history PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
  ${PROJECT_SOURCE_DIR}/src/include)
target_link_libraries(duckdb_vcs_history PUBLIC duckdb OpenSSL::Crypto)

add_executable(vcs_native_history_test native_history_test.cpp)
target_link_libraries(vcs_native_history_test PRIVATE duckdb_vcs_history)
add_test(NAME vcs_native_history_test COMMAND vcs_native_history_test)

# Explicit RED test target; normal builds and the historical read test are
# unaffected until native writable functionality is implemented.
add_executable(vcs_native_working_copy_test EXCLUDE_FROM_ALL native_working_copy_test.cpp)
target_link_libraries(vcs_native_working_copy_test PRIVATE duckdb_vcs_history)
option(DUCKDB_VCS_MVP_TESTS "Register intentionally RED version-control MVP contract tests" OFF)
if(DUCKDB_VCS_MVP_TESTS)
  add_test(NAME vcs_native_working_transactions COMMAND vcs_native_working_copy_test transactions)
  add_test(NAME vcs_native_working_wal_replay COMMAND vcs_native_working_copy_test wal)
  add_test(NAME vcs_native_working_crash_matrix COMMAND vcs_native_working_copy_test crash)
  add_test(NAME vcs_native_working_secondary_wal COMMAND vcs_native_working_copy_test secondary-wal)
  set_tests_properties(vcs_native_working_secondary_wal PROPERTIES TIMEOUT 500)
endif()
