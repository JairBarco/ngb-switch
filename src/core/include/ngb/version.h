// Portable core: no platform headers, builds on the host (tests) and on the Switch (devkitA64).
#pragma once
#include <stddef.h>

#include "ngb/build_id.h"

#ifdef __cplusplus
extern "C" {
#endif

// "ngb-switch <VERSION> (<git hash>)", e.g. "ngb-switch 0.9.0-rc1 (abc12345)"; always NUL-terminated when size > 0. Returns the length the full
// string needs (excluding NUL), like snprintf, so callers can detect truncation.
size_t ngb_version_string(char *out, size_t size);

#ifdef __cplusplus
}
#endif
