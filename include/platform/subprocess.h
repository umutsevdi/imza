#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace imza {

#ifdef _WIN32
// Double-NUL-terminated UTF-16 environment block with `overrides` merged over
// the inherited process environment. Empty when `overrides` is empty.
std::vector<wchar_t> build_windows_env_block(
    const std::map<std::string, std::string>& overrides);
#else
// Pre-built POSIX envp array safe to pass into execle/posix_spawnp without
// post-fork heap allocation.
struct PreparedPosixEnv {
    std::vector<std::string> storage;
    std::vector<char*> ptrs;

    char* const* data() const noexcept
    {
        return ptrs.empty() ? nullptr : ptrs.data();
    }

    static PreparedPosixEnv build(
        const std::map<std::string, std::string>& overrides);
};

// Blocks SIGPIPE for the duration of the write and retries EINTR so an early
// child exit surfaces as false instead of terminating the parent.
bool write_all_nosigpipe(int fd, std::string_view data);

int decode_posix_wait_status(int status) noexcept;

void redirect_stdio_to_devnull() noexcept;
#endif

} // namespace imza
