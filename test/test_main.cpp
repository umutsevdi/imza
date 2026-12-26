#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "test_fs.h"
#include "test_platform.h"

// The test binary doubles as the portable child process fixture
// (test_platform.h): a fixture invocation must exit before doctest parses
// argv, since the fixture arguments are not doctest options.
int main(int argc, char** argv)
{
    imza::test::set_executable_path(argv[0]);
    // CI captures stdout through a fully buffered pipe: without this, a
    // hang in one test case leaves the log silent from the build's end on,
    // hiding everything that ran before it.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (imza::test::run_fixture(argc, argv)) {
        return 0;
    }
    // Every test that reaches production factories (SessionStore,
    // InputHistoryStore, PromptStore) writes under the data home. Isolating it
    // for the whole run means a test that forgets its own IsolatedDataHome
    // still cannot touch the developer's real sessions.
    const imza::test::IsolatedDataHome data_home;
    // Keep PATH independent of the developer's installed tools and of
    // interop/network mounts (for example /mnt/c under WSL): environment
    // detection probes every PATH entry, which is both slow and
    // non-deterministic on real machines.
#if defined(_WIN32)
    const std::string system_root = imza::test::env_value("SystemRoot");
    const std::string test_path   = system_root.empty()
        ? std::string("C:\\Windows\\System32;C:\\Windows")
        : system_root + "\\System32;" + system_root;
#elif defined(__APPLE__)
    const std::string test_path = "/usr/bin:/bin:/usr/sbin:/sbin";
#else
    const std::string test_path = "/usr/bin:/bin";
#endif
    const imza::test::ScopedEnv path_env("PATH", test_path);
    doctest::Context context(argc, argv);
    const int result = context.run();
    if (context.shouldExit()) {
        return result;
    }
    return result;
}
