#include "platform/subprocess.h"

#ifndef _WIN32
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace imza {

namespace {

    class SigpipeBlock {
    public:
        SigpipeBlock()
        {
            sigset_t mask;
            sigemptyset(&mask);
            sigaddset(&mask, SIGPIPE);
            pthread_sigmask(SIG_BLOCK, &mask, &_previous);
        }

        ~SigpipeBlock() { pthread_sigmask(SIG_SETMASK, &_previous, nullptr); }

    private:
        sigset_t _previous { };
    };

} // namespace

PreparedPosixEnv PreparedPosixEnv::build(
    const std::map<std::string, std::string>& overrides)
{
    PreparedPosixEnv out;
    if (overrides.empty()) {
        return out;
    }
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const std::string_view line(*entry);
        const std::size_t eq        = line.find('=');
        const std::string_view name = line.substr(0, eq);
        const auto found            = std::lower_bound(overrides.begin(),
            overrides.end(), name,
            [](const std::pair<const std::string, std::string>& candidate,
                std::string_view key) {
                return std::string_view(candidate.first) < key;
            });
        if (found == overrides.end() || std::string_view(found->first) != name) {
            out.storage.emplace_back(line);
        }
    }
    for (const auto& [name, value] : overrides) {
        out.storage.push_back(name + "=" + value);
    }
    out.ptrs.reserve(out.storage.size() + 1);
    for (std::string& entry : out.storage) {
        out.ptrs.push_back(entry.data());
    }
    out.ptrs.push_back(nullptr);
    return out;
}

bool write_all_nosigpipe(int fd, std::string_view data)
{
    const SigpipeBlock blocked;
    std::size_t written = 0;
    while (written < data.size()) {
        const ssize_t n
            = ::write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    return true;
}

int decode_posix_wait_status(int status) noexcept
{
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

void redirect_stdio_to_devnull() noexcept
{
    const int null_fd = ::open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
        ::dup2(null_fd, STDIN_FILENO);
        ::dup2(null_fd, STDOUT_FILENO);
        ::dup2(null_fd, STDERR_FILENO);
        if (null_fd > 2) {
            ::close(null_fd);
        }
    }
}

} // namespace imza

#endif
