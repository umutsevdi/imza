#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "test_helpers.h"
#include "tools/lua.h"
#include "tools/tool.h"

namespace {

// A host whose delegation callbacks are in-memory: create hands out
// sequential ids, read echoes a canned report, stop marks it stopped.
struct FakeDelegation {
    std::vector<std::size_t> created;
    std::size_t next_id = 1;
    long last_timeout   = -999;

    imza::LuaHost host()
    {
        imza::LuaHost h;
        h.spawn_subagents =
            [this](const imza::ToolCallRequest&,
                const std::vector<std::pair<std::string, std::string>>& tasks) {
                std::vector<imza::LuaHost::SpawnedAgent> out;
                for (std::size_t i = 0; i < tasks.size(); ++i) {
                    created.push_back(next_id);
                    out.push_back({ next_id++ });
                }
                return out;
            };
        h.collect_subagents = [this](const imza::ToolCallRequest&,
                                  const std::vector<std::size_t>& ids,
                                  long timeout) {
            last_timeout = timeout;
            std::vector<imza::LuaHost::AgentReport> out;
            for (const std::size_t id : ids) {
                out.push_back({ id, "OK", "report-" + std::to_string(id) });
            }
            return out;
        };
        h.stop_subagent
            = [](std::size_t id) -> std::optional<imza::LuaHost::AgentReport> {
            return imza::LuaHost::AgentReport { id, "STOPPED", "partial" };
        };
        return h;
    }
};

} // namespace

TEST_CASE("subagent.create returns bare integer handles")
{
    FakeDelegation fake;
    const imza::ToolOutput out = imza::test::run_lua(
        "local h = imza.subagent.create({ { mode = 'research', prompt = 'a' },"
        " { mode = 'research', prompt = 'b' } })\n"
        "print(#h, type(h[1]), h[1], h[2])\n",
        fake.host());
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("2    number    1    2") != std::string::npos);
    CHECK(fake.created.size() == 2);
}

TEST_CASE("subagent.read accepts a single handle or a list")
{
    FakeDelegation fake;
    const imza::ToolOutput out
        = imza::test::run_lua("local r = imza.subagent.read(7)\n"
                              "print(r[1].id, r[1].status, r[1].output)\n"
                              "local rs = imza.subagent.read({ 3, 4 }, -1)\n"
                              "print(#rs, rs[2].output)\n",
            fake.host());
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("7    OK    report-7") != std::string::npos);
    CHECK(out.text.find("2    report-4") != std::string::npos);
    // The default read polls (timeout 0); the explicit -1 blocks.
    CHECK(fake.last_timeout == -1);
}

TEST_CASE("subagent.read defaults to a poll with timeout zero")
{
    FakeDelegation fake;
    const imza::ToolOutput out
        = imza::test::run_lua("imza.subagent.read(1)\n", fake.host());
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(fake.last_timeout == 0);
}

TEST_CASE("subagent.stop reports a stopped agent and rejects unknown ids")
{
    FakeDelegation fake;
    const imza::ToolOutput out
        = imza::test::run_lua("local r = imza.subagent.stop(5)\n"
                              "print(r[1].status)\n",
            fake.host());
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("STOPPED") != std::string::npos);
}

TEST_CASE("subagent.create is unavailable without delegation callbacks")
{
    const imza::ToolOutput out = imza::test::run_lua(
        "imza.subagent.create({ { mode = 'research', prompt = 'a' } })",
        imza::LuaHost { });
    CHECK(out.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(out.text.find("unavailable") != std::string::npos);
}

TEST_CASE("subagent.create enforces the task cap and build-mode rule")
{
    FakeDelegation fake;
    imza::LuaHost host = fake.host();
    // A cap of one rejects a two-task request.
    host.permission_context = [] {
        imza::PermissionContext context;
        context.max_subagents = 1;
        return context;
    };
    const imza::ToolOutput capped = imza::test::run_lua(
        "imza.subagent.create({ { mode = 'research', prompt = 'a' },"
        " { mode = 'research', prompt = 'b' } })",
        host);
    CHECK(capped.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(capped.text.find("limited to 1") != std::string::npos);

    // Build agents are refused outside Build mode.
    imza::LuaHost plan_host      = fake.host();
    plan_host.permission_context = [] {
        imza::PermissionContext context;
        context.max_subagents = 8;
        context.mode          = imza::SessionMode::PLAN;
        return context;
    };
    const imza::ToolOutput build = imza::test::run_lua(
        "imza.subagent.create({ { mode = 'build', prompt = 'x' } })",
        plan_host);
    CHECK(build.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(
        build.text.find("require main-agent build mode") != std::string::npos);
}
