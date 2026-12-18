// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-env.txt (src/platform/env_file.hpp, ADR 0041): only NGB_* keys are applied, comments and blanks are ignored, and a
// variable already set is never overridden.
#define NGB_TEST_NAME "platform_env_file"
#include "check.hpp"

#include <cstdlib>
#include <string>

#include "../../src/platform/env_file.hpp"

using namespace ngb::platform;

TEST(applies_ngb_keys_and_skips_the_rest) {
    unsetenv("NGB_TEST_ENV_A");
    unsetenv("NGB_TEST_ENV_B");
    unsetenv("PATHX_TEST");
    const EnvFileResult r = apply_env_text(
        "# comment\n\n  NGB_TEST_ENV_A = sync  # trailing comment\r\nNGB_TEST_ENV_B=0\nPATHX_TEST=1\nngb_lower=1\nNGB_BAD-KEY=1\nno equals\n");
    CHECK(r.found && r.applied == 2 && r.skipped == 4);
    CHECK(r.keys == "NGB_TEST_ENV_A NGB_TEST_ENV_B");
    CHECK(std::string(std::getenv("NGB_TEST_ENV_A")) == "sync");
    CHECK(std::string(std::getenv("NGB_TEST_ENV_B")) == "0");
    CHECK(std::getenv("PATHX_TEST") == nullptr);
}

TEST(never_overrides_a_set_variable) {
    setenv("NGB_TEST_ENV_C", "async", 1);
    const EnvFileResult r = apply_env_text("NGB_TEST_ENV_C=sync\n");
    CHECK(r.applied == 0 && r.skipped == 1);
    CHECK(std::string(std::getenv("NGB_TEST_ENV_C")) == "async");
}

TEST(absent_file_is_not_found) {
    const EnvFileResult r = load_env_file("/nonexistent/ngb-env.txt");
    CHECK(!r.found && r.applied == 0);
}
