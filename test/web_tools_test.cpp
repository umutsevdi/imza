#include <doctest/doctest.h>

#include <filesystem>
#include <string>

#include "common/url.h"
#include "common/util.h"
#include "loopback_http.h"
#include "network/network.h"
#include "network/web.h"
#include "permissions/permission_store.h"
#include "test_fs.h"
#include "test_helpers.h"
#include "tools/lua.h"
#include "tools/tool.h"
#include "workspace/environment.h"

TEST_CASE("normalize_web_url upgrades http and rejects bad schemes")
{
    std::string out;

    REQUIRE(imza::normalize_web_url("http://example.com/a", out)
        == imza::Status::OK);
    CHECK(out == "https://example.com/a");

    REQUIRE(imza::normalize_web_url("  HTTPS://Example.COM/x  ", out)
        == imza::Status::OK);
    CHECK(out == "HTTPS://Example.COM/x");

    REQUIRE(imza::normalize_web_url("https://example.com", out)
        == imza::Status::OK);
    CHECK(out == "https://example.com");

    CHECK(imza::normalize_web_url("ftp://example.com", out)
        == imza::Status::INVALID_URL);
    CHECK(imza::normalize_web_url("file:///etc/passwd", out)
        == imza::Status::INVALID_URL);
    CHECK(imza::normalize_web_url("example.com", out)
        == imza::Status::INVALID_URL);
    CHECK(imza::normalize_web_url("", out) == imza::Status::INVALID_URL);
}

TEST_CASE("parse_http_url, local host check, and domain patterns")
{
    imza::ParsedUrl parsed;
    REQUIRE(imza::parse_http_url("http://LOCALHOST:3000/api?a=1#frag", parsed));
    CHECK(parsed.normalized() == "http://localhost:3000/api?a=1");
    CHECK(imza::is_local_web_host(parsed.host));
    CHECK(imza::is_local_web_host("192.168.1.42"));
    CHECK_FALSE(imza::is_local_web_host("example.com"));

    CHECK_FALSE(imza::parse_http_url("https://trusted.com@evil.com/x", parsed));
    CHECK_FALSE(
        imza::parse_http_url("https://evil.com\\@trusted.com/x", parsed));
    CHECK_FALSE(imza::parse_http_url("file:///etc/passwd", parsed));

    std::string norm;
    REQUIRE(imza::domain_pattern_valid("  *.Docs.RS. ", norm));
    CHECK(norm == "*.docs.rs");
    CHECK_FALSE(imza::domain_pattern_valid("docs.rs/path", norm));

    imza::ParsedUrl sub, apex;
    REQUIRE(imza::parse_http_url("https://api.docs.rs/x", sub));
    REQUIRE(imza::parse_http_url("https://docs.rs/x", apex));
    CHECK(imza::domain_pattern_matches("*.docs.rs", sub));
    CHECK_FALSE(imza::domain_pattern_matches("*.docs.rs", apex));
    CHECK(imza::domain_pattern_covers("*.docs.rs", "api.docs.rs"));

    std::string resolved;
    REQUIRE(imza::resolve_redirect_url(
        "https://docs.rs/tokio/latest/index.html", "../sync/", resolved));
    CHECK(resolved == "https://docs.rs/tokio/sync/");
}

TEST_CASE("truncate_utf8 keeps complete sequences")
{
    const std::string two_byte   = "a"
                                   "\xc3"
                                   "\xa9"
                                   "b";
    const std::string three_byte = "\xe6"
                                   "\x97"
                                   "\xa5";
    const std::string four_byte  = "\xf0"
                                   "\x9f"
                                   "\x98"
                                   "\x80";

    CHECK(imza::truncate_utf8(two_byte, 10) == two_byte);
    CHECK(imza::truncate_utf8(two_byte, 1) == "a");
    CHECK(imza::truncate_utf8(two_byte, 2) == "a");
    CHECK(imza::truncate_utf8(two_byte, 3)
        == "a"
           "\xc3"
           "\xa9");
    CHECK(imza::truncate_utf8(three_byte + "x", 3) == three_byte);
    CHECK(imza::truncate_utf8(three_byte + "x", 2) == "");
    CHECK(imza::truncate_utf8(four_byte, 4) == four_byte);
    CHECK(imza::truncate_utf8(four_byte + four_byte, 7) == four_byte);
    CHECK(imza::truncate_utf8("plain", 3) == "pla");
    CHECK(imza::truncate_utf8("", 5) == "");
}

TEST_CASE("html_to_text handles markup, entities, and text")
{
    const std::string html
        = "<html><head><title>T</title><style>.x{color:red}</style></head>\n"
          "<body><h1>Hello</h1><p>World &amp; more &#39;quoted&#39; text</p>\n"
          "<script>var a = 1 < 2;</script>\n"
          "<!-- hidden comment -->\n"
          "<ul><li>one</li><li>two</li></ul>\n"
          "<a href=\"x\">link text</a></body></html>";

    CHECK(imza::html_to_text(html)
        == "Hello\nWorld & more 'quoted' text\none\ntwo\nlink text");
    CHECK(imza::html_to_text("a &foo; b") == "a &foo; b");
    CHECK(imza::html_to_text("<span>just</span> text") == "just text");
    CHECK(imza::html_to_text("<p>line<br>break</p>") == "line\nbreak");
    CHECK(imza::html_to_text("&#65;&#x42;") == "AB");
    CHECK(imza::html_to_text("") == "");
    CHECK(imza::html_to_text("plain words") == "plain words");
    CHECK(imza::html_to_text("&#xD800;") == "&#xD800;");
    CHECK(imza::html_to_text("&#xdc00;") == "&#xdc00;");
    CHECK(imza::html_to_text("&#xDFFF;") == "&#xDFFF;");
    CHECK(imza::html_to_text("&#xD7FF;") != "&#xD7FF;");
    CHECK(imza::html_to_text("<p>&#xD800; ok</p>") == "&#xD800; ok");
    CHECK(imza::html_to_text("&#12abc;") == "&#12abc;");
    CHECK(imza::html_to_text("&#x1g;") == "&#x1g;");
}

TEST_CASE("artifacts directory sweeps stale files only when unlocked")
{
    imza::test::TempDir temp;
    const auto artifacts = temp.path / "artifacts";
    std::filesystem::create_directories(artifacts);
    imza::test::write_file(artifacts / "stale.bin", "old");

    std::optional<imza::FileLock> lock1;
    imza::prepare_imza_artifacts_directory(temp.path, lock1);
    CHECK_FALSE(std::filesystem::exists(artifacts / "stale.bin"));

    imza::test::write_file(artifacts / "live.pdf", "current");
    std::optional<imza::FileLock> lock2;
    imza::prepare_imza_artifacts_directory(temp.path, lock2);
    CHECK(std::filesystem::exists(artifacts / "live.pdf"));

    lock1.reset();
    lock2.reset();
    std::optional<imza::FileLock> lock3;
    imza::prepare_imza_artifacts_directory(temp.path, lock3);
    CHECK_FALSE(std::filesystem::exists(artifacts / "live.pdf"));
}

TEST_CASE("imza.web.fetch handles to_text, mutations, downloads, and "
          "permissions over loopback")
{
    imza::test::LoopbackHttpServer server;
    server.handle = [](imza::test::detail::Socket fd,
                        const imza::test::LoopbackRequest& req) {
        if (req.path == "/page") {
            imza::test::LoopbackHttpServer::respond(fd, "HTTP/1.1 200 OK",
                { "Content-Type: text/html" }, "<h1>Hello</h1><p>World</p>");
            return;
        }
        if (req.path == "/echo" && req.method == "POST") {
            imza::test::LoopbackHttpServer::respond(fd, "HTTP/1.1 201 Created",
                { "Content-Type: application/json" }, req.body);
            return;
        }
        if (req.path == "/notes.md") {
            imza::test::LoopbackHttpServer::respond(fd, "HTTP/1.1 200 OK",
                { "Content-Type: text/markdown" }, "# Spec\nBody\n");
            return;
        }
        if (req.path == "/install.sh") {
            imza::test::LoopbackHttpServer::respond(fd, "HTTP/1.1 200 OK",
                { "Content-Type: text/plain" }, "#!/bin/sh\necho hi\n");
            return;
        }
        if (req.path == "/redir") {
            imza::test::LoopbackHttpServer::respond(fd, "HTTP/1.1 302 Found",
                { "Location: /page" }, "");
            return;
        }
        imza::test::LoopbackHttpServer::respond(
            fd, "HTTP/1.1 404 Not Found", { "Content-Type: text/plain" }, "no");
    };
    REQUIRE(server.start());

    imza::test::TempDir temp;
    const auto artifacts = temp.path / "artifacts";
    std::filesystem::create_directories(artifacts);

    imza::PermissionStore store;
    int asks                         = 0;
    imza::ToolDecision next_decision = imza::ToolDecision::ACCEPT_FOR_SESSION;

    auto make_host = [&](imza::SessionMode mode, imza::WebAccessMode web_mode) {
        imza::LuaHost host;
        host.web_enabled         = web_mode != imza::WebAccessMode::OFF;
        host.artifacts_directory = [artifacts] { return artifacts; };
        host.install_grants      = [&store](imza::PermissionStore::Grants g) {
            return store.install(std::move(g));
        };
        host.permission_context = [&store, mode, web_mode] {
            imza::PermissionContext ctx;
            ctx.grants     = store.snapshot();
            ctx.mode       = mode;
            ctx.web_access = web_mode;
            return ctx;
        };
        host.ask = [&asks, &next_decision](imza::ModalPayload) {
            ++asks;
            std::promise<imza::ModalResult> p;
            p.set_value(imza::ToolVerdict { next_decision, "" });
            return p.get_future();
        };
        return host;
    };

    const auto host = make_host(
        imza::SessionMode::BUILD, imza::WebAccessMode::RELAXED);

    // Relaxed accepts loopback GET without prompting; to_text strips HTML.
    const auto get_out = imza::test::run_lua(
        "local r = imza.web.fetch('" + server.base_url()
            + "/redir', { to_text = true })\n"
              "print(r.status, r.ok, r.download_path == nil, #r.headers > 0)\n"
              "print(r.body)",
        host);
    CHECK(get_out.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(asks == 0);
    CHECK(get_out.text.find("200") != std::string::npos);
    CHECK(get_out.text.find("Hello\nWorld") != std::string::npos);

    // download and to_text are mutually exclusive.
    const auto mutex_out = imza::test::run_lua(
        "imza.web.fetch('" + server.base_url()
            + "/page', { download = true, to_text = true })",
        host);
    CHECK(mutex_out.kind == imza::ToolOutput::Kind::ERROR);

    // POST rejected in Plan, asks in Build (with headers array).
    const auto plan_post = imza::test::run_lua(
        "imza.web.fetch('" + server.base_url()
            + "/echo', { method='POST', body='{\"a\":1}' })",
        make_host(imza::SessionMode::PLAN, imza::WebAccessMode::RELAXED));
    CHECK(plan_post.kind == imza::ToolOutput::Kind::ERROR);

    const auto build_post = imza::test::run_lua(
        "local r = imza.web.fetch('" + server.base_url()
            + "/echo', { method='POST', headers={'Content-Type: application/json'}, body='{\"a\":1}' })\n"
              "print(r.status, r.body)",
        host);
    CHECK(build_post.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(asks == 1);
    CHECK(build_post.text.find("201") != std::string::npos);

    // download=true replaces body with download_path inside artifacts/.
    const auto dl1 = imza::test::run_lua(
        "local r = imza.web.fetch('" + server.base_url()
            + "/notes.md', { download = true })\n"
              "print(r.body == nil, r.truncated == nil, r.download_path)",
        host);
    CHECK(dl1.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(dl1.text.find("true    true") != std::string::npos);
    CHECK(std::filesystem::exists(artifacts / "notes.md"));

    // Second download of same name suffixes cleanly.
    const auto dl2 = imza::test::run_lua(
        "local r = imza.web.fetch('" + server.base_url()
            + "/notes.md', { download = true })\nprint(r.download_path)",
        host);
    CHECK(dl2.kind == imza::ToolOutput::Kind::OUTPUT);
    CHECK(std::filesystem::exists(artifacts / "notes-2.md"));

    // Blacklisted script extension asks even on local host.
    next_decision         = imza::ToolDecision::REJECT;
    const int asks_before = asks;
    const auto script_dl  = imza::test::run_lua(
        "imza.web.fetch('" + server.base_url()
            + "/install.sh', { download = true })",
        host);
    CHECK(script_dl.kind == imza::ToolOutput::Kind::ERROR);
    CHECK(asks == asks_before + 1);
    CHECK_FALSE(std::filesystem::exists(artifacts / "install.sh"));

    server.stop();
}
