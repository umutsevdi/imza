#include <doctest/doctest.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include "common/util.h"
#include "conversation/session.h"
#include "permissions/permission_store.h"
#include "test_fs.h"
#include "test_helpers.h"
#include "test_platform.h"
#include "tools/tool.h"
#include "workspace/environment.h"

namespace fs = std::filesystem;

namespace {

// True when every byte in `text` belongs to a valid UTF-8 sequence.
bool all_valid_utf8(std::string_view text)
{
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t length = imza::utf8_valid_sequence_length(text, i);
        if (length == 0) {
            return false;
        }
        i += length;
    }
    return true;
}

imza::LuaHost plan_session_host(imza::Session& session)
{
    imza::LuaHost host { };
    host.plan_doc    = [&] { return session.plan_doc(); };
    host.create_plan = [&](std::string content) {
        return session.create_plan(std::move(content));
    };
    host.edit_plan = [&](const std::string& old, const std::string& fresh,
                         std::size_t count) {
        return session.edit_plan(old, fresh, count);
    };
    host.mark_plan_seen = [&] { session.mark_plan_seen(); };
    host.plan_frozen    = [] { return false; };
    return host;
}

// A host wired like the application: a real permission context built from
// the live permission store, an attended ask route, and grant installation
// back into the store. Tests pin behavior without spinning up a full state.
struct ShellFixture {
    std::shared_ptr<imza::SystemEnvironment> system
        = std::make_shared<imza::SystemEnvironment>();
    std::shared_ptr<imza::WorkspaceEnvironment> workspace
        = std::make_shared<imza::WorkspaceEnvironment>();
    imza::PermissionStore store;
    imza::PermissionStore::Grants installed;
    std::optional<imza::ToolVerdict> verdict;
    std::optional<imza::PermissionPrompt> last_prompt;
    int ask_calls         = 0;
    bool attendable       = true;
    bool shell_enabled    = true;
    bool skip_permissions = false;

    bool install(const imza::PermissionStore::Grants& grants)
    {
        return store.install(grants);
    }

    imza::LuaHost host()
    {
        store.set_skip_permissions(skip_permissions);
        imza::LuaHost host;
        host.shell_enabled      = shell_enabled;
        host.skip_permissions   = [this] { return store.skip_permissions(); };
        host.permission_context = [this] {
            return imza::PermissionContext { system, workspace,
                store.snapshot(), imza::SessionMode::BUILD };
        };
        host.install_grants = [this](imza::PermissionStore::Grants grants) {
            installed.insert(installed.end(), grants.begin(), grants.end());
            return store.install(std::move(grants));
        };
        if (attendable) {
            host.ask = [this](imza::ModalPayload payload) {
                ++ask_calls;
                last_prompt
                    = std::get<imza::PermissionPrompt>(std::move(payload));
                std::promise<imza::ModalResult> promise;
                promise.set_value(verdict.has_value()
                        ? imza::ModalResult { *verdict }
                        : imza::ModalResult { imza::ToolVerdict {
                              imza::ToolDecision::REJECT, "test denial" } });
                return promise.get_future();
            };
        }
        return host;
    }
};

// A host whose permission context sees a BUILD-mode workspace rooted in
// `dir`, backed by a live (empty) permission store; tests attach an ask
// route on the returned host when they need one.
struct WorkspaceFixture {
    imza::test::TempDir dir;
    std::shared_ptr<imza::SystemEnvironment> system
        = std::make_shared<imza::SystemEnvironment>();
    std::shared_ptr<imza::WorkspaceEnvironment> workspace
        = std::make_shared<imza::WorkspaceEnvironment>();
    imza::PermissionStore store;

    WorkspaceFixture()
    {
        workspace->working_directory = dir.path;
        workspace->project_root      = dir.path;
    }

    imza::LuaHost host()
    {
        imza::LuaHost host;
        host.permission_context = [this] {
            return imza::PermissionContext { system, workspace,
                store.snapshot(), imza::SessionMode::BUILD };
        };
        return host;
    }
};

} // namespace

TEST_CASE("lua tool prints values to its output")
{
    const imza::ToolOutput out
        = imza::test::run_lua("print('hello', 42, true)");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "hello    42    true\n");
}

TEST_CASE("binding failures raise and abort; pcall tolerates")
{
    // Every binding failure raises: an operational failure (missing file)
    // aborts the script just like a type mistake.
    const imza::ToolOutput raised = imza::test::run_lua(
        "imza.fs.read('no-such-file.txt')\nprint('dead')");
    CHECK(raised.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(raised.text.find("no such file") != std::string::npos);
    CHECK(raised.text.find("dead") == std::string::npos);

    // Numbers coerce to strings per the Lua C API; nil, booleans, and
    // tables are the rejected shapes.
    const imza::ToolOutput bad_type
        = imza::test::run_lua("imza.fs.read({})\nprint('dead')");
    CHECK(bad_type.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(bad_type.text.find("bad argument #1 to 'read'") != std::string::npos);
    CHECK(
        bad_type.text.find("string expected, got table") != std::string::npos);

    const imza::ToolOutput caught = imza::test::run_lua(
        "local ok, err = pcall(imza.fs.read, 'no-such-file.txt')\n"
        "print(ok, err)");
    CHECK(caught.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(caught.text.find("false") == std::size_t(0));
    CHECK(caught.text.find("no such file") != std::string::npos);
}

TEST_CASE("lua tool rejects empty scripts and reports errors with positions")
{
    CHECK(imza::test::run_lua("").kind == imza::ToolOutput::Kind::ERROR);

    const imza::ToolOutput runtime = imza::test::run_lua("error('boom')");
    CHECK(runtime.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(runtime.text.find("boom") != std::string::npos);

    const imza::ToolOutput syntax = imza::test::run_lua("retuern 1");
    CHECK(syntax.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(syntax.text.find(":1:") != std::string::npos);
}

TEST_CASE("lua sandbox denies io, os, debug, require, and binary chunks")
{
    for (const std::string& probe :
        { "io.read()", "os.clock()", "debug.traceback", "require('string')" }) {
        CHECK(imza::test::run_lua(probe).kind == imza::ToolOutput::Kind::ERROR);
    }

    const imza::ToolOutput chunk
        = imza::test::run_lua("print(load('\\27Lua binary') == nil)");
    CHECK(chunk.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(chunk.text.find("true") != std::string::npos);
}

TEST_CASE("utf8 library is available in the sandbox")
{
    const imza::ToolOutput out = imza::test::run_lua(
        "print(utf8.len('héllo'), utf8.char(72, 228, 108, 108, 111))");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "5    Hällo\n");
}

TEST_CASE("lua tool captures top-level return values as JSON")
{
    const imza::ToolOutput none = imza::test::run_lua("print('x')");
    CHECK(none.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(none.text == "x\n");
    CHECK_FALSE(none.return_value.has_value());

    const imza::ToolOutput object = imza::test::run_lua(
        "print('log')\n"
        "return { file = 'a.cpp', changed = true, lines = { 10, 11 } }");
    CHECK(object.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(object.text == "log\n");
    REQUIRE(object.return_value.has_value());
    const imza::JsonValue* file
        = imza::find_member(*object.return_value, "file");
    REQUIRE(file != nullptr);
    CHECK(file->as<std::string>() == "a.cpp");
    const imza::JsonValue* changed
        = imza::find_member(*object.return_value, "changed");
    REQUIRE(changed != nullptr);
    REQUIRE(changed->is_boolean());
    CHECK(changed->get<bool>());
    const imza::JsonValue* lines
        = imza::find_member(*object.return_value, "lines");
    REQUIRE(lines != nullptr);
    REQUIRE(lines->is_array());
    const auto& line_values = lines->get<imza::JsonValue::array_t>();
    CHECK(line_values.size() == 2);
    CHECK(line_values[1].as<int>() == 11);

    const imza::ToolOutput scalars = imza::test::run_lua("return 42");
    CHECK(scalars.return_value.has_value());
    CHECK(scalars.return_value->as<int>() == 42);

    const imza::ToolOutput null = imza::test::run_lua("return nil");
    CHECK(null.return_value.has_value());
    CHECK(null.return_value->is_null());

    const imza::ToolOutput multi = imza::test::run_lua("return 'a', 2, false");
    REQUIRE(multi.return_value.has_value());
    const imza::JsonValue& multi_value = *multi.return_value;
    REQUIRE(multi_value.is_array());
    const auto& multi_array = multi_value.get<imza::JsonValue::array_t>();
    CHECK(multi_array.size() == 3);
    CHECK(multi_array[0].as<std::string>() == "a");
    CHECK(multi_array[1].as<int>() == 2);
    REQUIRE(multi_array[2].is_boolean());
    CHECK_FALSE(multi_array[2].get<bool>());

    const imza::ToolOutput empty = imza::test::run_lua("return {}");
    REQUIRE(empty.return_value.has_value());
    CHECK(empty.return_value->is_object());
    CHECK(empty.return_value->get<imza::JsonValue::object_t>().empty());
}

TEST_CASE("lua tool rejects unconvertible return values")
{
    const auto rejected
        = [](const std::string& script, const std::string& reason) {
              const imza::ToolOutput out = imza::test::run_lua(script);
              CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
              CHECK(out.text.find(reason) != std::string::npos);
              CHECK_FALSE(out.return_value.has_value());
          };

    rejected("return function() end", "unsupported function value");
    rejected("local t = {} t.self = t return t",
        "cyclic or repeated table reference");
    rejected(
        "local t = {} return { t, t }", "cyclic or repeated table reference");
    rejected(
        "return { 1, 2, [5] = 3 }", "array keys must be contiguous from 1");
    rejected("return { a = 1, [2] = 'b' }",
        "tables cannot mix array and object keys");
    rejected("return 0/0", "numbers must be finite");

    std::string deep = "return ";
    for (int i = 0; i < 17; ++i) {
        deep += "{ x = ";
    }
    deep += "1";
    for (int i = 0; i < 17; ++i) {
        deep += " }";
    }
    rejected(deep, "nesting exceeds 16");

    rejected("local t = {} for i = 1, 5001 do t[i] = i end return t",
        "table exceeds 5000 entries");

    rejected("return string.rep('x', 70000)", "encoded value exceeds 64 KiB");
}

TEST_CASE("return-value conversion failure preserves log and diffs")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "one\n");
    const std::string script = "imza.fs.write('"
        + imza::test::lua_path(dir.file("a.txt"))
        + "', 'two\\n')\n"
          "return function() end";
    const imza::ToolOutput out = imza::test::run_lua(script);
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK_FALSE(out.return_value.has_value());
    REQUIRE(out.dispatch_log.size() == 1);
    CHECK(out.dispatch_log[0].binding == "fs.write");
    REQUIRE(out.diffs.size() == 1);
    CHECK(out.diffs[0].file == imza::portable_string(dir.file("a.txt")));
}

TEST_CASE("lua print truncation respects the hard output cap")
{
    const imza::ToolOutput out
        = imza::test::run_lua("for i = 1, 100000 do print(i, 'x', true) end");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.size() <= 64 * 1024);
    CHECK(out.text.find("[truncated]") != std::string::npos);

    // Three-byte characters make the cap land mid-character; the cut must
    // stay on a boundary.
    const imza::ToolOutput wide
        = imza::test::run_lua("print(string.rep('\\u{2713}', 30000))");
    CHECK(wide.text.size() <= 64 * 1024);
    CHECK(wide.text.find("[truncated]") != std::string::npos);
    CHECK(all_valid_utf8(wide.text));
}

TEST_CASE("imza.fs.read returns 1-based windows and empty for empty files")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("lines.txt"), "alpha\nbeta\ngamma\n");
    imza::test::write_file(dir.file("empty.txt"), "");

    const imza::ToolOutput full = imza::test::run_lua(
        "return imza.fs.read([[" + dir.file("lines.txt").string() + "]])");
    REQUIRE(full.return_value.has_value());
    CHECK(full.return_value->as<std::string>() == "alpha\nbeta\ngamma\n");

    const imza::ToolOutput window = imza::test::run_lua("return imza.fs.read([["
        + dir.file("lines.txt").string() + "]], 2, 3)");
    REQUIRE(window.return_value.has_value());
    CHECK(window.return_value->as<std::string>() == "beta\ngamma\n");

    const imza::ToolOutput empty = imza::test::run_lua(
        "return imza.fs.read([[" + dir.file("empty.txt").string() + "]])");
    REQUIRE(empty.return_value.has_value());
    CHECK(empty.return_value->as<std::string>().empty());

    const imza::ToolOutput bad_range = imza::test::run_lua(
        "imza.fs.read([[" + dir.file("lines.txt").string() + "]], 0)");
    CHECK(bad_range.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(bad_range.text.find("1-based") != std::string::npos);
}

TEST_CASE("imza.fs.read truncate=false lifts the 64 KB cut")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("big.txt"), std::string(70000, 'a'));

    const imza::ToolOutput capped = imza::test::run_lua(
        "local s = imza.fs.read([[" + imza::utf8_from_path(dir.file("big.txt"))
        + "]])\nprint(#s, s:sub(#s - 11))");
    REQUIRE(capped.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(capped.text.find("[truncated]") != std::string::npos);

    const imza::ToolOutput full = imza::test::run_lua(
        "local s = imza.fs.read([[" + imza::utf8_from_path(dir.file("big.txt"))
        + "]], 1, nil, false)\nprint(#s, s:sub(70000, 70000))");
    REQUIRE(full.kind == imza::ToolOutput::Kind::OUTPUT);
    // join_lines terminates the last line, so 70000 bytes read back as 70001.
    CHECK(full.text == "70001    a\n");
}

TEST_CASE("imza.fs.read returns images and PDFs as viewable media")
{
    imza::test::TempDir dir;
    const std::string png
        = std::string("\x89PNG\r\n\x1a\n", 8) + std::string(16, '\0');
    imza::test::write_file(dir.file("shot.png"), png);
    imza::test::write_file(dir.file("doc.pdf"), "%PDF-1.4\n%%EOF\n");

    const imza::ToolOutput image = imza::test::run_lua(
        "return imza.fs.read([[" + dir.file("shot.png").string() + "]])");
    REQUIRE(image.kind == imza::ToolOutput::Kind::OUTPUT);
    REQUIRE(image.return_value.has_value());
    const imza::JsonValue* kind
        = imza::find_member(*image.return_value, "kind");
    REQUIRE(kind != nullptr);
    CHECK(kind->as<std::string>() == "media");
    const imza::JsonValue* media_type
        = imza::find_member(*image.return_value, "media_type");
    REQUIRE(media_type != nullptr);
    CHECK(media_type->as<std::string>() == "image/png");
    REQUIRE(image.media.size() == 1);
    CHECK(image.media[0].type == imza::Attachment::Type::IMAGE);
    CHECK(image.media[0].media_type == "image/png");
    CHECK_FALSE(image.media[0].encoded.empty());

    const imza::ToolOutput pdf = imza::test::run_lua(
        "return imza.fs.read([[" + dir.file("doc.pdf").string() + "]])");
    REQUIRE(pdf.kind == imza::ToolOutput::Kind::OUTPUT);
    REQUIRE(pdf.media.size() == 1);
    CHECK(pdf.media[0].type == imza::Attachment::Type::PDF);
    CHECK(pdf.media[0].media_type == "application/pdf");

    const imza::ToolOutput ranged = imza::test::run_lua(
        "imza.fs.read([[" + dir.file("shot.png").string() + "]], 1, 2)");
    CHECK(ranged.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(ranged.text.find("has no lines") != std::string::npos);
    CHECK(ranged.media.empty());

    imza::test::write_file(
        dir.file("blob.bin"), std::string("\x01\x02\0\x03", 4));
    const imza::ToolOutput binary = imza::test::run_lua(
        "imza.fs.read([[" + dir.file("blob.bin").string() + "]])");
    CHECK(binary.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(binary.media.empty());
}

TEST_CASE("imza.fs.list returns entries with type and size fields")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("visible.txt"), "content");
    fs::create_directories(dir.file("sub"));
    imza::test::write_file(dir.file("sub/nested.txt"), "content");

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.fs.list([[" + imza::utf8_from_path(dir.path)
        + "]], 2)\n"
          "for _, r in ipairs(rows) do print(r.path, r.type) end");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("visible.txt    file") != std::string::npos);
    CHECK(out.text.find("sub    dir") != std::string::npos);
    CHECK(out.text.find("sub/nested.txt    file") != std::string::npos);
}

TEST_CASE(
    "imza.fs.list caps results with a truncation marker unless asked otherwise")
{
    imza::test::TempDir dir;
    for (int i = 0; i < 2005; ++i) {
        imza::test::write_file(dir.file("f" + std::to_string(i) + ".txt"), "x");
    }

    const imza::ToolOutput capped = imza::test::run_lua(
        "local rows = imza.fs.list([[" + imza::utf8_from_path(dir.path)
        + "]])\n"
          "print(#rows, rows[2001].path, rows[2001].truncated)");
    REQUIRE(capped.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(capped.text == "2001    [truncated]    true\n");

    const imza::ToolOutput full = imza::test::run_lua(
        "local rows = imza.fs.list([[" + imza::utf8_from_path(dir.path)
        + "]], 1, false, false)\n"
          "print(#rows, rows[2005].truncated)");
    REQUIRE(full.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(full.text == "2005    nil\n");
}

TEST_CASE("imza.fs.grep returns file, line, and text per match")
{
    SUBCASE("a directory target reports the file per row")
    {
        imza::test::TempDir dir;
        imza::test::write_file(
            dir.file("hay.cpp"), "int cat = 1;\nint dog = 2;\ncat();\n");

        const imza::ToolOutput out = imza::test::run_lua(
            "local rows = imza.fs.grep([[" + imza::utf8_from_path(dir.path)
            + "]], 'cat')\n"
              "print(#rows, rows[1].file, rows[1].line, rows[1].text)\n"
              "for _, r in ipairs(rows) do print(r.file, r.line, r.text) end");
        CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
        CHECK(
            out.text.find("hay.cpp    1    int cat = 1;") != std::string::npos);
        CHECK(out.text.find("hay.cpp    3    cat();") != std::string::npos);
    }

    SUBCASE("a single file target fills the file field")
    {
        imza::test::TempDir dir;
        imza::test::write_file(dir.file("one.cpp"), "only match here\nnope\n");

        const imza::ToolOutput file_out
            = imza::test::run_lua("local rows = imza.fs.grep([["
                + imza::utf8_from_path(dir.file("one.cpp"))
                + "]], 'match')\n"
                  "if #rows ~= 1 then error('expected 1 row') end\n"
                  "print(rows[1].file, rows[1].line, rows[1].text)");
        CHECK(file_out.kind == imza::ToolOutput::Kind::OUTPUT);
        CHECK(file_out.text.find("one.cpp    1    only match here")
            != std::string::npos);
    }
}

TEST_CASE("imza.fs.grep uses POSIX extended regular expressions")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("ere.txt"),
        "catcat 42\n"
        "dogcat 7\n"
        "cat 42\n"
        "catcat xx\n");

    const imza::ToolOutput out
        = imza::test::run_lua("local rows = imza.fs.grep([["
            + imza::utf8_from_path(dir.file("ere.txt"))
            + "]], '^(cat|dog){2}[[:space:]][[:digit:]]+$')\n"
              "for _, r in ipairs(rows) do print(r.line, r.text) end");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "1    catcat 42\n2    dogcat 7\n");
}

TEST_CASE("imza.fs.grep handles colons in filenames without parsing output")
{
#ifdef _WIN32
    // Windows forbids ':' in a filename, so the case cannot be built there.
    SKIP_TEST("colons are not legal in Windows filenames");
#endif
    imza::test::TempDir dir;
    const fs::path file = dir.file("part:one.txt");
    imza::test::write_file(file, "needle: value\n");

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.fs.grep([[" + imza::utf8_from_path(dir.path)
        + "]], 'needle')\n"
          "print(#rows, rows[1].file == [["
        + imza::utf8_from_path(file) + "]], rows[1].line, rows[1].text)");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "1    true    1    needle: value\n");
}

TEST_CASE("imza.fs.grep handles UTF-8 filenames and content")
{
    imza::test::TempDir dir;
    const fs::path file = dir.file("café.txt");
    imza::test::write_file(file, "touché needle\n");
    const std::string file_name = imza::utf8_from_path(file);

    const imza::ToolOutput out
        = imza::test::run_lua("local rows = imza.fs.grep([[" + file_name
            + "]], 'needle')\n"
              "print(rows[1].file == [["
            + file_name + "]], rows[1].line, rows[1].text)");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "true    1    touché needle\n");
}

TEST_CASE("imza.fs.grep normalizes CRLF lines")
{
    imza::test::TempDir dir;
    imza::test::write_file(
        dir.file("windows.txt"), "first\r\nmatching text\r\nlast");

    const imza::ToolOutput out
        = imza::test::run_lua("local rows = imza.fs.grep([["
            + imza::utf8_from_path(dir.file("windows.txt"))
            + "]], 'matching|last$')\n"
              "for _, r in ipairs(rows) do print(r.line, r.text) end");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "2    matching text\n3    last\n");
}

TEST_CASE("imza.fs.grep raises on invalid expressions")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("text.txt"), "text\n");

    const imza::ToolOutput out = imza::test::run_lua("imza.fs.grep([["
        + imza::utf8_from_path(dir.path) + "]], '(')\nprint('dead')");
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("grep: invalid POSIX extended regular expression")
        != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);
    CHECK(out.text.find("[[:space:]]") == std::string::npos);

    // Perl-style \s has no POSIX ERE meaning; point to the class syntax.
    const imza::ToolOutput perl = imza::test::run_lua("imza.fs.grep([["
        + imza::utf8_from_path(dir.path) + "]], 'a\\\\sb')\nprint('dead')");
    CHECK(perl.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(perl.text.find("[[:space:]]") != std::string::npos);
    CHECK(perl.text.find("dead") == std::string::npos);
}

TEST_CASE("imza.fs.grep caps results and appends a truncation marker")
{
    imza::test::TempDir dir;
    std::string contents;
    for (int line = 0; line < 501; ++line) {
        contents += "match\n";
    }
    imza::test::write_file(dir.file("many.txt"), contents);

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.fs.grep([[" + imza::utf8_from_path(dir.path)
        + "]], 'match')\n"
          "print(#rows, rows[500].line, rows[501].text)");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "501    500    [truncated]\n");

    const imza::ToolOutput full = imza::test::run_lua(
        "local rows = imza.fs.grep([[" + imza::utf8_from_path(dir.path)
        + "]], 'match', 10, false, false)\n"
          "print(#rows, rows[501].line, rows[501].truncated)");
    REQUIRE(full.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(full.text == "501    501    nil\n");
}

TEST_CASE("imza.fs.grep ignore_case matches case-insensitively")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("case.txt"), "Imza\nIMZA\nimza\nnope\n");

    const imza::ToolOutput out
        = imza::test::run_lua("local rows = imza.fs.grep([["
            + imza::utf8_from_path(dir.file("case.txt"))
            + "]], 'imza', 10, true)\n"
              "print(#rows, rows[1].line, rows[2].line, rows[3].line)");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "3    1    2    3\n");
}

TEST_CASE("imza.fs.grep skips binary files")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("text.txt"), "needle in text\n");
    imza::test::write_file(dir.file("binary.dat"),
        std::string("needle before null\0needle after null\n", 37));

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.fs.grep([[" + imza::utf8_from_path(dir.path)
        + "]], 'needle')\n"
          "print(#rows, rows[1].text)");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "1    needle in text\n");
}

TEST_CASE("bindings outside the workspace return an error value")
{
    imza::test::TempDir dir;
    // Without a provider the binding runs in trusted mode; a context lacking
    // workspace/system must reject, not crash.
    imza::LuaHost empty { };
    empty.permission_context   = [] { return imza::PermissionContext { }; };
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.fs.read([[" + dir.file("lines.txt").string() + "]])",
        std::move(empty));
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("denied") != std::string::npos);
}

TEST_CASE("todo bindings read and write the shared task board")
{
    imza::LuaHost host { };
    imza::TodoList board;
    host.todo     = [&board] { return board; };
    host.set_todo = [&board](imza::TodoList todo) { board = std::move(todo); };

    const imza::ToolOutput set
        = imza::test::run_lua("imza.todo.set({"
                              "{content = 'first', status = 'in_progress'},"
                              "{content = 'second'},"
                              "{content = 'third', status = 'completed'},"
                              "{content = 'fourth', status = 'cancelled'}})",
            std::move(host));
    CHECK(set.kind == imza::ToolOutput::Kind::OUTPUT);
    REQUIRE(board.items.size() == 4);
    CHECK(board.items[0].content == "first");
    CHECK(board.items[0].status == imza::TodoItem::Status::IN_PROGRESS);
    CHECK(board.items[1].status == imza::TodoItem::Status::PENDING);
    CHECK(board.items[2].status == imza::TodoItem::Status::COMPLETED);
    CHECK(board.items[3].status == imza::TodoItem::Status::CANCELLED);

    imza::LuaHost host2 { };
    host2.todo     = [&board] { return board; };
    host2.set_todo = [&board](imza::TodoList todo) { board = std::move(todo); };
    const imza::ToolOutput get
        = imza::test::run_lua("local rows = imza.todo.get()\n"
                              "print(#rows, rows[1].content, rows[1].status, "
                              "rows[2].status, rows[3].status, rows[4].status)",
            std::move(host2));
    CHECK(get.text
        == "4    first    in_progress    pending    completed    cancelled\n");

    const imza::ToolOutput bad = imza::test::run_lua(
        "imza.todo.set({{content = 'x', status = 'nope'}})", imza::LuaHost { });
    CHECK(bad.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(bad.text.find("unknown status") != std::string::npos);
}

TEST_CASE("imza.ask surfaces answers and unattended runs reject")
{
    imza::LuaHost host { };
    host.ask
        = [](imza::ModalPayload payload) -> std::future<imza::ModalResult> {
        const auto& form = std::get<imza::QuestionForm>(payload);
        REQUIRE(form.size() == 1);
        CHECK(form[0].prompt == "deploy?");
        CHECK(form[0].options.size() == 2);
        imza::ModalAnswer answer;
        imza::QuestionAnswer qa;
        qa.prompt   = form[0].prompt;
        qa.selected = { "yes" };
        answer.cards.push_back(std::move(qa));
        std::promise<imza::ModalResult> promise;
        promise.set_value(std::move(answer));
        return promise.get_future();
    };

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.ask({{prompt = 'deploy?', options = "
        "{'yes', 'no'}}})\n"
        "print(rows[1].question, rows[1].answer)",
        std::move(host));
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "deploy?    yes\n");

    const imza::ToolOutput unattended
        = imza::test::run_lua("imza.ask({{prompt = 'hello?'}})\nprint('dead')");
    CHECK(unattended.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(unattended.text.find("unavailable") != std::string::npos);
    CHECK(unattended.text.find("dead") == std::string::npos);
}

TEST_CASE("plan bindings validate skeleton and cap through the session")
{
    imza::Session session;
    imza::LuaHost host = plan_session_host(session);

    const std::string& skeleton = imza::test::PLAN_SKELETON;

    const imza::ToolOutput missing = imza::test::run_lua(
        "imza.plan.create('# Requirements only')\nprint('dead')", host);
    CHECK(missing.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(missing.text.find("missing required headings") != std::string::npos);
    CHECK(missing.text.find("approach") != std::string::npos);
    CHECK(missing.text.find("changes") != std::string::npos);
    CHECK(missing.text.find("dead") == std::string::npos);
    CHECK(session.documents()->empty());

    std::string big = skeleton + "\n";
    big.resize(imza::MAX_PLAN_BYTES + 1, 'x');
    const imza::ToolOutput oversized = imza::test::run_lua(
        "imza.plan.create([[" + big + "]])\nprint('dead')", host);
    CHECK(oversized.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(oversized.text.find("cap") != std::string::npos);

    const imza::ToolOutput created
        = imza::test::run_lua("imza.plan.create([[" + skeleton
                + "]])\n"
                  "print(imza.plan.get():find('# Verification') ~= nil)",
            std::move(host));
    CHECK(created.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(created.text == "true\n");
    REQUIRE(session.documents()->size() == 1);
    CHECK(session.plan_doc() == skeleton);
}

TEST_CASE("plan edit requires a prior read and patches the current document")
{
    imza::Session session;
    imza::LuaHost host = plan_session_host(session);

    const imza::ToolOutput no_plan
        = imza::test::run_lua("imza.plan.edit('a', 'b')\nprint('dead')", host);
    CHECK(no_plan.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(no_plan.text.find("no plan exists") != std::string::npos);

    const std::string& skeleton = imza::test::PLAN_SKELETON;
    REQUIRE(session.create_plan(skeleton).empty());

    const imza::ToolOutput reedited
        = imza::test::run_lua("imza.plan.get()\n"
                              "imza.plan.edit('x', 'settled')\n"
                              "print(imza.plan.get():find('settled') ~= nil)",
            std::move(host));
    CHECK(reedited.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(reedited.text == "true\n");
}

TEST_CASE("plan mutations are rejected while frozen in build mode")
{
    imza::LuaHost host { };
    host.plan_doc    = [] { return std::string { }; };
    host.create_plan = [](std::string) { return std::string { }; };
    host.edit_plan   = [](const std::string&, const std::string&, std::size_t) {
        return std::string { };
    };
    host.mark_plan_seen = [] { };
    host.plan_frozen    = [] { return true; };

    const imza::ToolOutput out = imza::test::run_lua(
        "imza.plan.create('# Requirements')\nprint('dead')", host);
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("plan.create: unavailable in Build mode")
        != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);

    const imza::ToolOutput edit
        = imza::test::run_lua("imza.plan.edit('a', 'b')\nprint('dead')", host);
    CHECK(edit.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(edit.text.find("plan.edit: unavailable in Build mode")
        != std::string::npos);
}

TEST_CASE("plan bindings are unavailable without host callbacks")
{
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.plan.create('# Requirements')\nprint('dead')", imza::LuaHost { });
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("plan.create: unavailable in this context")
        != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);

    const imza::ToolOutput edit
        = imza::test::run_lua("imza.plan.edit('a', 'b')", imza::LuaHost { });
    CHECK(edit.text.find("plan.edit: unavailable in this context")
        != std::string::npos);
}

TEST_CASE("build decision appends to the current build log")
{
    imza::Session session;
    imza::LuaHost host         = plan_session_host(session);
    host.append_build_decision = [&](std::string entry) {
        return session.append_build_decision(std::move(entry));
    };
    host.build_mode = [] { return true; };

    REQUIRE(
        imza::test::run_lua("imza.build.decision('chose A over B')", host).kind
        == imza::ToolOutput::Kind::OUTPUT);
    REQUIRE(
        imza::test::run_lua("imza.build.decision('added dependency Z')", host)
            .kind
        == imza::ToolOutput::Kind::OUTPUT);
    REQUIRE(session.documents()->size() == 1);
    CHECK(session.documents()->back().kind == imza::SessionDoc::Kind::BUILD);
    CHECK(session.documents()->back().content
        == "chose A over B\n\nadded dependency Z");

    REQUIRE(session.create_plan(imza::test::PLAN_SKELETON).empty());
    REQUIRE(
        imza::test::run_lua("imza.build.decision('second stint')", host).kind
        == imza::ToolOutput::Kind::OUTPUT);
    REQUIRE(session.documents()->size() == 3);
    CHECK(session.documents()->back().kind == imza::SessionDoc::Kind::BUILD);
    CHECK(session.documents()->back().content == "second stint");
    CHECK(session.plan_doc() == imza::test::PLAN_SKELETON);
}

TEST_CASE("build decision is rejected outside Build mode")
{
    imza::Session session;
    imza::LuaHost host         = plan_session_host(session);
    host.append_build_decision = [&](std::string entry) {
        return session.append_build_decision(std::move(entry));
    };
    host.build_mode = [] { return false; };

    const imza::ToolOutput out = imza::test::run_lua(
        "imza.build.decision('nope')\nprint('dead')", host);
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("build.decision: only available in Build mode")
        != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);
    CHECK(session.documents()->empty());
}

TEST_CASE("build decision is unavailable without a host callback")
{
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.build.decision('nope')\nprint('dead')", imza::LuaHost { });
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("build.decision: unavailable in this context")
        != std::string::npos);
}

TEST_CASE("web bindings fail closed before argument validation")
{
    // The capability gate is enforced at registration, so a denied binding
    // raises even when called with missing arguments.
    const imza::ToolOutput fetch
        = imza::test::run_lua("imza.web.fetch()\nprint('dead')");
    CHECK(fetch.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(fetch.text.find("web access is disabled") != std::string::npos);
    CHECK(fetch.text.find("dead") == std::string::npos);

    const imza::ToolOutput search
        = imza::test::run_lua("imza.web.search()\nprint('dead')");
    CHECK(search.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(search.text.find("web access is disabled") != std::string::npos);
}

TEST_CASE("imza.sh runs a single command and returns exit code")
{
    ShellFixture fx;
    const imza::ToolOutput out = imza::test::run_lua("local r = imza.shell('"
            + imza::test::echo_command("hello-sh")
            + "')\nprint(r.output, r.code, r.status)",
        fx.host());
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    // The host shell's echo emits CRLF on Windows; the binding passes the
    // bytes through, so compare after normalizing line endings.
    CHECK(
        imza::test::normalize_newlines(out.text) == "hello-sh\n    0    OK\n");
    CHECK(fx.ask_calls == 0);

    const imza::ToolOutput failing
        = imza::test::run_lua("local r = imza.shell('"
                + imza::test::failing_command() + "')\nprint(r.code, r.status)",
            fx.host());
    CHECK(failing.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(failing.text == "1    ERROR\n");

    ShellFixture unaccounted;
    unaccounted.verdict
        = imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" };
    const imza::ToolOutput missing = imza::test::run_lua(
        "local r = imza.shell('imza-no-such-program-ever')\n"
        "print(r.status, r.code == 0 and 'zero' or 'not-0')",
        unaccounted.host());
    // The shell itself starts and reports its own status for the missing
    // program (127 on POSIX): a normal ERROR, not a throw or a spawn
    // failure, and the shell's message lands in `output`.
    CHECK(missing.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(missing.text == "ERROR    not-0\n");

    // The fixture sleeps far longer than the 1 s timeout: the command is
    // killed, and the call is a normal result rather than a throw.
    ShellFixture sleeper;
    sleeper.verdict = imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" };
    const imza::ToolOutput timed_out = imza::test::run_lua(
        "local r = imza.shell([[" + imza::test::sleep_seconds(30)
            + "]], 1)\nprint(r.status, r.code)",
        sleeper.host());
    CHECK(timed_out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(timed_out.text == "TIMEOUT    -1\n");

    const imza::ToolOutput disabled
        = imza::test::run_lua("imza.shell('echo x')\nprint('dead')");
    CHECK(disabled.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(disabled.text.find("shell access is disabled") != std::string::npos);

    const imza::ToolOutput empty
        = imza::test::run_lua("imza.shell('')\nprint('dead')", fx.host());
    CHECK(empty.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(empty.text.find("empty command") != std::string::npos);
}

TEST_CASE("imza.sh workspace argument selects the run directory")
{
    imza::test::TempDir dir;
    ShellFixture fx;
    fx.workspace->working_directory = dir.path;

    const imza::ToolOutput absolute = imza::test::run_lua(
        "local r = imza.shell('" + imza::test::print_cwd_command() + "', 10, [["
            + dir.path.string()
            + "]])\n"
              "print(r.output, r.code)",
        fx.host());
    CHECK(absolute.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(absolute.text.find(dir.path.string()) != std::string::npos);
    CHECK(absolute.text.find("    0\n") != std::string::npos);

    fs::create_directories(dir.file("sub"));
    const imza::ToolOutput relative = imza::test::run_lua(
        "local r = imza.shell('" + imza::test::print_cwd_command()
            + "', 10, 'sub')\nprint(r.output, r.code)",
        fx.host());
    CHECK(relative.text.find((dir.file("sub")).string()) != std::string::npos);

    const imza::ToolOutput missing
        = imza::test::run_lua("imza.shell('" + imza::test::print_cwd_command()
                + "', 10, 'no-such-dir')\nprint('dead')",
            fx.host());
    CHECK(missing.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(missing.text.find("not a directory") != std::string::npos);

    const imza::ToolOutput empty = imza::test::run_lua("imza.shell('"
            + imza::test::print_cwd_command() + "', 10, '')\nprint('dead')",
        fx.host());
    CHECK(empty.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(empty.text.find("must not be empty") != std::string::npos);
}

TEST_CASE("imza.sh env argument reaches the child and the gate")
{
    imza::test::TempDir dir;
    ShellFixture fx;
    // The fixture reports the variable the child actually received, so the
    // assertion does not depend on the host shell's expansion syntax. The
    // program is not catalogued, so the gate asks; ACCEPT_ONCE lets it run.
    fx.verdict = imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" };
    const imza::ToolOutput env_run
        = imza::test::run_lua("local r = imza.shell([["
                + imza::test::fixture_command("env", "IMZA_TEST_MARKER")
                + "]], 10, nil, { IMZA_TEST_MARKER = 'present' })\n"
                  "print(r.output, r.code)",
            fx.host());
    CHECK(env_run.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(env_run.text.find("present") != std::string::npos);

    // The typed request carries the env through the gate.
    ShellFixture asking;
    asking.verdict = imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" };
    const std::string cmd = imza::test::mutating_command(dir.file("x"));
    const imza::ToolOutput approved = imza::test::run_lua(
        "imza.shell([[" + cmd + "]], 10, nil, { FOO = 'bar' })", asking.host());
    REQUIRE(asking.ask_calls == 1);
    REQUIRE(asking.last_prompt.has_value());
    const auto& request
        = std::get<imza::ShellRequest>(asking.last_prompt->request);
    CHECK(request.env.at("FOO") == "bar");

    // A nil env argument is the same as omitting it.
    const std::string plain       = imza::test::echo_command("plain");
    const imza::ToolOutput no_env = imza::test::run_lua(
        "local r = imza.shell([[" + plain + "]], 10, nil)\nprint(r.output)",
        fx.host());
    CHECK(no_env.text.find("plain") != std::string::npos);
}

TEST_CASE("imza.sh stdin reaches the child and the approval prompt")
{
    // The fixture binary is in no read-only catalogue, so the gate asks:
    // the typed request must carry the payload the user is about to approve.
    const std::string cat = imza::test::fixture_command("cat");
    ShellFixture asking;
    asking.verdict = imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" };
    const imza::ToolOutput out
        = imza::test::run_lua("local r = imza.shell([[" + cat
                + "]], 10, nil, nil, 'fed on stdin')\n"
                  "print(r.output, r.code)",
            asking.host());
    REQUIRE(asking.ask_calls == 1);
    REQUIRE(asking.last_prompt.has_value());
    const auto& request
        = std::get<imza::ShellRequest>(asking.last_prompt->request);
    CHECK(request.stdin == "fed on stdin");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(imza::test::normalize_newlines(out.text) == "fed on stdin    0\n");
}

TEST_CASE("imza.sh reports the command's wall-clock duration")
{
    ShellFixture fx;
    fx.verdict = imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" };
    const imza::ToolOutput out = imza::test::run_lua("local r = imza.shell([["
            + imza::test::sleep_seconds(1)
            + "]])\nprint(type(r.duration), r.duration >= 0.5, r.duration < "
              "10)",
        fx.host());
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(
        imza::test::normalize_newlines(out.text) == "number    true    true\n");
}

TEST_CASE("imza.sh rejects only multiple command expressions")
{
    ShellFixture fx;
    const imza::ToolOutput chained = imza::test::run_lua(
        "imza.shell('echo a && echo b')\nprint('dead')", fx.host());
    CHECK(chained.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(chained.text.find("one command per call") != std::string::npos);
    CHECK(fx.ask_calls == 0);

    const imza::ToolOutput piped = imza::test::run_lua(
        "imza.shell('echo a | grep a')\nprint('dead')", fx.host());
    CHECK(piped.text.find("one command per call") != std::string::npos);

    const imza::ToolOutput multiline = imza::test::run_lua(
        "imza.shell('echo a\\necho b')\nprint('dead')", fx.host());
    CHECK(multiline.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(multiline.text.find("one command per call") != std::string::npos);
}

TEST_CASE("imza.sh routes redirects and non-catalog commands to the gate")
{
    imza::test::TempDir dir;
    const fs::path marker = dir.file("redirect-out.txt");
    ShellFixture unattended;
    unattended.attendable             = false;
    const imza::ToolOutput redirected = imza::test::run_lua(
        "imza.shell('echo hi > " + imza::test::lua_path(marker) + "')",
        unattended.host());
    CHECK(redirected.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(redirected.text.find("approval") != std::string::npos);

    const imza::ToolOutput expanded
        = imza::test::run_lua("imza.shell('echo $HOME')", unattended.host());
    CHECK(expanded.text.find("approval") != std::string::npos);

    const imza::ToolOutput mutating = imza::test::run_lua(
        "imza.shell([[" + imza::test::mutating_command(dir.file("x")) + "]])",
        unattended.host());
    CHECK(mutating.text.find("approval") != std::string::npos);
}

TEST_CASE("imza.sh applies the native approval and session grant flow")
{
    imza::test::TempDir dir;

    ShellFixture once;
    once.verdict = imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" };
    const imza::ToolOutput accepted = imza::test::run_lua(
        "local r = imza.shell('echo $HOME')\nprint(r.code, r.status)",
        once.host());
    CHECK(accepted.text == "0    OK\n");
    REQUIRE(once.ask_calls == 1);
    REQUIRE(once.last_prompt.has_value());
    CHECK(once.last_prompt->name == "shell");
    const auto& shell_request
        = std::get<imza::ShellRequest>(once.last_prompt->request);
    CHECK(shell_request.command == "echo $HOME");
    CHECK(shell_request.timeout == std::chrono::seconds(10));
    CHECK_FALSE(once.last_prompt->allow_for_session);
    CHECK(once.installed.empty());

    ShellFixture session;
    session.verdict
        = imza::ToolVerdict { imza::ToolDecision::ACCEPT_FOR_SESSION, "" };
    const std::string create_a = imza::test::mutating_command(dir.file("a"));
    const imza::ToolOutput granted = imza::test::run_lua(
        "local r = imza.shell([[" + create_a + "]])\nprint(r.code, r.status)",
        session.host());
    CHECK(granted.text == "0    OK\n");
    REQUIRE(session.ask_calls == 1);
    REQUIRE(session.last_prompt.has_value());
    CHECK(session.last_prompt->name == "shell");
    CHECK(std::get<imza::ShellRequest>(session.last_prompt->request).command
        == create_a);
    CHECK(session.last_prompt->reason.find(imza::test::mutating_program())
        != std::string::npos);
    CHECK(session.last_prompt->allow_for_session);
    REQUIRE(session.installed.size() == 1);
    CHECK(std::get<imza::ShellCommandGrant>(session.installed.front()).program
        == imza::test::mutating_program());

    ShellFixture rejected;
    rejected.verdict
        = imza::ToolVerdict { imza::ToolDecision::REJECT, "no thanks" };
    const imza::ToolOutput denied = imza::test::run_lua(
        "imza.shell([[" + imza::test::mutating_command(dir.file("b")) + "]])",
        rejected.host());
    REQUIRE(rejected.ask_calls == 1);
    CHECK(denied.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(denied.text.find("no thanks") != std::string::npos);
    CHECK(rejected.installed.empty());
}

TEST_CASE("imza.sh accepts pre-installed grants and skip-permissions silently")
{
    imza::test::TempDir dir;
    ShellFixture pre;
    const std::string pre_granted_path
        = imza::portable_string(dir.file("pre-granted"));
    const std::string pre_granted
        = imza::test::mutating_command(pre_granted_path);
    CHECK(pre.install({ imza::ShellCommandGrant {
        std::string(imza::test::mutating_program()), pre_granted_path } }));
    pre.verdict = imza::ToolVerdict { imza::ToolDecision::REJECT, "unused" };
    const imza::ToolOutput auto_run
        = imza::test::run_lua("local r = imza.shell([[" + pre_granted
                + "]])\nprint(r.code, r.status)",
            pre.host());
    CHECK(auto_run.text == "0    OK\n");
    CHECK(pre.ask_calls == 0);

    ShellFixture skipped;
    skipped.skip_permissions = true;
    skipped.verdict
        = imza::ToolVerdict { imza::ToolDecision::REJECT, "unused" };
    const imza::ToolOutput bypassed
        = imza::test::run_lua("local r = imza.shell([["
                + imza::test::mutating_command(dir.file("skip"))
                + "]])\nprint(r.code, r.status)",
            skipped.host());
    CHECK(bypassed.text == "0    OK\n");
    CHECK(skipped.ask_calls == 0);
}

TEST_CASE("imza.fs.ts_query returns captures with kind, text, lines")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("sym.cpp"),
        "// not a match\n"
        "struct Alpha { int x; };\n"
        "int beta(int v) { return v; }\n");

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.fs.ts_query([[" + dir.file("sym.cpp").string()
        + "]], '[(struct_specifier name: (type_identifier) @type) "
          "(function_definition declarator: (function_declarator "
          "declarator: (identifier) @func))]')\n"
          "for _, r in ipairs(rows) do "
          "for name, c in pairs(r.captures) do "
          "print(r.file, name, c.kind, c.text, c.start_line, c.end_line) "
          "end end");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("type_identifier    Alpha    2    2\n")
        != std::string::npos);
    CHECK(out.text.find("beta    3    3\n") != std::string::npos);
    CHECK(out.text.find("not a match") == std::string::npos);
}

TEST_CASE("imza.fs.ts_query applies #eq? predicates")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("calls.c"),
        "int one(void) { return 0; }\n"
        "int two(void) { return one(); }\n"
        "int three(void) { return two(); }\n");

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.fs.ts_query([[" + dir.file("calls.c").string()
        + "]], '((call_expression function: (identifier) @callee) "
          "(#eq? @callee \"one\"))')\n"
          "print(#rows, rows[1].captures.callee.text, "
          "rows[1].captures.callee.start_line)");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "1    one    2\n");
}

TEST_CASE("imza.fs.ts_query applies #match?, #any-of?, and #not-eq?")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("calls.c"),
        "int one(void) { return 0; }\n"
        "int two(void) { return one(); }\n"
        "int three(void) { return two(); }\n");

    const std::string base = "local rows = imza.fs.ts_query([["
        + dir.file("calls.c").string()
        + "]], '((call_expression function: (identifier) @callee) ";

    // #match? is an ECMAScript regex over the capture text.
    const imza::ToolOutput match = imza::test::run_lua(base
        + "(#match? @callee \"^t\"))')\n"
          "print(#rows, rows[1].captures.callee.text)");
    REQUIRE(match.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(match.text == "1    two\n");

    // #any-of? keeps the listed values only.
    const imza::ToolOutput any_of = imza::test::run_lua(base
        + "(#any-of? @callee \"one\" \"two\"))')\n"
          "print(#rows, rows[1].captures.callee.text)");
    REQUIRE(any_of.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(any_of.text == "2    one\n");

    // #not-eq? is the negation of #eq?.
    const imza::ToolOutput negated = imza::test::run_lua(base
        + "(#not-eq? @callee \"two\"))')\n"
          "print(#rows, rows[1].captures.callee.text)");
    REQUIRE(negated.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(negated.text == "1    one\n");
}

TEST_CASE("imza.fs.ts_query truncate=false returns long capture text whole")
{
    imza::test::TempDir dir;
    // One string literal longer than the 400-character per-node cap.
    imza::test::write_file(dir.file("long.c"),
        "const char* s = \"" + std::string(600, 'x') + "\";\n");

    const std::string query = "'(string_literal) @s'";
    const imza::ToolOutput capped
        = imza::test::run_lua("local rows = imza.fs.ts_query([["
            + dir.file("long.c").string() + "]], " + query
            + ")\n"
              "local t = rows[1].captures.s.text\n"
              "print(#t, t:sub(-11))");
    REQUIRE(capped.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(capped.text == "412    [truncated]\n");

    const imza::ToolOutput full = imza::test::run_lua(
        "local rows = imza.fs.ts_query([[" + dir.file("long.c").string()
        + "]], " + query + ", false)\nprint(#rows[1].captures.s.text)");
    REQUIRE(full.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(full.text == "602\n");
}

TEST_CASE("imza.fs.ts_query rejects invalid queries")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.c"), "int main() { return 0; }\n");

    const imza::ToolOutput unknown_type
        = imza::test::run_lua("imza.fs.ts_query([[" + dir.file("a.c").string()
            + "]], '(not_a_real_node)')\nprint('dead')");
    CHECK(unknown_type.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(unknown_type.text.find("unknown node type") != std::string::npos);
    CHECK(unknown_type.text.find("dead") == std::string::npos);

    const imza::ToolOutput syntax
        = imza::test::run_lua("imza.fs.ts_query([[" + dir.file("a.c").string()
            + "]], '(function_definition')\nprint('dead')");
    CHECK(syntax.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(syntax.text.find("syntax error") != std::string::npos);
}

TEST_CASE("imza.fs.ts_query walks directories, skipping foreign files")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.c"), "int one(void) { return 0; }\n");
    imza::test::write_file(dir.file("b.c"), "int two(void) { return 0; }\n");
    imza::test::write_file(dir.file("note.txt"), "function_definition\n");

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.fs.ts_query([[" + dir.path.string()
        + "]], '(function_definition declarator: (function_declarator "
          "declarator: (identifier) @fn))')\n"
          "table.sort(rows, function(a, b) "
          "return a.captures.fn.text < b.captures.fn.text end)\n"
          "for _, r in ipairs(rows) do print(r.captures.fn.text) end");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "one\ntwo\n");
}

TEST_CASE("imza.fs.ts_query caps matches with a truncation marker")
{
    imza::test::TempDir dir;
    std::string body;
    for (int i = 1; i <= 210; ++i) {
        body += "int fn" + std::to_string(i) + "() { return 0; }\n";
    }
    imza::test::write_file(dir.file("many.c"), body);

    const imza::ToolOutput out = imza::test::run_lua(
        "local rows = imza.fs.ts_query([[" + dir.file("many.c").string()
        + "]], '(function_definition declarator: (function_declarator "
          "declarator: (identifier) @fn))')\n"
          "print(#rows, rows[#rows].text)");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("201    [truncated]") != std::string::npos);

    const imza::ToolOutput full = imza::test::run_lua(
        "local rows = imza.fs.ts_query([[" + dir.file("many.c").string()
        + "]], '(function_definition declarator: (function_declarator "
          "declarator: (identifier) @fn))', false)\n"
          "print(#rows, rows[#rows].truncated, "
          "rows[#rows].captures.fn.text)");
    REQUIRE(full.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(full.text == "210    nil    fn210\n");
}

TEST_CASE("ts_query bindings raise on bad paths and unknown grammars")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("note.unknownext"), "hello\n");

    // The find gate rejects a missing target before any parse.
    const imza::ToolOutput missing = imza::test::run_lua(
        "imza.fs.ts_query('no-such-file.c', '(identifier)')\nprint('dead')");
    CHECK(missing.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(missing.text.find("cannot inspect target") != std::string::npos);
    CHECK(missing.text.find("dead") == std::string::npos);

    const imza::ToolOutput nogrammar = imza::test::run_lua("imza.fs.ts_query([["
        + dir.file("note.unknownext").string() + "]], '(identifier)')");
    CHECK(nogrammar.text.find("no grammar") != std::string::npos);
}

TEST_CASE("filesystem bindings record a dispatch log with targets")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "one\ntwo\n");
    const imza::ToolOutput out
        = imza::test::run_lua("imza.fs.read([[" + dir.file("a.txt").string()
            + "]])\n"
              "imza.fs.list([["
            + dir.path.string()
            + "]])\n"
              "imza.fs.grep([["
            + dir.file("a.txt").string() + "]], 'one')");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    REQUIRE(out.dispatch_log.size() == 3);
    CHECK(out.dispatch_log[0].binding == "fs.read");
    CHECK(out.dispatch_log[0].ok);
    CHECK(out.dispatch_log[0].target == dir.file("a.txt").string());
    CHECK(out.dispatch_log[1].binding == "fs.list");
    CHECK(out.dispatch_log[1].ok);
    CHECK(out.dispatch_log[2].binding == "fs.grep");
    CHECK(out.dispatch_log[2].ok);
}

TEST_CASE("sh binding logs commands with exit status")
{
    imza::test::TempDir dir;
    ShellFixture fx;
    const imza::ToolOutput out
        = imza::test::run_lua("imza.shell('" + imza::test::echo_command("hi")
                + "')\nimza.shell('" + imza::test::failing_command()
                + "')\npcall(imza.shell, 'echo a && echo b')",
            fx.host());
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    // The pcall'd chain failure logs a third failed entry; argument
    // validation never reaches execution, so it carries no target.
    REQUIRE(out.dispatch_log.size() == 3);
    CHECK(out.dispatch_log[2].binding == "shell");
    CHECK(out.dispatch_log[2].target.empty());
    CHECK_FALSE(out.dispatch_log[2].ok);
    CHECK(out.dispatch_log[0].binding == "shell");
    CHECK(out.dispatch_log[0].target == imza::test::echo_command("hi"));
    CHECK(out.dispatch_log[0].ok);
    CHECK_FALSE(out.dispatch_log[1].ok);
}

TEST_CASE("a script killed at the deadline keeps its partial log")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "x\n");
    // A one-second budget: the point is the partial log, not the wait.
    const imza::ToolOutput out
        = imza::test::run_lua("imza.fs.read([[" + dir.file("a.txt").string()
                + "]])\n"
                  "while true do end",
            imza::LuaHost { }, 1L);
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    REQUIRE(out.dispatch_log.size() == 1);
    CHECK(out.dispatch_log[0].binding == "fs.read");
    CHECK(out.dispatch_log[0].ok);
}

TEST_CASE("imza.fs.insert inserts before a line and appends with nil")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "one\ntwo\nthree\n");
    const std::string path = dir.file("a.txt").string();
    const imza::ToolOutput out
        = imza::test::run_lua("assert(not imza.fs.insert([[" + path
            + "]], 'inserted', 2))\n"
              "assert(not imza.fs.insert([["
            + path + "]], 'tail'))");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(imza::test::read_all(dir.file("a.txt"))
        == "one\ninserted\ntwo\nthree\ntail\n");
    REQUIRE(out.diffs.size() == 1);
    CHECK(out.diffs[0].file == path);
}

TEST_CASE("imza.fs.insert rejects out-of-range lines and missing files")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "one\ntwo\n");
    const std::string path     = dir.file("a.txt").string();
    const imza::ToolOutput out = imza::test::run_lua(
        "print(select(2, pcall(imza.fs.insert, [[" + path + "]], 'x', 10)))");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("exceeds file length") != std::string::npos);
    CHECK(out.diffs.empty());

    const imza::ToolOutput missing
        = imza::test::run_lua("print(select(2, pcall(imza.fs.insert, [["
            + dir.file("missing.txt").string() + "]], 'x')))");
    CHECK(missing.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(missing.text.find("no such file") != std::string::npos);
    CHECK(missing.text.find("use fs.write to create it") != std::string::npos);
}

TEST_CASE("imza.fs.edit replaces the first occurrence by default and all "
          "occurrences with count=0")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "foo bar foo baz foo\n");
    const std::string path = dir.file("a.txt").string();

    SUBCASE("first occurrence by default")
    {
        const imza::ToolOutput out = imza::test::run_lua(
            "imza.fs.edit([[" + path + "]], 'foo', 'qux')");
        REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
        CHECK(
            imza::test::read_all(dir.file("a.txt")) == "qux bar foo baz foo\n");
    }
    SUBCASE("count=0 replaces all occurrences")
    {
        const imza::ToolOutput out = imza::test::run_lua(
            "imza.fs.edit([[" + path + "]], 'foo', 'qux', 0)");
        REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
        CHECK(
            imza::test::read_all(dir.file("a.txt")) == "qux bar qux baz qux\n");
    }
}

TEST_CASE("imza.fs.edit errors on missing match and empty old")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "hello\n");
    const std::string path = dir.file("a.txt").string();
    const imza::ToolOutput out
        = imza::test::run_lua("print(select(2, pcall(imza.fs.edit, [[" + path
            + "]], 'absent', 'x')))");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("old text not found in file: \"absent\"; it must match")
        != std::string::npos);
    CHECK(out.text.find("must match exactly") != std::string::npos);
    CHECK(out.text.find(path + ":") != std::string::npos);
    CHECK(imza::test::read_all(dir.file("a.txt")) == "hello\n");

    const imza::ToolOutput empty_old = imza::test::run_lua(
        "print(select(2, pcall(imza.fs.edit, [[" + path + "]], '', 'x')))");
    CHECK(empty_old.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(empty_old.text.find("non-empty") != std::string::npos);
}

TEST_CASE("imza.fs.write creates and rewrites files")
{
    imza::test::TempDir dir;

    SUBCASE("a rewrite collapses into one net diff")
    {
        const std::string path = dir.file("new.txt").string();
        const imza::ToolOutput out
            = imza::test::run_lua("imza.fs.write([[" + path
                + "]], 'v1\\n')\n"
                  "imza.fs.write([["
                + path + "]], 'v2\\n')");
        REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
        CHECK(imza::test::read_all(dir.file("new.txt")) == "v2\n");
        REQUIRE(out.diffs.size() == 1);
        CHECK(out.diffs[0].file == path);
    }

    SUBCASE("a whole-file write to a new path reads as a creation")
    {
        const std::string path     = dir.file("fresh.txt").string();
        const imza::ToolOutput out = imza::test::run_lua(
            "imza.fs.write([[" + path + "]], 'new content')");
        CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
        REQUIRE(out.diffs.size() == 1);
        CHECK(out.diffs[0].file == path);
        REQUIRE(out.diffs[0].rows.size() == 1);
        CHECK(out.diffs[0].rows[0].kind == imza::DiffRow::Kind::ADD);
    }
}

TEST_CASE("imza.fs.write creates missing parent directories")
{
    imza::test::TempDir dir;
    const std::string path = dir.file("a/b/c.txt").string();
    const imza::ToolOutput out
        = imza::test::run_lua("imza.fs.write([[" + path + "]], 'deep\\n')");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(imza::test::read_all(dir.file("a/b/c.txt")) == "deep\n");
    REQUIRE(out.diffs.size() == 1);
    CHECK(out.diffs[0].file == path);
}

TEST_CASE("imza.fs.write rejects a file occupying the parent path")
{
    WorkspaceFixture fx;
    imza::test::write_file(fx.dir.file("a"), "blocker\n");
    const std::string path     = fx.dir.file("a/b.txt").string();
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.fs.write([[" + path + "]], 'x\\n')\nprint('dead')", fx.host());
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(
        out.text.find("target parent is not a directory") != std::string::npos);
    CHECK(imza::test::read_all(fx.dir.file("a")) == "blocker\n");
    CHECK(!fs::exists(fx.dir.file("a/b.txt")));
    CHECK(out.diffs.empty());
}

TEST_CASE("imza.fs.write with nested path fails closed unattended outside "
          "trusted roots")
{
    WorkspaceFixture fx;
    imza::test::TempDir outside;
    const std::string path     = outside.file("a/b/c.txt").string();
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.fs.write([[" + path + "]], 'x\\n')", fx.host());
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("denied") != std::string::npos);
    CHECK(!fs::exists(outside.file("a")));
    CHECK(out.diffs.empty());
}

TEST_CASE("lua file mutations collapse into one net diff per file")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "one\ntwo\nthree\n");
    imza::test::write_file(dir.file("b.txt"), "alpha\n");
    const std::string a        = dir.file("a.txt").string();
    const std::string b        = dir.file("b.txt").string();
    const imza::ToolOutput out = imza::test::run_lua("imza.fs.edit([[" + a
        + "]], 'two', 'TWO')\n"
          "imza.fs.insert([["
        + a
        + "]], 'zero', 1)\n"
          "imza.fs.edit([["
        + b + "]], 'alpha', 'ALPHA')");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    REQUIRE(out.diffs.size() == 2);
    CHECK(out.diffs[0].file == a);
    CHECK(out.diffs[1].file == b);
    // Both edits localize: the "two"->"TWO" replacement and the prepended
    // "zero" become two small hunks.
    std::size_t adds    = 0;
    std::size_t removes = 0;
    for (const imza::DiffRow& row : out.diffs[0].rows) {
        if (row.kind == imza::DiffRow::Kind::ADD) {
            ++adds;
        }
        if (row.kind == imza::DiffRow::Kind::REMOVE) {
            ++removes;
        }
        CHECK(row.kind != imza::DiffRow::Kind::SKIP);
    }
    CHECK(adds == 2);
    CHECK(removes == 1);
}

TEST_CASE("lua file diffs survive a mid-script error")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "one\n");
    const std::string a        = dir.file("a.txt").string();
    const imza::ToolOutput out = imza::test::run_lua("imza.fs.edit([[" + a
        + "]], 'one', 'ONE')\n"
          "error('boom')");
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    REQUIRE(out.diffs.size() == 1);
    CHECK(out.diffs[0].file == a);
    CHECK(imza::test::read_all(dir.file("a.txt")) == "ONE\n");
}

TEST_CASE("a failed fs.edit aborts mid-script leaving the last good state")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "one\n");
    imza::test::write_file(dir.file("b.txt"), "keep\n");
    const std::string a        = dir.file("a.txt").string();
    const std::string b        = dir.file("b.txt").string();
    const imza::ToolOutput out = imza::test::run_lua("imza.fs.edit([[" + a
        + "]], 'one', 'ONE')\n"
          "imza.fs.edit([["
        + b
        + "]], 'absent', 'x')\n"
          "print('dead')");
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("old text not found") != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);
    CHECK(imza::test::read_all(dir.file("a.txt")) == "ONE\n");
    CHECK(imza::test::read_all(dir.file("b.txt")) == "keep\n");
}

TEST_CASE("pcall around a failed fs.edit recovers")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("a.txt"), "one\n");
    const std::string path = dir.file("a.txt").string();
    const imza::ToolOutput out
        = imza::test::run_lua("if pcall(imza.fs.edit, [[" + path
            + "]], 'absent', 'x') then\n"
              "  print('unexpected success')\n"
              "else\n"
              "  imza.fs.edit([["
            + path
            + "]], 'one', 'ONE')\n"
              "end\n"
              "return imza.fs.read([["
            + path + "]])");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(imza::test::read_all(dir.file("a.txt")) == "ONE\n");
    REQUIRE(out.return_value.has_value());
    CHECK(out.return_value->as<std::string>() == "ONE\n");
}

TEST_CASE("a denied write aborts and the dispatch log records the denial")
{
    WorkspaceFixture fx;
    imza::test::TempDir outside;
    const std::string path     = outside.file("a.txt").string();
    const imza::ToolOutput out = imza::test::run_lua("imza.fs.write([[" + path
            + "]], 'x\\n')\n"
              "print('dead')",
        fx.host());
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("denied") != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);
    REQUIRE(out.dispatch_log.size() == 1);
    CHECK(out.dispatch_log[0].binding == "fs.write");
    CHECK(out.dispatch_log[0].target == path);
    CHECK_FALSE(out.dispatch_log[0].ok);
    CHECK(!fs::exists(outside.file("a.txt")));
}

TEST_CASE("imza.file mutations auto-accept in trusted Build mode")
{
    WorkspaceFixture fx;
    imza::test::write_file(fx.dir.file("a.txt"), "one\n");
    const std::string a        = fx.dir.file("a.txt").string();
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.fs.edit([[" + a + "]], 'one', 'ONE')", fx.host());
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(imza::test::read_all(fx.dir.file("a.txt")) == "ONE\n");
}

TEST_CASE("imza.file mutations outside the workspace follow the ask verdict")
{
    WorkspaceFixture fx;
    imza::test::TempDir outside;
    imza::test::write_file(outside.file("a.txt"), "one\n");
    const std::string a = outside.file("a.txt").string();

    SUBCASE("unattended: the ask fails closed")
    {
        const imza::ToolOutput out = imza::test::run_lua(
            "imza.fs.edit([[" + a + "]], 'one', 'ONE')", fx.host());
        CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
        CHECK(out.text.find("denied") != std::string::npos);
        CHECK(imza::test::read_all(outside.file("a.txt")) == "one\n");
    }

    SUBCASE("attended: approval lets the edit proceed")
    {
        imza::LuaHost host = fx.host();
        host.ask           = [&](imza::ModalPayload payload) {
            const auto& prompt = std::get<imza::PermissionPrompt>(payload);
            CHECK(prompt.name == "edit");
            CHECK(prompt.target == outside.file("a.txt").string());
            const auto& edit = std::get<imza::EditFileRequest>(
                std::get<imza::FilesystemRequest>(prompt.request));
            CHECK(edit.old_text == "one");
            CHECK(edit.new_text == "ONE");
            CHECK_FALSE(prompt.reason.empty());
            std::promise<imza::ModalResult> promise;
            promise.set_value(imza::ModalResult {
                imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" } });
            return promise.get_future();
        };
        const imza::ToolOutput out = imza::test::run_lua(
            "imza.fs.edit([[" + a + "]], 'one', 'ONE')", std::move(host));
        REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
        CHECK(imza::test::read_all(outside.file("a.txt")) == "ONE\n");
    }
}

TEST_CASE("canvas charts emit declarative views from happy-path scripts")
{
    SUBCASE("line with anonymous series returns nothing")
    {
        const imza::ToolOutput out = imza::test::run_lua(
            "return imza.canvas.line({ title = 'CPU', data = { 1, 2, 3 } })");
        REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
        CHECK_FALSE(out.return_value.has_value());
        REQUIRE(out.canvases.size() == 1);
        const imza::CanvasView& chart = out.canvases[0];
        CHECK(chart.kind == imza::CanvasView::Kind::LINE);
        CHECK(chart.title == "CPU");
        REQUIRE(chart.series.size() == 1);
        REQUIRE(chart.series[0].values.size() == 3);
        CHECK(chart.series[0].values[2] == doctest::Approx(3.0));
        REQUIRE(out.dispatch_log.size() == 1);
        CHECK(out.dispatch_log[0].binding == "canvas.line");
        CHECK(out.dispatch_log[0].target == "CPU");
        CHECK(out.dispatch_log[0].ok);
    }

    SUBCASE("line with named series")
    {
        const imza::ToolOutput out = imza::test::run_lua(R"lua(
return imza.canvas.line({
  title = 'Trend',
  data = {
    { label = 'a', values = { 1, 2 } },
    { label = 'b', values = { 3, 4 } },
  },
})
)lua");
        REQUIRE(out.canvases.size() == 1);
        REQUIRE(out.canvases[0].series.size() == 2);
        CHECK(out.canvases[0].series[0].label == "a");
        CHECK(out.canvases[0].series[1].values[1] == doctest::Approx(4.0));
    }

    SUBCASE("bar and pie take labeled points")
    {

        const imza::ToolOutput out = imza::test::run_lua(R"lua(
local bar = imza.canvas.bar({
  title = 'Fruit',
  data = { { label = 'apple', value = 3 }, { label = 'pear', value = 5 } },
})
local pie = imza.canvas.pie({
  data = { { label = 'a', value = 1 }, { label = 'b', value = 2 } },
})
)lua");
        REQUIRE(out.canvases.size() == 2);
        CHECK(out.canvases[0].kind == imza::CanvasView::Kind::BAR);
        CHECK(out.canvases[0].title == "Fruit");
        CHECK(out.canvases[0].series[1].label == "pear");
        CHECK(out.canvases[0].series[1].values[0] == doctest::Approx(5.0));
        CHECK(out.canvases[1].kind == imza::CanvasView::Kind::PIE);
    }

    SUBCASE("surface takes a rectangular z grid")
    {
        const imza::ToolOutput out = imza::test::run_lua(
            "return imza.canvas.surface("
            "{ title = 'Z', data = { { 1, 2, 3 }, { 4, 5, 6 } } })");
        REQUIRE(out.canvases.size() == 1);
        CHECK(out.canvases[0].kind == imza::CanvasView::Kind::SURFACE);
        REQUIRE(out.canvases[0].grid.size() == 2);
        CHECK(out.canvases[0].grid[1][2] == doctest::Approx(6.0));
    }
}

TEST_CASE("canvas rejects malformed and non-positive chart data")
{
    const imza::ToolOutput out = imza::test::run_lua(R"lua(
print(select(2, pcall(imza.canvas.pie,
  { data = { { label = 'x', value = -1 } } })))
print(select(2, pcall(imza.canvas.bar, { data = { { label = 'x' } } })))
print(select(2, pcall(imza.canvas.line, { data = { 1, 'x' } })))
print(select(2, pcall(imza.canvas.surface, { data = { { 1, 2 }, { 3 } } })))
)lua");
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(
        out.text.find("canvas.pie: 'data' point 1 needs a 'label' string and a "
                      "finite positive 'value' number")
        != std::string::npos);
    CHECK(
        out.text.find("canvas.bar: 'data' point 1 needs a 'label' string and a "
                      "finite 'value' number")
        != std::string::npos);
    CHECK(out.text.find("canvas.line: 'data' entry 2 must be a finite number")
        != std::string::npos);
    CHECK(out.text.find("canvas.surface: row 2 must have 2 columns")
        != std::string::npos);
    CHECK(out.canvases.empty());
}

TEST_CASE("imza.fs.mkdir creates nested directories")
{
    WorkspaceFixture fx;
    const std::string path = fx.dir.file("a/b/c").string();
    const imza::ToolOutput out
        = imza::test::run_lua("imza.fs.mkdir([[" + path + "]])", fx.host());
    REQUIRE(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(fs::is_directory(fx.dir.file("a/b/c")));
    REQUIRE(out.dispatch_log.size() == 1);
    CHECK(out.dispatch_log[0].binding == "fs.mkdir");
}
TEST_CASE("imza.fs.mkdir rejects a file occupying the path")
{
    WorkspaceFixture fx;
    imza::test::write_file(fx.dir.file("blocker"), "x\n");
    const imza::ToolOutput out = imza::test::run_lua("imza.fs.mkdir([["
            + fx.dir.file("blocker").string() + "]])\nprint('dead')",
        fx.host());
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("not a directory") != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);
}

// Approves once, asserting the modal carries the removal request.
imza::LuaHost approving_host(WorkspaceFixture& fx)
{
    imza::LuaHost host = fx.host();
    host.ask           = [](imza::ModalPayload payload) {
        const auto& prompt = std::get<imza::PermissionPrompt>(payload);
        CHECK(prompt.name == "remove");
        CHECK(std::holds_alternative<imza::RemoveRequest>(
            std::get<imza::FilesystemRequest>(prompt.request)));
        std::promise<imza::ModalResult> promise;
        promise.set_value(imza::ModalResult {
            imza::ToolVerdict { imza::ToolDecision::ACCEPT_ONCE, "" } });
        return promise.get_future();
    };
    return host;
}

TEST_CASE(
    "imza.fs.remove deletes a file and an empty directory, not a full one")
{
    WorkspaceFixture fx;
    imza::test::write_file(fx.dir.file("gone.txt"), "one\n");
    fs::create_directories(fx.dir.file("empty"));
    fs::create_directories(fx.dir.file("full"));
    imza::test::write_file(fx.dir.file("full/child.txt"), "x\n");

    const imza::ToolOutput file = imza::test::run_lua(
        "imza.fs.remove([[" + fx.dir.file("gone.txt").string() + "]])",
        approving_host(fx));
    REQUIRE(file.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK_FALSE(fs::exists(fx.dir.file("gone.txt")));
    REQUIRE(file.dispatch_log.size() == 1);
    CHECK(file.dispatch_log[0].binding == "fs.remove");
    CHECK(file.dispatch_log[0].ok);

    const imza::ToolOutput empty = imza::test::run_lua(
        "imza.fs.remove([[" + fx.dir.file("empty").string() + "]])",
        approving_host(fx));
    REQUIRE(empty.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK_FALSE(fs::exists(fx.dir.file("empty")));

    const imza::ToolOutput full = imza::test::run_lua("imza.fs.remove([["
            + fx.dir.file("full").string() + "]])\nprint('dead')",
        fx.host());
    CHECK(full.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(full.text.find("not empty") != std::string::npos);
    CHECK(fs::exists(fx.dir.file("full")));
}

TEST_CASE("imza.fs.remove fails closed unattended")
{
    WorkspaceFixture fx;
    imza::test::write_file(fx.dir.file("keep.txt"), "keep\n");
    const std::string path = fx.dir.file("keep.txt").string();

    const imza::ToolOutput out = imza::test::run_lua(
        "imza.fs.remove([[" + path + "]])\nprint('dead')", fx.host());
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("denied") != std::string::npos);
    CHECK(fs::exists(fx.dir.file("keep.txt")));
}

TEST_CASE("imza.shell refuses deletion programs with binding guidance")
{
    ShellFixture fx;
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.shell('rm -rf build')\nprint('dead')", fx.host());
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("'rm' is not permitted") != std::string::npos);
    CHECK(out.text.find("imza.fs.remove") != std::string::npos);
    CHECK(out.text.find("dead") == std::string::npos);
    CHECK(fx.ask_calls == 0);

    // A session grant for the program is refused at the store.
    ShellFixture granted;
    CHECK_FALSE(
        granted.install({ imza::ShellCommandGrant { "rm", std::nullopt } }));
    const imza::ToolOutput still_denied = imza::test::run_lua(
        "imza.shell('rm file')\nprint('dead')", granted.host());
    CHECK(still_denied.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(still_denied.text.find("imza.fs.remove") != std::string::npos);
}

TEST_CASE("imza.json round-trips values and fails closed on bad input")
{
    const imza::ToolOutput out = imza::test::run_lua(R"lua(
local doc = imza.json.decode('{"a":[1,2,3],"b":{"c":true},"d":null}')
print(doc.a[2] == 2, doc.b.c == true, doc.d == nil)
print(imza.json.encode({ x = 1, y = { "a", "b" } }))
print('malformed', imza.json.decode('{not json') == nil)
)lua");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("true    true    true") != std::string::npos);
    CHECK(out.text.find(R"({"x":1,"y":["a","b"]})") != std::string::npos);
    // Malformed input decodes to nil rather than raising.
    CHECK(imza::test::normalize_newlines(out.text).find("malformed    true\n")
        != std::string::npos);
}

TEST_CASE("imza.fs.copy and move transfer a file and fail closed")
{
    imza::test::TempDir dir;
    const std::string source = dir.file("source.txt").string();
    const std::string target = dir.file("target.txt").string();
    imza::test::write_file(dir.file("source.txt"), "payload");

    const imza::ToolOutput copied = imza::test::run_lua(
        "imza.fs.copy([[" + source + "]], [[" + target + "]])");
    CHECK(copied.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(fs::exists(target));
    CHECK(fs::exists(source));

    REQUIRE(copied.diffs.size() == 1);
    CHECK(copied.diffs[0].file == target);
    REQUIRE(copied.diffs[0].rows.size() == 1);
    CHECK(copied.diffs[0].rows[0].kind == imza::DiffRow::Kind::ADD);
    CHECK(copied.diffs[0].rows[0].right == "payload");

    const std::string moved       = dir.file("moved.txt").string();
    const imza::ToolOutput result = imza::test::run_lua(
        "imza.fs.move([[" + target + "]], [[" + moved + "]])");
    CHECK(result.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(fs::exists(moved));
    CHECK_FALSE(fs::exists(target));
    REQUIRE(result.diffs.size() == 2);
    CHECK(result.diffs[0].file == moved);
    CHECK(result.diffs[0].rows[0].kind == imza::DiffRow::Kind::ADD);
    CHECK(result.diffs[1].file == target);
    CHECK(result.diffs[1].rows[0].kind == imza::DiffRow::Kind::REMOVE);
    REQUIRE(result.dispatch_log.size() == 2);
    CHECK(result.dispatch_log[0].binding == "fs.move");
    CHECK(result.dispatch_log[0].target == moved);
    CHECK(result.dispatch_log[1].binding == "fs.move");
    CHECK(result.dispatch_log[1].target == target);

    // A missing source is an error, not a silent no-op.
    const imza::ToolOutput missing = imza::test::run_lua("imza.fs.copy([["
        + dir.file("absent.txt").string() + "]], [["
        + dir.file("out.txt").string() + "]])");
    CHECK(missing.kind == imza::ToolOutput::Kind::ERROR);
}

TEST_CASE("imza.fs.remove shows a deletion diff for a file")
{
    imza::test::TempDir dir;
    imza::test::write_file(dir.file("gone.txt"), "alpha\nbeta\n");
    const std::string path = dir.file("gone.txt").string();

    const imza::ToolOutput out
        = imza::test::run_lua("imza.fs.remove([[" + path + "]])");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK_FALSE(fs::exists(path));
    REQUIRE(out.diffs.size() == 1);
    CHECK(out.diffs[0].file == path);
    REQUIRE(out.diffs[0].rows.size() == 2);
    for (const imza::DiffRow& row : out.diffs[0].rows) {
        CHECK(row.kind == imza::DiffRow::Kind::REMOVE);
    }
}

TEST_CASE("canvas caps charts per run and fails closed")
{
    const imza::ToolOutput out = imza::test::run_lua(R"lua(
for _ = 1, 16 do
  imza.canvas.line({ data = { 1, 2 } })
end
print(select(2, pcall(imza.canvas.line, { data = { 1, 2 } })))
)lua");
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("canvas.line: too many charts in one run")
        != std::string::npos);
    CHECK(out.canvases.size() == 16);
}
TEST_CASE("session.info reports host snapshot and errors when unwired")
{
    const imza::ToolOutput missing = imza::test::run_lua("imza.session.info()");
    CHECK(missing.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(missing.text.find("unavailable") != std::string::npos);

    imza::LuaHost host;
    host.session_info = [] {
        return imza::LuaHost::SessionInfo {
            .workspace         = "/tmp/ws",
            .mode              = "plan",
            .title             = "T",
            .prompt_tokens     = 10,
            .completion_tokens = 5,
            .total_tokens      = 15,
            .cost              = 0.5,
            .context_used      = 10,
            .context_limit     = 1000,
        };
    };
    const imza::ToolOutput out = imza::test::run_lua(
        "local info = imza.session.info()\n"
        "print(info.workspace, info.mode, info.title, info.usage.total, "
        "info.context.used .. '/' .. info.context.limit)",
        std::move(host));
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text == "/tmp/ws    plan    T    15    10/1000\n");
}

TEST_CASE("session.search finds transcript matches with limit and reverse")
{
    imza::LuaHost host;
    std::vector<imza::ConversationItem> items;
    items.push_back(imza::UserTurn { "find the alpha needle here" });
    items.push_back(imza::AssistantTurn { .markdown = "no match" });
    items.push_back(imza::ToolCall { .args = "{\"q\":\"alpha\"}" });
    items.push_back(imza::UserTurn { "alpha again at the end" });
    host.search_transcript = [&] { return items; };

    const imza::ToolOutput out = imza::test::run_lua(
        "local hits = imza.session.search('alpha')\n"
        "for _, h in ipairs(hits) do print(h.index, h.kind) end\n"
        "print('count', #hits)",
        std::move(host));
    // run_lua takes the host by value and moves from it, so restore the
    // transcript hook for the follow-up scripts below.
    host.search_transcript = [&] { return items; };
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("count    3") != std::string::npos);
    // Tool calls contribute their args as a separate haystack kind.
    CHECK(out.text.find("2    tool args") != std::string::npos);
    CHECK(out.text.find("3    user") != std::string::npos);

    const imza::ToolOutput limited = imza::test::run_lua(
        "local hits = imza.session.search('alpha', { limit = 1 })\n"
        "print(#hits, hits.truncated ~= nil)",
        host);
    CHECK(limited.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(limited.text == "1    true\n");

    const imza::ToolOutput reversed = imza::test::run_lua(
        "local hits = imza.session.search('alpha', { reverse = true })\n"
        "print(hits[1].index)",
        host);
    CHECK(reversed.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(reversed.text == "3\n");

    const imza::ToolOutput absent
        = imza::test::run_lua("print(#imza.session.search('zzz'))", host);
    CHECK(absent.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(absent.text == "0\n");
}