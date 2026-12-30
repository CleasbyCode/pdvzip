#pragma once

#include "crc32.h"
#include <string_view>

void writeBe32(std::span<Byte> data, std::size_t offset, std::size_t value);
[[nodiscard]] uint32_t readBe32(std::span<const Byte> data, std::size_t offset);
[[nodiscard]] std::size_t checkedAdd(std::size_t lhs, std::size_t rhs, std::string_view context);
[[nodiscard]] std::size_t checkedMultiply(std::size_t lhs, std::size_t rhs, std::string_view context);

namespace binary_utils_detail {
	[[noreturn]] void throwOutOfRange(std::string_view fn_name);
	inline void checkBounds(std::size_t size, std::size_t offset, std::size_t count, std::string_view fn) {
		if (offset > size || size - offset < count) throwOutOfRange(fn);
	}
}

[[nodiscard]] inline uint16_t readLe16(std::span<const Byte> data, std::size_t offset) {
	binary_utils_detail::checkBounds(data.size(), offset, 2, "readLe16");
	return static_cast<uint16_t>(static_cast<uint16_t>(data[offset]) | (static_cast<uint16_t>(data[offset + 1]) << 8));
}

[[nodiscard]] inline uint32_t readLe32(std::span<const Byte> data, std::size_t offset) {
	binary_utils_detail::checkBounds(data.size(), offset, 4, "readLe32");
	return static_cast<uint32_t>(data[offset])
		| (static_cast<uint32_t>(data[offset + 1]) << 8)
		| (static_cast<uint32_t>(data[offset + 2]) << 16)
		| (static_cast<uint32_t>(data[offset + 3]) << 24);
}

inline void writeLe16(std::span<Byte> data, std::size_t offset, uint16_t value) {
	binary_utils_detail::checkBounds(data.size(), offset, 2, "writeLe16");
	data[offset]     = static_cast<Byte>(value & 0xFF);
	data[offset + 1] = static_cast<Byte>((value >> 8) & 0xFF);
}

inline void writeLe32(std::span<Byte> data, std::size_t offset, uint32_t value) {
	binary_utils_detail::checkBounds(data.size(), offset, 4, "writeLe32");
	data[offset]     = static_cast<Byte>(value & 0xFF);
	data[offset + 1] = static_cast<Byte>((value >> 8) & 0xFF);
	data[offset + 2] = static_cast<Byte>((value >> 16) & 0xFF);
	data[offset + 3] = static_cast<Byte>((value >> 24) & 0xFF);
}

[[nodiscard]] inline bool hasLe32Signature(std::span<const Byte> data, std::size_t offset, uint32_t signature) {
	return offset <= data.size() && data.size() - offset >= 4 && readLe32(data, offset) == signature;
}
