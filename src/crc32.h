#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

using Byte = std::uint8_t;

[[nodiscard]] std::uint32_t crc32Update(std::uint32_t crc, std::span<const Byte> data) noexcept;
[[nodiscard]] std::uint32_t crc32Combine(std::uint32_t crc1, std::uint32_t crc2, std::size_t len2) noexcept;
[[nodiscard]] std::uint32_t crc32Parallel(std::span<const Byte> data) noexcept;
