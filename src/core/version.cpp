#include "ngb/version.h"

#include <stdio.h>

extern "C" size_t ngb_version_string(char *out, size_t size) {
    int n = snprintf(out, size, "ngb-switch %d.%d.%d", NGB_VERSION_MAJOR, NGB_VERSION_MINOR, NGB_VERSION_PATCH);
    return n < 0 ? 0 : static_cast<size_t>(n);
}
