#include <doctest/doctest.h>

#include <string>

#include "platform/credential_subsystem.h"

TEST_CASE("plaintext mode settles immediately and stores nothing")
{
    imza::CredentialSubsystem store(imza::CredentialSubsystem::Mode::PLAINTEXT);
    CHECK(store.ready());
    CHECK_FALSE(store.is_keychain_available());
    CHECK(store.unavailable_reason().empty());

    imza::Status status = imza::Status::OK;
    CHECK(store.get("provider/test", status).empty());
    CHECK(status == imza::Status::NOT_FOUND);
    CHECK(store.set("provider/test", "value") == imza::Status::CONFIG_ERROR);
    CHECK(store.remove("provider/test") == imza::Status::CONFIG_ERROR);
    CHECK(store.has("provider/test") == imza::Status::NOT_FOUND);
    CHECK_FALSE(store.cached_secret("provider/test").has_value());
}

TEST_CASE("a refused write degrades the store and names the reason")
{
    using imza::Status;
    imza::CredentialSubsystem store(imza::CredentialSubsystem::Mode::PLAINTEXT);
    store.enable_keychain_for_test(
        [](const std::string&, const std::string&, std::string& reason) {
            reason = "the keychain is locked";
            return Status::CONFIG_ERROR;
        });
    REQUIRE(store.is_keychain_available());

    CHECK(store.set("provider/x", "secret") == Status::CONFIG_ERROR);
    CHECK_FALSE(store.is_keychain_available());
    CHECK(store.unavailable_reason() == "the keychain is locked");
}
