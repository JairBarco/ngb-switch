// Synthetic checks only; no game bytes.
#include <stdio.h>
#include <string.h>

#include "ngb/version.h"

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

int main() {
    char buf[64];
    size_t n = ngb_version_string(buf, sizeof buf);
    CHECK(strcmp(buf, "ngb-switch 0.0.1") == 0);
    CHECK(n == strlen(buf));

    char tiny[5];
    n = ngb_version_string(tiny, sizeof tiny);
    CHECK(n == strlen("ngb-switch 0.0.1"));  // reports the needed length
    CHECK(strlen(tiny) == 4);                // truncated but NUL-terminated

    CHECK(ngb_version_string(NULL, 0) == strlen("ngb-switch 0.0.1"));

    if (failures == 0) printf("version: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
