#pragma once

#include <cstddef>
#include <cstdint>

namespace halite::hash_detail
{
    std::uint32_t crc32_bytes(const unsigned char* data, std::size_t length, std::uint32_t seed);
} // namespace halite::hash_detail
