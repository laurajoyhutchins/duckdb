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
