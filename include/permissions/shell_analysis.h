#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/permission_request.h"
#include "common/shell_policy.h"

namespace imza {

struct ShellInvocation {
    std::string program;
    std::optional<std::string> subcommand;
    // Every word after the subcommand, in order. A bare word may be a
    // flag's value (`git branch --contains v1`) or an operand that turns
    // the subcommand into a write (`git branch v1`), and only the catalog
    // knows which flags take a value.
    std::vector<std::string> arguments;
    // Program-level options before the subcommand (`git -C build status`),
    // kept so the catalog can reject the ones that change what runs.
    std::vector<std::string> options;
    // True when the program carries code the analyzer cannot read: an
    // interpreter, a script file, or a launcher with no nested command
    // string. Such an invocation is approval-once and never grantable.
    bool unresolvable = false;

    bool operator==(const ShellInvocation&) const = default;
};

struct ShellAnalysis {
    enum class Reuse { SESSION, ONCE };

    std::vector<ShellInvocation> invocations;
    Reuse reuse = Reuse::ONCE;
};

// Shell command analysis and the read-only auto-accept catalogs. The
// permission evaluator turns an analysis into a verdict; the lua shell
// binding uses it to enforce the one-command rule; the CLI parses
// startup grants with it. Execution itself lives in platform's
// command_runner, not here.
ShellAnalysis analyze_shell(std::string_view command);
bool shell_builtin_allowed(std::string_view program);
bool shell_readonly_allowed(const ShellInvocation& invocation);

// Options that make a program read configuration or run code the analyzer
// cannot see (git's `-c` and its remote-command hooks). Such an option
// forces approval-once, because a program/subcommand grant would otherwise
// cover it.
bool shell_program_option_denied(
    std::string_view program, std::string_view option);

// Validates and parses a persistent/startup shell allow grant (shared by
// --allow-cmd and the Permissions tab).
bool validate_shell_command_grant(
    std::string_view raw, ShellCommandGrant& out, std::string& error);

} // namespace imza
