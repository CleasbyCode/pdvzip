#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

using Byte = std::uint8_t;

// Continues a zlib-style CRC-32 (start from 0). LodePNG's chunk CRCs
// (lodepng_crc32) use the same code.
[[nodiscard]] std::uint32_t crc32Update(std::uint32_t crc, std::span<const Byte> data) noexcept;

// Combines crc1 = CRC(A) and crc2 = CRC(B) into CRC(A || B) where len2 = |B|.
[[nodiscard]] std::uint32_t crc32Combine(std::uint32_t crc1, std::uint32_t crc2, std::size_t len2) noexcept;

// Computes CRC-32 over data, splitting large buffers across worker threads and
// merging partial CRCs via crc32Combine().
[[nodiscard]] std::uint32_t crc32Parallel(std::span<const Byte> data) noexcept;
