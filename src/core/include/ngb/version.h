// Portable core: no platform headers, builds on the host (tests) and on the Switch (devkitA64).
#pragma once
#include <stddef.h>

#define NGB_VERSION_MAJOR 0
#define NGB_VERSION_MINOR 0
#define NGB_VERSION_PATCH 1

#ifdef __cplusplus
extern "C" {
#endif

// "ngb-switch 0.0.1"; always NUL-terminated when size > 0. Returns the length the full
// string needs (excluding NUL), like snprintf, so callers can detect truncation.
size_t ngb_version_string(char *out, size_t size);

#ifdef __cplusplus
}
#endif
