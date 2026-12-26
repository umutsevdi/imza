#include "platform/command_runner.h"
#include "platform/utf8_convert.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <future>
#include <map>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <cstdint>
/* Do not change the order. Windows API is cursed */
#include <shellapi.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace imza {

namespace {

#ifdef _WIN32

    CommandResult run_windows(const std::string& command,
        std::chrono::seconds timeout, CommandResult result,
        const std::filesystem::path& working_directory,
        std::string_view stdin_data, StderrCapture stderr_capture,
        const std::map<std::string, std::string>& env)
    {
        // /s /c plus outer quotes disables cmd's strip-first-and-last-quote
        // rule, which mangles any command carrying more than one quoted token.
        std::wstring cmdline = L"cmd.exe /s /c \"" + to_wide(command) + L"\"";

        SECURITY_ATTRIBUTES sa { };
        sa.nLength        = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE out_read   = nullptr;
        HANDLE out_write  = nullptr;
        if (!CreatePipe(&out_read, &out_write, &sa, 0)) {
            return result;
        }
        SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);

        HANDLE err_write = nullptr;
        if (stderr_capture == StderrCapture::STDOUT_ONLY) {
            err_write = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ, &sa,
                OPEN_EXISTING, 0, nullptr);
            if (err_write == INVALID_HANDLE_VALUE) {
                err_write = nullptr;
            }
        }

        HANDLE in_read  = nullptr;
        HANDLE in_write = nullptr;
        const bool has_stdin
            = !stdin_data.empty() && CreatePipe(&in_read, &in_write, &sa, 0);
        if (has_stdin) {
            SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
        } else {
            // Children must not share the console input with the UI's
            // reader; the two would race for the user's keystrokes.
            in_read = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &sa,
                OPEN_EXISTING, 0, nullptr);
            if (in_read == INVALID_HANDLE_VALUE) {
                CloseHandle(out_read);
                CloseHandle(out_write);
                if (err_write != nullptr) {
                    CloseHandle(err_write);
                }
                in_read = nullptr;
                return result;
            }
        }

        STARTUPINFOW si { };
        si.cb         = sizeof(si);
        si.dwFlags    = STARTF_USESTDHANDLES;
        si.hStdOutput = out_write;
        si.hStdError  = err_write != nullptr ? err_write : out_write;
        si.hStdInput  = in_read;

        PROCESS_INFORMATION pi { };
        const std::wstring wide_directory    = working_directory.empty()
            ? std::wstring { }
            : working_directory.wstring();
        const std::vector<wchar_t> env_block = windows_environment_block(env);
        // Suspended so the job exists before the shell can spawn anything.
        if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                env_block.empty() ? nullptr
                                  : const_cast<wchar_t*>(env_block.data()),
                wide_directory.empty() ? nullptr : wide_directory.c_str(), &si,
                &pi)) {
            CloseHandle(out_read);
            CloseHandle(out_write);
            if (err_write != nullptr) {
                CloseHandle(err_write);
            }
            CloseHandle(in_read);
            if (has_stdin) {
                CloseHandle(in_write);
            }
            return result;
        }
        CloseHandle(out_write);
        if (err_write != nullptr) {
            CloseHandle(err_write);
        }
        CloseHandle(in_read);

        // The Windows killpg: a timeout must reap the descendants too, or one
        // of them holds the output pipe and the reader below never sees EOF.
        // Not KILL_ON_JOB_CLOSE: a command that daemonizes on success must
        // survive, as it does on POSIX.
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job != nullptr) {
            AssignProcessToJobObject(job, pi.hProcess);
        }
        ResumeThread(pi.hThread);

        std::string output;
        std::thread reader([&out_read, &output] {
            char buf[4096];
            DWORD n = 0;
            while (ReadFile(out_read, buf, sizeof(buf), &n, nullptr) && n > 0) {
                output.append(buf, static_cast<std::size_t>(n));
            }
        });

        std::thread stdin_writer;
        if (has_stdin) {
            stdin_writer
                = std::thread([data = std::string(stdin_data), in_write] {
                      const char* cursor    = data.data();
                      std::size_t remaining = data.size();
                      while (remaining > 0) {
                          DWORD written = 0;
                          if (!WriteFile(in_write, cursor,
                                  static_cast<DWORD>(std::min<std::size_t>(
                                      remaining, 0x7fffffff)),
                                  &written, nullptr)
                              || written == 0) {
                              break;
                          }
                          cursor += written;
                          remaining -= written;
                      }
                      CloseHandle(in_write);
                  });
        }

        const DWORD ms   = timeout.count() > 0x7fffffff / 1000
            ? INFINITE
            : static_cast<DWORD>(timeout.count() * 1000);
        const DWORD wait = WaitForSingleObject(pi.hProcess, ms);
        if (wait == WAIT_TIMEOUT) {
            result.timed_out = true;
            if (job != nullptr) {
                TerminateJobObject(job, 124);
            }
            TerminateProcess(pi.hProcess, 124);
            WaitForSingleObject(pi.hProcess, INFINITE);
        }
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        result.exit_code = static_cast<int>(code);

        reader.join();
        if (stdin_writer.joinable()) {
            stdin_writer.join();
        }
        CloseHandle(out_read);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        if (job != nullptr) {
            CloseHandle(job);
        }

        result.spawned = true;
        result.output  = std::move(output);
        return result;
    }

    bool spawn_windows_background(const std::string& command,
        std::chrono::seconds timeout,
        const std::filesystem::path& working_directory, std::stop_token stop,
        const std::function<void(std::uint64_t)>& on_spawned,
        const std::map<std::string, std::string>& env,
        const std::filesystem::path& output_path,
        const std::function<void(const BackgroundExit&)>& on_exit)
    {
        // /s /c plus outer quotes disables cmd's strip-first-and-last-quote
        // rule, which mangles any command carrying more than one quoted token.
        std::wstring cmdline = L"cmd.exe /s /c \"" + to_wide(command) + L"\"";
        SECURITY_ATTRIBUTES sa { };
        sa.nLength        = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE out_file   = INVALID_HANDLE_VALUE;
        if (!output_path.empty()) {
            out_file = CreateFileW(output_path.wstring().c_str(), GENERIC_WRITE,
                FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                nullptr);
        }
        STARTUPINFOW startup { };
        startup.cb      = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput
            = out_file != INVALID_HANDLE_VALUE ? out_file : nullptr;
        startup.hStdError = startup.hStdOutput;
        startup.hStdInput = nullptr;
        PROCESS_INFORMATION process { };
        const std::wstring wide_directory    = working_directory.empty()
            ? std::wstring { }
            : working_directory.wstring();
        const std::vector<wchar_t> env_block = windows_environment_block(env);
        if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW
                    | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                env_block.empty() ? nullptr
                                  : const_cast<wchar_t*>(env_block.data()),
                wide_directory.empty() ? nullptr : wide_directory.c_str(),
                &startup, &process)) {
            if (out_file != INVALID_HANDLE_VALUE) {
                CloseHandle(out_file);
            }
            return false;
        }
        if (out_file != INVALID_HANDLE_VALUE) {
            CloseHandle(out_file);
        }
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job != nullptr) {
            AssignProcessToJobObject(job, process.hProcess);
        }
        ResumeThread(process.hThread);
        CloseHandle(process.hThread);
        const auto terminate = [&] {
            if (job != nullptr) {
                TerminateJobObject(job, 124);
            }
            TerminateProcess(process.hProcess, 124);
        };
        if (on_spawned) {
            on_spawned(static_cast<std::uint64_t>(process.dwProcessId));
        }
        bool timed_out      = false;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            if (stop.stop_requested()) {
                terminate();
                timed_out = true;
                break;
            }
            if (WaitForSingleObject(process.hProcess, 100) == WAIT_OBJECT_0) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                terminate();
                timed_out = true;
                break;
            }
        }
        WaitForSingleObject(process.hProcess, INFINITE);
        BackgroundExit exit;
        exit.timed_out  = timed_out;
        DWORD exit_code = 0;
        GetExitCodeProcess(process.hProcess, &exit_code);
        exit.exit_code = static_cast<int>(exit_code);
        CloseHandle(process.hProcess);
        if (job != nullptr) {
            CloseHandle(job);
        }
        if (on_exit) {
            on_exit(exit);
        }
        return true;
    }

    CommandResult run_windows_attached(
        const std::string& command, CommandResult result)
    {
        std::wstring cmdline = to_wide(command);
        STARTUPINFOW startup { };
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process { };
        if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, 0,
                nullptr, nullptr, &startup, &process)) {
            return result;
        }
        result.spawned = true;
        WaitForSingleObject(process.hProcess, INFINITE);
        DWORD exit_code = 0;
        GetExitCodeProcess(process.hProcess, &exit_code);
        result.exit_code = static_cast<int>(exit_code);
        CloseHandle(process.hProcess);
        CloseHandle(process.hThread);
        return result;
    }

    // UTF-16 environment block in the CreateProcess double-NUL-terminated
#else

    // The parent's environment with `env` substituted in; empty `env`
    // returns empty so the caller execs with `environ` itself (execle with
    // an empty array would blank the child's environment).
    std::vector<std::string> merged_environment(
        const std::map<std::string, std::string>& env)
    {
        if (env.empty()) {
            return { };
        }
        std::vector<std::string> merged;
        for (char** entry = environ; *entry != nullptr; ++entry) {
            const std::string_view line(*entry);
            const std::size_t equals    = line.find('=');
            const std::string_view name = line.substr(0, equals);
            const auto found = std::lower_bound(env.begin(), env.end(), name,
                [](const std::pair<const std::string, std::string>& candidate,
                    std::string_view key) {
                    return std::string_view(candidate.first) < key;
                });
            if (found == env.end() || std::string_view(found->first) != name) {
                merged.emplace_back(line);
            }
        }
        for (const auto& [name, value] : env) {
            merged.push_back(name + "=" + value);
        }
        return merged;
    }

    struct PreparedEnv {
        std::vector<std::string> storage;
        std::vector<char*> ptrs;

        static PreparedEnv build(const std::map<std::string, std::string>& env)
        {
            PreparedEnv out;
            if (env.empty()) {
                return out;
            }
            out.storage = merged_environment(env);
            out.ptrs.reserve(out.storage.size() + 1);
            for (std::string& entry : out.storage) {
                out.ptrs.push_back(entry.data());
            }
            out.ptrs.push_back(nullptr);
            return out;
        }
    };

    // In-child exec of /bin/sh using a pre-built environment (never allocates
    // after fork()); only returns when the exec itself failed.
    void exec_child(const char* program, const char* command,
        char* const* envp) noexcept
    {
        if (envp == nullptr) {
            execl(program, "sh", "-c", command, static_cast<char*>(nullptr));
            return;
        }
        execle(
            program, "sh", "-c", command, static_cast<char*>(nullptr), envp);
    }

    CommandResult run_posix(const std::string& command,
        std::chrono::seconds timeout, CommandResult result,
        const std::filesystem::path& working_directory,
        std::string_view stdin_data, StderrCapture stderr_capture,
        const std::map<std::string, std::string>& env)
    {
        int pipefd[2];
        if (pipe(pipefd) != 0) {
            return result;
        }
        int stdin_pipefd[2];
        const bool has_stdin = !stdin_data.empty() && pipe(stdin_pipefd) == 0;
        const PreparedEnv prepared_env = PreparedEnv::build(env);
        char* const* envp
            = prepared_env.ptrs.empty() ? nullptr : prepared_env.ptrs.data();
        const pid_t pid = fork();
        if (pid < 0) {
            close(pipefd[0]);
            close(pipefd[1]);
            if (has_stdin) {
                close(stdin_pipefd[0]);
                close(stdin_pipefd[1]);
            }
            return result;
        }
        if (pid == 0) {
            // 126 marks "cannot run" (here: the directory vanished between
            // validation and exec); the binding pre-validates, so this only
            // covers a TOCTOU race.
            if (!working_directory.empty()
                && chdir(working_directory.c_str()) != 0) {
                _exit(126);
            }
            setpgid(0, 0);
            if (has_stdin) {
                dup2(stdin_pipefd[0], STDIN_FILENO);
                close(stdin_pipefd[0]);
                close(stdin_pipefd[1]);
            } else {
                // The child must never share the terminal stdin with the
                // UI's reader: the two would race for the user's
                // keystrokes, splitting or swallowing escape sequences.
                const int devnull = open("/dev/null", O_RDONLY);
                if (devnull < 0) {
                    _exit(126);
                }
                dup2(devnull, STDIN_FILENO);
                close(devnull);
            }
            dup2(pipefd[1], STDOUT_FILENO);
            if (stderr_capture == StderrCapture::STDOUT_ONLY) {
                const int null_fd = open("/dev/null", O_WRONLY);
                if (null_fd >= 0) {
                    dup2(null_fd, STDERR_FILENO);
                    if (null_fd > 2) {
                        close(null_fd);
                    }
                } else {
                    dup2(pipefd[1], STDERR_FILENO);
                }
            } else {
                dup2(pipefd[1], STDERR_FILENO);
            }
            close(pipefd[0]);
            close(pipefd[1]);
            exec_child("/bin/sh", command.c_str(), envp);
            _exit(127);
        }

        close(pipefd[1]);
        const int read_end = pipefd[0];

        std::thread stdin_writer;
        int stdin_write_end = -1;
        if (has_stdin) {
            close(stdin_pipefd[0]);
            stdin_write_end = stdin_pipefd[1];
            // An early child exit makes the write raise SIGPIPE; blocking it
            // here turns that into a returnable EPIPE so the caller keeps
            // running. write() unblocks once the child is reaped and the
            // descriptor closes.
            stdin_writer = std::thread([stdin_data, fd = stdin_write_end] {
                sigset_t mask;
                sigemptyset(&mask);
                sigaddset(&mask, SIGPIPE);
                pthread_sigmask(SIG_BLOCK, &mask, nullptr);
                const char* cursor    = stdin_data.data();
                std::size_t remaining = stdin_data.size();
                while (remaining > 0) {
                    const ssize_t written = write(fd, cursor, remaining);
                    if (written < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        break;
                    }
                    cursor += written;
                    remaining -= static_cast<std::size_t>(written);
                }
                close(fd);
            });
        }

        std::string output;
        std::thread reader([read_end, &output] {
            char buf[4096];
            ssize_t n = 0;
            while ((n = read(read_end, buf, sizeof(buf))) > 0) {
                output.append(buf, static_cast<std::size_t>(n));
            }
        });

        std::future<int> reaper = std::async(std::launch::async, [pid] {
            int status = 0;
            waitpid(pid, &status, 0);
            if (WIFEXITED(status)) {
                return WEXITSTATUS(status);
            }
            if (WIFSIGNALED(status)) {
                return 128 + WTERMSIG(status);
            }
            return -1;
        });

        if (reaper.wait_for(timeout) == std::future_status::timeout) {
            result.timed_out = true;
            result.exit_code = 124;
            killpg(pid, SIGKILL);
            reaper.get();
        } else {
            result.exit_code = reaper.get();
        }

        reader.join();
        close(read_end);
        if (stdin_writer.joinable()) {
            stdin_writer.join();
        }

        result.spawned = true;
        result.output  = std::move(output);
        return result;
    }

    int exit_code_of(int status)
    {
        if (WIFEXITED(status)) {
            return WEXITSTATUS(status);
        }
        if (WIFSIGNALED(status)) {
            return 128 + WTERMSIG(status);
        }
        return -1;
    }

    bool spawn_posix_background(const std::string& command,
        std::chrono::seconds timeout,
        const std::filesystem::path& working_directory, std::stop_token stop,
        const std::function<void(std::uint64_t)>& on_spawned,
        const std::map<std::string, std::string>& env,
        const std::filesystem::path& output_path,
        const std::function<void(const BackgroundExit&)>& on_exit)
    {
        // Opened before the fork so the file exists the moment the caller
        // learns the pid; the child only dup2()s it.
        int log_fd = -1;
        if (!output_path.empty()) {
            log_fd
                = open(output_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        }
        const PreparedEnv prepared_env = PreparedEnv::build(env);
        char* const* envp
            = prepared_env.ptrs.empty() ? nullptr : prepared_env.ptrs.data();
        const pid_t pid = fork();
        if (pid < 0) {
            if (log_fd >= 0) {
                close(log_fd);
            }
            return false;
        }
        if (pid == 0) {
            setsid();
            if (!working_directory.empty()
                && chdir(working_directory.c_str()) != 0) {
                _exit(126);
            }
            const int null_fd = open("/dev/null", O_RDWR);
            if (null_fd >= 0) {
                dup2(null_fd, 0);
                if (null_fd > 2) {
                    close(null_fd);
                }
            }
            // One descriptor on both streams keeps them interleaved as
            // written; an unopenable log path degrades to /dev/null.
            const int out_fd = log_fd >= 0 ? log_fd : open("/dev/null", O_RDWR);
            if (out_fd >= 0) {
                dup2(out_fd, 1);
                dup2(out_fd, 2);
                if (out_fd > 2) {
                    close(out_fd);
                }
            }
            exec_child("/bin/sh", command.c_str(), envp);
            _exit(127);
        }
        if (log_fd >= 0) {
            close(log_fd);
        }
        if (on_spawned) {
            on_spawned(static_cast<std::uint64_t>(pid));
        }
        const auto finish = [&](bool timed_out) {
            BackgroundExit exit;
            exit.timed_out = timed_out;
            if (on_exit) {
                on_exit(exit);
            }
        };
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            int status         = 0;
            const pid_t waited = waitpid(pid, &status, WNOHANG);
            if (waited == pid) {
                BackgroundExit exit;
                exit.exit_code = exit_code_of(status);
                if (on_exit) {
                    on_exit(exit);
                }
                return true;
            }
            if (waited < 0 && errno != EINTR) {
                finish(true);
                return true;
            }
            if (stop.stop_requested()
                || std::chrono::steady_clock::now() >= deadline) {
                killpg(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
                finish(true);
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    CommandResult run_posix_attached(
        const std::string& command, CommandResult result)
    {
        const pid_t pid = fork();
        if (pid < 0) {
            return result;
        }
        if (pid == 0) {
            execl("/bin/sh", "sh", "-c", command.c_str(),
                static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0) {
            return result;
        }
        result.spawned = true;
        if (WIFEXITED(status)) {
            result.exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            result.exit_code = 128 + WTERMSIG(status);
        } else {
            result.exit_code = -1;
        }
        return result;
    }

#endif

} // namespace

std::string shell_quote(std::string_view text)
{
#ifdef _WIN32
    return "\"" + std::string(text) + "\"";
#else
    std::string quoted = "'";
    for (const char character : text) {
        if (character == '\'') {
            quoted += "'\\''";
        } else {
            quoted += character;
        }
    }
    return quoted + "'";
#endif
}

CommandResult run_command(const std::string& command,
    std::chrono::seconds timeout,
    const std::filesystem::path& working_directory, std::string_view stdin_data,
    StderrCapture stderr_capture, const std::map<std::string, std::string>& env)
{
    CommandResult result;
    if (command.empty() || timeout < std::chrono::seconds(0)) {
        return result;
    }
#ifdef _WIN32
    return run_windows(command, timeout, std::move(result), working_directory,
        stdin_data, stderr_capture, env);
#else
    return run_posix(command, timeout, std::move(result), working_directory,
        stdin_data, stderr_capture, env);
#endif
}

CommandResult run_attached_command(const std::string& command)
{
    CommandResult result;
    if (command.empty()) {
        return result;
    }
#ifdef _WIN32
    return run_windows_attached(command, std::move(result));
#else
    return run_posix_attached(command, std::move(result));
#endif
}

bool spawn_detached_command(const std::string& command)
{
    if (command.empty()) {
        return false;
    }
#ifdef _WIN32
    std::wstring cmdline = to_wide(command);
    STARTUPINFOW startup { };
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process { };
    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
            DETACHED_PROCESS, nullptr, nullptr, &startup, &process)) {
        return false;
    }
    CloseHandle(process.hProcess);
    CloseHandle(process.hThread);
    return true;
#else
    const pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        setsid();
        // The child must not hold imza's terminal: an editor drawing on
        // the inherited fds would fight the TUI for the screen and input.
        // Point them at /dev/null; interactivity is expected to come from
        // a GUI window the opener creates.
        const int null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            dup2(null_fd, 0);
            dup2(null_fd, 1);
            dup2(null_fd, 2);
            if (null_fd > 2) {
                close(null_fd);
            }
        }
        execl("/bin/sh", "sh", "-c", command.c_str(),
            static_cast<char*>(nullptr));
        _exit(127);
    }
    std::thread([pid] {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    }).detach();
    return true;
#endif
}

bool spawn_background_command(const std::string& command,
    std::chrono::seconds timeout,
    const std::filesystem::path& working_directory, std::stop_token stop,
    const std::function<void(std::uint64_t)>& on_spawned,
    const std::map<std::string, std::string>& env,
    const std::filesystem::path& output_path,
    const std::function<void(const BackgroundExit&)>& on_exit)
{
    if (command.empty()) {
        return false;
    }
#ifdef _WIN32
    return spawn_windows_background(command, timeout, working_directory, stop,
        on_spawned, env, output_path, on_exit);
#else
    return spawn_posix_background(command, timeout, working_directory, stop,
        on_spawned, env, output_path, on_exit);
#endif
}

bool open_browser(std::string_view url)
{
    if (url.empty()) {
        return false;
    }
#ifdef _WIN32
    const std::wstring wide = to_wide(std::string(url));
    return reinterpret_cast<std::intptr_t>(ShellExecuteW(
               nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL))
        > 32;
#else
    const std::string target(url);
    const pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        const int null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            dup2(null_fd, STDIN_FILENO);
            dup2(null_fd, STDOUT_FILENO);
            dup2(null_fd, STDERR_FILENO);
            if (null_fd > 2) {
                close(null_fd);
            }
        }
#ifdef __APPLE__
        execlp("open", "open", target.c_str(), static_cast<char*>(nullptr));
#else
        execlp("xdg-open", "xdg-open", target.c_str(),
            static_cast<char*>(nullptr));
#endif
        _exit(127);
    }
    std::thread([pid] {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    }).detach();
    return true;
#endif
}

} // namespace imza
