#pragma once

#include <cstdint>
#include <span>

using Byte = std::uint8_t;

// Continues a zlib-style CRC-32 (start from 0): hardware-accelerated
// (x86 PCLMULQDQ / ARM64 CRC32) when available. LodePNG's chunk CRCs
// (lodepng_crc32) use the same code.
[[nodiscard]] std::uint32_t crc32Update(std::uint32_t crc, std::span<const Byte> data) noexcept;
