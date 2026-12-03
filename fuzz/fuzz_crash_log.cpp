#include <cstddef>
#include <cstdint>
#include <string_view>

#include "core/crash_log.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    (void)playfin::core::scanCrashes(text, 0);
    (void)playfin::core::scanCrashes(text, size / 2);
    return 0;
}
