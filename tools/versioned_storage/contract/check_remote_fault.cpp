#define DUCKDB_VCS_FAULT_INJECTION
#include "remote_contract.hpp"
#include <type_traits>

static_assert(std::is_same<decltype(&duckdb_vcs::ConfigureVcsTestFault),
                           void (*)(duckdb::ClientContext &, const std::string &, const std::string &,
                                    const std::string &)>::value,
              "test fault adapter requires the actual caller context and named phase/action");
