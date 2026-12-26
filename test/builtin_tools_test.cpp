#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "conversation/session.h"
#include "test_fs.h"
#include "workspace/skills.h"
#include "tools/tool.h"

TEST_CASE("builtin tools expose the current tool set")
{
    auto state       = imza::make_lua_state();
    const auto tools = imza::default_tools({ }, { }, *state);

    REQUIRE(imza::find_tool(tools, "load_skill") != nullptr);
    REQUIRE(imza::find_tool(tools, "lua") != nullptr);
    REQUIRE(imza::find_tool(tools, "load_module") != nullptr);
    // Delegation is the imza.subagent module inside the lua sandbox, not a
    // roster tool.
    CHECK(imza::find_tool(tools, "subagent") == nullptr);

    // A name the roster does not carry fails dispatch.
    const auto disabled = imza::dispatch_tool(
        tools, { "shell", R"({"command":"echo unavailable"})", "", "" });
    CHECK(disabled.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(disabled.text == "unknown tool: shell");
}

TEST_CASE("the skill tool handler reads instructions and records the load")
{
    const imza::test::TempDir root;
    const auto path = root.file("SKILL.md");
    imza::test::write_file(path, "documented workflow");
    const imza::Skill skill { "docs", "Documentation workflow", path,
        imza::Skill::Scope::GLOBAL, std::nullopt };
    auto session = std::make_shared<imza::Session>();
    imza::SkillToolDeps deps;
    deps.catalog = [skill] { return std::vector<imza::Skill> { skill }; };
    deps.session = [session] -> imza::Session& { return *session; };

    const auto tool = imza::make_skill_tool(std::move(deps));
    const auto out
        = tool.run({ "load_skill", R"json({"name":"docs"})json", "", "" });
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("documented workflow") != std::string::npos);
    // Loading through the tool records the skill so the gate stops asking.
    CHECK(session->is_skill_loaded(path));

    const auto missing
        = tool.run({ "load_skill", R"json({"name":"absent"})json", "", "" });
    CHECK(missing.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(missing.text == "load_skill: unknown or unavailable skill");
}

TEST_CASE("the skill tool reads instructions without a store")
{
    const imza::test::TempDir root;
    const auto path = root.file("SKILL.md");
    imza::test::write_file(path, "instructions");
    const imza::Skill skill { "docs", "d", path, imza::Skill::Scope::GLOBAL,
        std::nullopt };
    imza::SkillToolDeps deps;
    deps.catalog    = [skill] { return std::vector<imza::Skill> { skill }; };
    const auto tool = imza::make_skill_tool(std::move(deps));
    const auto out
        = tool.run({ "load_skill", R"json({"name":"docs"})json", "", "" });
    CHECK(out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(out.text.find("instructions") != std::string::npos);
}
