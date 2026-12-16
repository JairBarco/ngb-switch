#include "ngb/version.h"

#include <stdio.h>

extern "C" size_t ngb_version_string(char *out, size_t size) {
    int n = snprintf(out, size, "%s", NGB_BUILD_ID);
    return n < 0 ? 0 : static_cast<size_t>(n);
}
