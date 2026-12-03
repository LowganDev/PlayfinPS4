#include <cstddef>
#include <cstdint>
#include <string_view>

#include "seerr/parse.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    (void)playfin::seerr::parseSearch(text);
    (void)playfin::seerr::parseDetails(text, playfin::seerr::Kind::Series);
    (void)playfin::seerr::failureOf(403, text);
    return 0;
}
