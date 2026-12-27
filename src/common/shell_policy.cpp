#include "common/shell_policy.h"
#include "common/util.h"

#include <array>

namespace imza {

bool shell_deletion_denied(std::string_view program)
{
    static constexpr std::array<std::string_view, 6> denied { "rm", "rmdir",
        "del", "erase", "unlink", "shred" };
    for (const std::string_view candidate : denied) {
        if (program == candidate) {
            return true;
        }
    }
    return false;
}

bool shell_http_denied(std::string_view program)
{
    static constexpr std::array<std::string_view, 9> denied { "curl", "wget",
        "xh", "http", "https", "iwr", "invoke-webrequest", "irm",
        "invoke-restmethod" };
    for (const std::string_view candidate : denied) {
        if (iequal(program, candidate)) {
            return true;
        }
    }
    return false;
}

bool shell_launcher_denied(std::string_view program)
{
    static constexpr std::array<std::string_view, 29> denied { "env", "sudo",
        "doas", "xargs", "nice", "nohup", "time", "stdbuf", "command", "exec",
        "sh", "bash", "zsh", "dash", "ksh", "fish", "cmd", "cmd.exe",
        "powershell", "pwsh", "python", "python3", "perl", "ruby", "node",
        "php", "lua", "awk", "gawk" };
    for (const std::string_view candidate : denied) {
        if (program == candidate) {
            return true;
        }
    }
    return false;
}

} // namespace imza
