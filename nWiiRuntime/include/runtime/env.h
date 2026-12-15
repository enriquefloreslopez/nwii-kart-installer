#pragma once
#include <cstdlib>

// Debug switches come from environment variables. getenv scans the whole
// environment, and several checks sit on hot paths (every backward branch,
// every MMIO access), so each call site reads its variable once and keeps
// the result.
#define NWII_GETENV(name) ([]() -> const char * {                       \
    static const char *const nwii_env_value = std::getenv(name);         \
    return nwii_env_value;                                               \
}())
