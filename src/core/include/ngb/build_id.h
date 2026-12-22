// Header-only build identity: the version comes from the repo-root VERSION file (Makefile and CMake pass it as
// -DNGB_VERSION_STR), the git short hash as -DNGB_GIT_HASH. The fallbacks below keep a plain compile working.
#pragma once

#ifndef NGB_VERSION_STR
#define NGB_VERSION_STR "0.9.0-rc10.1"   // keep equal to VERSION (tools/tests/test_version_icon.py checks)
#endif
#ifndef NGB_GIT_HASH
#define NGB_GIT_HASH "unknown"
#endif

#define NGB_BUILD_ID "ngb-switch " NGB_VERSION_STR " (" NGB_GIT_HASH ")"
