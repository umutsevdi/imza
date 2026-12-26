#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace imza {

// SHA-256 (FIPS 180-4), local so no crypto dependency enters the link.
std::array<std::uint8_t, 32> sha256(std::string_view input);

} // namespace imza
