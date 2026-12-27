#include "workspace/environment.h"

#include "common/util.h"
#include "platform/command_runner.h"
#include "platform/config.h"
#include "platform/json_file.h"
#include "platform/update.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace imza {

namespace {
    std::string read_command_output(const std::string& cmd)
    {
        const CommandResult result
            = run_command(cmd, std::chrono::seconds { 2 });
        if (!command_ok(result)) {
            return "";
        }
        return std::string(trim(result.output));
    }

    // Resolve a command on PATH without spawning a shell: environment
    // detection probes many candidates, and one fork per probe dominated
    // startup. Equivalent to `command -v` for the external tools probed.
    bool find_in_path(const std::string& name)
    {
#ifdef _WIN32
        return !read_command_output("where " + name + " 2>NUL").empty();
#else
        if (name.empty()) {
            return false;
        }
        const auto is_executable = [](const std::filesystem::path& path) {
            std::error_code ec;
            return std::filesystem::is_regular_file(path, ec) && !ec
                && ::access(path.c_str(), X_OK) == 0;
        };
        if (name.find('/') != std::string::npos) {
            return is_executable(name);
        }
        const char* path_env = std::getenv("PATH");
        if (path_env == nullptr) {
            return false;
        }
        const std::string_view path { path_env };
        std::size_t start = 0;
        while (start <= path.size()) {
            const std::size_t colon    = path.find(':', start);
            const std::string_view dir = colon == std::string_view::npos
                ? path.substr(start)
                : path.substr(start, colon - start);
            if (!dir.empty()
                && is_executable(
                    std::filesystem::path(std::string(dir)) / name)) {
                return true;
            }
            if (colon == std::string_view::npos) {
                break;
            }
            start = colon + 1;
        }
        return false;
#endif
    }

    void detect_os(std::string& os_name, std::string& os_version,
        std::string& default_shell)
    {
#ifdef __APPLE__
        os_name       = "macOS";
        os_version    = read_command_output("sw_vers -productVersion");
        default_shell = env_or_empty("SHELL");
        if (default_shell.empty()) {
            default_shell = "/bin/zsh";
        }

#elif defined(_WIN32)
        os_name       = "Windows";
        default_shell = env_or_empty("COMSPEC");
        if (default_shell.empty()) {
            default_shell = "cmd.exe";
        }
        const std::string ver = read_command_output("cmd /c ver");
        const auto open       = ver.find('[');
        const auto close      = ver.find(']');
        if (open != std::string::npos && close != std::string::npos
            && close > open) {
            std::string inner { trim(ver.substr(open + 1, close - open - 1)) };
            const auto pos = inner.find("Version ");
            if (pos != std::string::npos) {
                inner = trim(inner.substr(pos + 8));
            }
            os_version = inner;
        }
#else
        std::ifstream in("/etc/os-release");
        if (!in) {
            in.open("/etc/lsb-release");
        }
        std::string name;
        std::string version_id;
        std::string pretty;
        std::string line;
        while (std::getline(in, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) {
                continue;
            }
            std::string key   = line.substr(0, eq);
            std::string value = line.substr(eq + 1);
            if (!value.empty() && value.front() == '"' && value.back() == '"') {
                value = value.substr(1, value.size() - 2);
            }
            value = std::string(trim(value));
            if (key == "NAME") {
                name = value;
            } else if (key == "VERSION_ID") {
                version_id = value;
            } else if (key == "PRETTY_NAME") {
                pretty = value;
            }
        }
        if (!pretty.empty()) {
            os_name = pretty;
        } else if (!name.empty()) {
            os_name = name + (version_id.empty() ? "" : " " + version_id);
        } else {
            os_name = "Linux";
        }
        os_version    = read_command_output("uname -r");
        default_shell = env_or_empty("SHELL");
        if (default_shell.empty()) {
            default_shell = "/bin/sh";
        }
#endif
    }

    // Reads the scalar after `description:` in YAML front matter. Skills
    // in the wild use folded (`>`) and literal (`|`) block scalars, so
    // their indented continuation lines fold into one line.
    std::string skill_description(const std::filesystem::path& path)
    {
        std::ifstream in(path);
        std::string line;
        bool frontmatter = false;
        enum class State { NONE, BLOCK };
        State state      = State::NONE;
        int block_indent = 0;
        std::string value;
        const auto strip_quotes = [](std::string text) {
            if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
                return text.substr(1, text.size() - 2);
            }
            return text;
        };
        while (std::getline(in, line)) {
            if (line == "---") {
                if (frontmatter) {
                    break;
                }
                frontmatter = true;
                continue;
            }
            if (!frontmatter) {
                continue;
            }
            if (state == State::BLOCK) {
                if (line == "---") {
                    break;
                }
                const auto text = trim(std::string_view(line));
                if (text.empty()) {
                    if (!value.empty()) {
                        value += ' ';
                    }
                    continue;
                }
                const int indent
                    = static_cast<int>(line.find_first_not_of(' '));
                // The first non-empty line fixes the block's indent.
                if (block_indent < 0) {
                    block_indent = indent;
                }
                if (indent < block_indent) {
                    state = State::NONE;
                } else {
                    if (!value.empty()) {
                        value += ' ';
                    }
                    value += text;
                }
                continue;
            }
            if (line.starts_with("description:")) {
                const auto rest = trim(std::string_view(line).substr(12));
                if (rest == ">" || rest == "|" || rest == ">-" || rest == "|-"
                    || rest == ">+" || rest == "|+") {
                    state        = State::BLOCK;
                    block_indent = -1; // fixed by the first body line
                    value.clear();
                    continue;
                }
                value = strip_quotes(std::string(rest));
                break;
            }
        }
        return value;
    }

    void add_skills(const std::filesystem::path& directory, Skill::Scope scope,
        const std::optional<std::filesystem::path>& root,
        std::unordered_map<std::string, Skill>& skills, bool bundled = false)
    {
        std::error_code ec;
        if (!std::filesystem::is_directory(directory, ec)) {
            return;
        }
        for (std::filesystem::directory_iterator it(directory, ec), end;
            !ec && it != end; it.increment(ec)) {
            const auto file = it->path() / "SKILL.md";
            if (!it->is_directory(ec)
                || !std::filesystem::is_regular_file(file, ec)) {
                continue;
            }
            const std::string name = it->path().filename().string();
            skills.emplace(name,
                Skill { name, skill_description(file), file, scope, root,
                    bundled });
        }
    }

    constexpr std::array<std::string_view, 8> AGENT_SKILL_DIRS
        = { ".opencode", ".claude", ".codex", ".grok", ".gemini", ".agents",
              ".cursor", ".openclaw" };

    std::filesystem::path agent_config_base_dir() { return xdg_config_dir(); }

    void detect_global_skills(
        std::unordered_map<std::string, Skill>& global_skills)
    {
        std::filesystem::path home = { home_dir() };
        for (const std::string_view skill_path : AGENT_SKILL_DIRS) {
            auto p = home / skill_path / "skills";
            add_skills(p, Skill::Scope::GLOBAL, std::nullopt, global_skills);
        }
        add_skills(global_skills_directory(), Skill::Scope::GLOBAL,
            std::nullopt, global_skills);
        // Skills shipped in the install layout; emplace keeps any
        // same-named user skill discovered above.
        add_skills(bundled_skills_directory(), Skill::Scope::GLOBAL,
            std::nullopt, global_skills, true);
    }

    void detect_project_skills(const std::filesystem::path& root,
        std::unordered_map<std::string, Skill>& project_skills)
    {
        for (const std::string_view skill_path : AGENT_SKILL_DIRS) {
            auto p = root / skill_path / "skills";
            add_skills(p, Skill::Scope::PROJECT, root, project_skills);
        }
    }

} // namespace

std::filesystem::path global_skills_directory()
{
    return agent_config_base_dir() / "agents" / "skills";
}

void detect_package_managers(std::vector<std::string>& package_managers)
{
#ifdef _WIN32
    static const char* const candidates[] = { "winget", "choco", "scoop" };
#elif defined(__APPLE__)
    static const char* const candidates[] = { "brew", "port", "nix-env" };
#else
    static const char* const candidates[]
        = { "apt", "apt-get", "dnf", "yum", "pacman", "zypper", "apk", "brew",
              "port", "xbps-install", "nix-env", "snap", "flatpak" };
#endif
    for (const char* pm : candidates) {
        if (find_in_path(pm)) {
            package_managers.emplace_back(pm);
        }
    }
}

std::optional<InstructionFile> load_agent_file(
    const std::filesystem::path& root)
{
    constexpr std::size_t max_bytes = 32 * 1024;
    static const char* const candidates[]
        = { "AGENTS.md", "CLAUDE.md", "GEMINI.md" };
    for (const char* name : candidates) {
        const std::filesystem::path path = root / name;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec) {
            continue;
        }
        std::optional<std::string> content = read_text_file(path);
        if (!content || content->empty()) {
            continue;
        }
        *content = truncate_marked(std::move(*content), max_bytes);
        return InstructionFile { name, std::move(*content) };
    }
    return std::nullopt;
}

std::optional<InstructionFile> load_instruction_file(
    const std::filesystem::path& root, const std::filesystem::path& entry)
{
    constexpr std::size_t max_bytes = 32 * 1024;
    const std::filesystem::path path
        = entry.is_absolute() ? entry : (root / entry);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return std::nullopt;
    }
    std::optional<std::string> content = read_text_file(path);
    if (!content || content->empty()) {
        return std::nullopt;
    }
    *content = truncate_marked(std::move(*content), max_bytes);
    return InstructionFile { portable_string(path), std::move(*content) };
}

std::filesystem::path prepare_imza_temporary_directory(
    const std::filesystem::path& base)
{
    std::error_code error;
    const std::filesystem::path directory = base / "imza";
    std::filesystem::create_directories(directory, error);
    if (error || !std::filesystem::is_directory(directory, error) || error) {
        throw std::filesystem::filesystem_error(
            "cannot create Imza temporary directory", directory, error);
    }
    const std::filesystem::path canonical
        = std::filesystem::weakly_canonical(directory, error);
    if (error) {
        throw std::filesystem::filesystem_error(
            "cannot canonicalize Imza temporary directory", directory, error);
    }
    return canonical;
}

std::filesystem::path prepare_imza_artifacts_directory(
    const std::filesystem::path& temp_root, std::optional<FileLock>& lock_out)
{
    std::error_code error;
    const std::filesystem::path artifacts = temp_root / "artifacts";
    std::filesystem::create_directories(artifacts, error);
#if !defined(_WIN32)
    std::filesystem::permissions(artifacts, std::filesystem::perms::owner_all,
        std::filesystem::perm_options::replace, error);
#endif
    const std::filesystem::path lock_path = temp_root / "artifacts.lock";
    {
        auto exclusive = acquire_file_lock(
            lock_path, FileLockRequest { FileLockMode::EXCLUSIVE, false });
        if (std::holds_alternative<FileLock>(exclusive)) {
            std::error_code iter_error;
            for (const auto& entry :
                std::filesystem::directory_iterator(artifacts, iter_error)) {
                std::error_code rm_error;
                std::filesystem::remove_all(entry.path(), rm_error);
            }
        }
    }
    auto shared = acquire_file_lock(
        lock_path, FileLockRequest { FileLockMode::SHARED, false });
    if (std::holds_alternative<FileLock>(shared)) {
        lock_out = std::move(std::get<FileLock>(shared));
    }
    std::error_code canon_error;
    const auto canonical = std::filesystem::weakly_canonical(artifacts, canon_error);
    return canon_error ? artifacts : canonical;
}

SystemEnvironment detect_system_environment()
{
    SystemEnvironment environment;
    detect_os(
        environment.os_name, environment.os_version, environment.default_shell);
    detect_package_managers(environment.package_managers);
    detect_global_skills(environment.global_skills);
    std::error_code error;
    const std::filesystem::path temporary_directory
        = std::filesystem::temp_directory_path(error);
    if (error) {
        throw std::filesystem::filesystem_error(
            "cannot resolve temporary directory", error);
    }
    environment.temporary_directory
        = prepare_imza_temporary_directory(temporary_directory);
    environment.artifacts_directory
        = environment.temporary_directory / "artifacts";
    std::filesystem::create_directories(environment.artifacts_directory, error);
    environment.has_git = find_in_path("git");
#ifdef _WIN32
    static const char* const clipboard_candidates[] = { "clip", "win32yank" };
#elif defined(__APPLE__)
    static const char* const clipboard_candidates[] = { "pbcopy" };
#else
    static const char* const clipboard_candidates[]
        = { "wl-copy", "xclip", "xsel" };
#endif
    for (const char* tool : clipboard_candidates) {
        if (find_in_path(tool)) {
            environment.clipboard_tool = tool;
            break;
        }
    }
    environment.today = format_local_time("%Y-%m-%d");
    return environment;
}

WorkspaceEnvironment scan_workspace(const std::filesystem::path& directory,
    const std::vector<std::string>& instructions)
{
    WorkspaceEnvironment environment;
    environment.working_directory = directory;
    std::error_code ec;
    auto path = directory;
    while (true) {
        if (std::filesystem::exists(path / ".git", ec)) {
            if (!ec) {
                environment.project_root = path;
            }
            break;
        }
        if (path.parent_path() == path) {
            break;
        }
        path = path.parent_path();
    }
    // Every instruction entry resolves against the working directory: a
    // relative path stays meaningful even outside a git project root.
    const std::filesystem::path base
        = environment.project_root.value_or(directory);
    for (const std::string& entry : instructions) {
        if (auto file = load_instruction_file(base, entry)) {
            environment.extra_instructions.push_back(std::move(*file));
        }
    }
    if (environment.project_root.has_value()) {
        environment.instruction
            = load_agent_file(environment.project_root.value());
        detect_project_skills(
            environment.project_root.value(), environment.project_skills);
    }
    return environment;
}

Environment::Environment(std::vector<std::string> instructions)
    : _instructions(std::move(instructions))
    , _system(
          std::make_shared<const SystemEnvironment>([]() -> SystemEnvironment {
              SystemEnvironment placeholder;
              std::error_code error;
              const std::filesystem::path temporary_directory
                  = std::filesystem::temp_directory_path(error);
              if (error) {
                  throw std::filesystem::filesystem_error(
                      "cannot resolve temporary directory", error);
              }
              placeholder.temporary_directory
                  = prepare_imza_temporary_directory(temporary_directory);
              placeholder.artifacts_directory
                  = placeholder.temporary_directory / "artifacts";
              return placeholder;
          }()))
{
    if (_system && !_system->temporary_directory.empty()) {
        prepare_imza_artifacts_directory(
            _system->temporary_directory, _artifacts_lock);
    }
    std::error_code initial_error;
    const std::filesystem::path initial_directory
        = std::filesystem::current_path(initial_error);
    if (initial_error) {
        throw std::filesystem::filesystem_error(
            "cannot resolve working directory", initial_error);
    }
    const std::filesystem::path working_directory
        = std::filesystem::weakly_canonical(initial_directory, initial_error);
    if (initial_error) {
        throw std::filesystem::filesystem_error(
            "cannot canonicalize working directory", initial_directory,
            initial_error);
    }
    _worker        = std::jthread([this, working_directory] {
        auto workspace = std::make_shared<WorkspaceEnvironment>(
            scan_workspace(working_directory, _instructions));
        _publish_workspace(std::move(workspace), 0);
    });
    _system_worker = std::jthread([this](std::stop_token stop) {
        auto system = std::make_shared<const SystemEnvironment>(
            detect_system_environment());
        if (stop.stop_requested()) {
            return;
        }
        const bool has_git = system->has_git;
        _publish_system(std::move(system));
        if (has_git) {
            _start_git_worker();
        }
    });
}

void Environment::_start_git_worker()
{
    // A completion racing stop() must not resurrect the poller after the
    // teardown joined it.
    if (!alive()) {
        return;
    }
    _git_worker = std::jthread([this](const std::stop_token& stop) {
        const auto wait_until
            = [&](std::chrono::steady_clock::time_point deadline) {
                  std::unique_lock lock(_refresh_mutex);
                  _refresh_cv.wait_until(lock, stop, deadline,
                      [this] { return _refresh_requested.load(); });
              };
        {
            std::unique_lock lock(_workspace_mutex);
            if (!_workspace_ready_cv.wait(
                    lock, stop, [this] { return _workspace_ready.load(); })) {
                return;
            }
        }
        using clock                      = std::chrono::steady_clock;
        constexpr auto metadata_interval = std::chrono::seconds { 2 };
        constexpr auto refresh_interval  = std::chrono::seconds { 5 };
        // The full command set is expensive, so it runs on its own 5 s
        // cadence; a cheap stat of the git metadata (index/HEAD) pulls it
        // forward when the user stages work or moves the branch.
        std::optional<std::uint64_t> stamp;
        // Tree fingerprint of the last successful refresh; nullopt until
        // one completes, so the first tick always runs the trio.
        std::optional<std::uint64_t> refresh_stamp;
        if (const auto initial = workspace();
            initial != nullptr && initial->project_root) {
            stamp = git_metadata_stamp(initial->project_root.value());
        }
        auto metadata_deadline = clock::now() + metadata_interval;
        // The first full scan rides the first metadata poll rather than
        // running at construction: a short-lived environment then never
        // blocks its teardown on an expensive `git status`/`git diff`.
        auto refresh_deadline = metadata_deadline;
        while (!stop.stop_requested()) {
            wait_until(std::min(metadata_deadline, refresh_deadline));
            if (stop.stop_requested()) {
                break;
            }
            const auto now                = clock::now();
            const auto observed_workspace = workspace();
            const bool has_root           = observed_workspace != nullptr
                && observed_workspace->project_root.has_value();
            if (_refresh_requested.exchange(false)) {
                // An action moved the index or HEAD: the previous tree
                // fingerprint describes a state that no longer exists.
                refresh_stamp.reset();
                refresh_deadline = now;
            }
            if (now >= metadata_deadline) {
                metadata_deadline = now + metadata_interval;
                const std::optional<std::uint64_t> next = has_root
                    ? git_metadata_stamp(
                          observed_workspace->project_root.value())
                    : std::nullopt;
                if (next != stamp) {
                    stamp            = next;
                    refresh_deadline = now;
                    // The root moved or its metadata moved: the previous
                    // tree fingerprint describes a different repository.
                    refresh_stamp.reset();
                }
            }
            if (now < refresh_deadline) {
                continue;
            }
            refresh_deadline = clock::now() + refresh_interval;
            if (!has_root) {
                continue;
            }
            const std::filesystem::path& root
                = observed_workspace->project_root.value();
            if (git_index_locked(root)) {
                continue;
            }
            // An unchanged tree fingerprint means the previous status,
            // branch, and diff still hold: skip the subprocess trio.
            const std::optional<std::uint64_t> current_stamp
                = git_refresh_stamp(root);
            if (refresh_stamp.has_value() && current_stamp == refresh_stamp) {
                continue;
            }
            const std::optional<std::vector<ChangedFile>> changed_files
                = git_changed_files(root, std::chrono::seconds { 5 });
            const std::optional<std::string> branch
                = git_current_branch(root, std::chrono::seconds { 5 });
            const std::optional<std::string> diff = git_working_diff(root,
                { .renames             = true,
                    .numstat           = true,
                    .patch             = true,
                    .ignore_submodules = true });
            if (changed_files.has_value() && branch.has_value()
                && diff.has_value()) {
                const std::string branch_name = normalize_git_branch(*branch);
                ChangeSummary changes         = summarize_git_diff(*diff);
                summarize_untracked_files(root, *changed_files, changes);
                const auto current = repository();
                if (!current || changed_files != current->changed_files
                    || branch_name != current->branch
                    || changes != current->changes) {
                    RepositoryState next;
                    next.changed_files = std::move(*changed_files);
                    next.branch        = branch_name;
                    next.changes       = std::move(changes);
                    _publish_repository(
                        std::make_shared<RepositoryState>(std::move(next)),
                        observed_workspace);
                }
                // Captured after the trio: `git status` itself rewrites the
                // index stat-cache, so a pre-run stamp would read as a
                // change on the next tick. Only a successful refresh may
                // arm the skip, so failures are retried.
                refresh_stamp = git_refresh_stamp(root);
            }
        }
    });
}

void Environment::_publish_workspace(
    std::shared_ptr<const WorkspaceEnvironment> ws, std::uint64_t generation)
{
    {
        std::unique_lock lock(_workspace_mutex);
        if (generation != _workspace_generation) {
            return;
        }
        _workspace     = std::move(ws);
        _repository    = std::make_shared<const RepositoryState>();
        _sorted_skills = nullptr;
        _workspace_ready.store(true);
    }
    _workspace_ready_cv.notify_all();
    _workspace_changed.publish();
    _repository_changed.publish();
}

void Environment::_publish_system(
    std::shared_ptr<const SystemEnvironment> system)
{
    {
        std::unique_lock lock(_workspace_mutex);
        _system        = std::move(system);
        _sorted_skills = nullptr;
        _system_ready.store(true);
    }
    _system_ready_cv.notify_all();
    _system_changed.publish();
}

void Environment::_publish_repository(
    std::shared_ptr<const RepositoryState> repository,
    const std::shared_ptr<const WorkspaceEnvironment>& workspace)
{
    {
        std::unique_lock lock(_workspace_mutex);
        if (_workspace != workspace) {
            return;
        }
        _repository = std::move(repository);
    }
    _repository_changed.publish();
}

Environment::ChdirResult Environment::chdir(const std::filesystem::path& dir)
{
    std::error_code ec;
    const std::filesystem::path canonical
        = std::filesystem::weakly_canonical(dir, ec);
    if (ec) {
        return ChdirResult::FAILED;
    }
    std::filesystem::current_path(canonical, ec);
    if (ec) {
        return ChdirResult::FAILED;
    }
    std::uint64_t generation;
    {
        std::unique_lock lock(_workspace_mutex);
        if (_workspace && _workspace->working_directory == canonical) {
            return ChdirResult::UNCHANGED;
        }
        generation = ++_workspace_generation;
    }
    auto workspace = std::make_shared<WorkspaceEnvironment>(
        scan_workspace(canonical, _instructions));
    _publish_workspace(std::move(workspace), generation);
    return ChdirResult::CHANGED;
}

void Environment::stop()
{
    mark_dead();
    _request_repository_refresh();
    // Join the system scanner before the git poller: its completion calls
    // _start_git_worker, which would otherwise resurrect the poller after
    // this already joined it.
    if (_system_worker.joinable()) {
        _system_worker.request_stop();
        _system_worker.join();
    }
    if (_git_worker.joinable()) {
        _git_worker.request_stop();
        _git_worker.join();
    }
    if (_worker.joinable()) {
        _worker.request_stop();
        _worker.join();
    }
    if (_update_worker.joinable()) {
        _update_worker.request_stop();
        _update_worker.join();
    }
    _git_actions.join_all();
}

std::optional<std::filesystem::path> Environment::_project_root() const
{
    const auto current = workspace();
    if (current == nullptr) {
        return std::nullopt;
    }
    return current->project_root;
}

void Environment::_request_repository_refresh()
{
    // Flag and notify under the wait's own lock: a notify issued while the
    // git worker is between its predicate check and its block would
    // otherwise be lost until the next deadline.
    std::lock_guard lock(_refresh_mutex);
    _refresh_requested.store(true);
    _refresh_cv.notify_all();
}

void Environment::_run_git_action(
    std::function<GitActionResult(const std::filesystem::path&)> action,
    PostFn post, GitActionCallback on_done)
{
    const std::optional<std::filesystem::path> root = _project_root();
    if (!root.has_value()) {
        post([on_done] { on_done({ false, "No Git repository found." }); });
        return;
    }
    // The worker captures plain values only; application state is reached
    // through the caller's closures, which already outlive the operation.
    _git_actions.spawn(
        [root = *root, action = std::move(action), post = std::move(post),
            on_done = std::move(on_done), this] {
            GitActionResult result = action(root);
            if (result.ok) {
                _request_repository_refresh();
            }
            if (!alive()) {
                return;
            }
            post([result, on_done] { on_done(result); });
        });
}

void Environment::stage(const std::string& path, bool staged,
    PostFn post, GitActionCallback on_done)
{
    stage_many({ path }, staged, std::move(post), std::move(on_done));
}

void Environment::stage_many(std::vector<std::string> paths, bool staged,
    PostFn post, GitActionCallback on_done)
{
    _run_git_action(
        [paths = std::move(paths), staged](const std::filesystem::path& root) {
            return staged ? git_stage(root, paths) : git_unstage(root, paths);
        },
        std::move(post), std::move(on_done));
}

void Environment::commit(
    std::string message, PostFn post, GitActionCallback on_done)
{
    _run_git_action(
        [message = std::move(message)](const std::filesystem::path& root) {
            return git_commit(root, message);
        },
        std::move(post), std::move(on_done));
}

void Environment::push(PostFn post, GitActionCallback on_done)
{
    _run_git_action(
        [](const std::filesystem::path& root) { return git_push(root); },
        std::move(post), std::move(on_done));
}

void Environment::commit_context(
    PostFn post, std::function<void(CommitContext)> on_done)
{
    // Pooled like the actions so git never runs on the UI thread, but a
    // read-only query nudges no refresh.
    const std::optional<std::filesystem::path> root = _project_root();
    if (!root.has_value()) {
        post([on_done] { on_done(CommitContext { }); });
        return;
    }
    _git_actions.spawn([root = *root, post = std::move(post),
                           on_done = std::move(on_done), this] {
        CommitContext context;
        context.origin = git_remote_origin(root);
        context.staged = git_staged_stat(root);
        if (!alive()) {
            return;
        }
        post([context, on_done] { on_done(context); });
    });
}

Signal<>::Subscription Environment::_subscribe_when_ready(Signal<>& signal,
    Signal<>::Callback callback, const std::function<bool()>& ready) const
{
    Signal<>::Subscription subscription;
    bool notify_now;
    {
        std::unique_lock lock(_workspace_mutex);
        subscription = signal.subscribe(callback);
        notify_now   = ready();
    }
    if (notify_now) {
        callback();
    }
    return subscription;
}

Signal<>::Subscription Environment::subscribe_to_workspace_change(
    Signal<>::Callback callback)
{
    return _subscribe_when_ready(_workspace_changed, std::move(callback),
        [this] { return _workspace_ready.load(); });
}

Signal<>::Subscription Environment::subscribe_to_system_change(
    Signal<>::Callback callback)
{
    return _subscribe_when_ready(_system_changed, std::move(callback),
        [this] { return _system_ready.load(); });
}

Signal<>::Subscription Environment::subscribe_to_repository_change(
    Signal<>::Callback callback)
{
    return _subscribe_when_ready(_repository_changed, std::move(callback),
        [this] { return _repository != nullptr; });
}

Signal<>::Subscription Environment::subscribe_to_update_change(
    Signal<>::Callback callback)
{
    return _update_changed.subscribe(std::move(callback));
}

std::optional<std::string> Environment::update_available() const
{
    if (_update_checks_off.load()) {
        return std::nullopt;
    }
    std::lock_guard lock(_update_mutex);
    return _update_version;
}

void Environment::check_for_updates(
    std::string binary_version, Preferences::UpdateChecks update_checks)
{
    _update_checks_off = update_checks == Preferences::UpdateChecks::OFF;
    if (_update_checked.exchange(true)) {
        return;
    }
    _update_worker = std::jthread([this, version = std::move(binary_version),
                                      update_checks](std::stop_token stop) {
        std::vector<std::string> package_managers;
        {
            std::unique_lock lock(_workspace_mutex);
            if (!_system_ready_cv.wait(
                    lock, stop, [this] { return _system_ready.load(); })) {
                return;
            }
            package_managers = _system->package_managers;
        }
        std::optional<std::string> available
            = check_for_update(package_managers, version, update_checks);
        {
            std::lock_guard lock(_update_mutex);
            _update_version = std::move(available);
        }
        _update_changed.publish();
    });
}

std::optional<std::string> Environment::agent_rules_path() const
{
    const auto ws = workspace();
    if (ws == nullptr || !ws->instruction) {
        return std::nullopt;
    }
    return ws->instruction->path;
}

void Environment::rescan_skills()
{
    std::shared_ptr<const SystemEnvironment> current;
    {
        std::shared_lock lock(_workspace_mutex);
        if (!_system) {
            return;
        }
        current = _system;
    }
    auto refreshed = std::make_shared<SystemEnvironment>(*current);
    refreshed->global_skills.clear();
    detect_global_skills(refreshed->global_skills);
    _publish_system(std::move(refreshed));
}

std::vector<Skill> Environment::skills() const { return *sorted_skills(); }

std::shared_ptr<const std::vector<Skill>> Environment::sorted_skills() const
{
    {
        std::shared_lock lock(_workspace_mutex);
        if (_sorted_skills != nullptr) {
            return _sorted_skills;
        }
    }
    // The system() and workspace() accessors take the same mutex: read the
    // raw members under the held lock instead.
    std::unique_lock lock(_workspace_mutex);
    if (_sorted_skills == nullptr) {
        std::vector<Skill> out;
        if (_system) {
            for (const auto& [name, skill] : _system->global_skills) {
                out.push_back(skill);
            }
        }
        if (_workspace) {
            for (const auto& [name, skill] : _workspace->project_skills) {
                out.push_back(skill);
            }
        }
        std::sort(out.begin(), out.end(), [](const Skill& a, const Skill& b) {
            if (a.scope != b.scope) {
                return a.scope == Skill::Scope::PROJECT;
            }
            return a.name < b.name;
        });
        _sorted_skills
            = std::make_shared<const std::vector<Skill>>(std::move(out));
    }
    return _sorted_skills;
}

} // namespace imza
