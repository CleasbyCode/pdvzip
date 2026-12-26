#pragma once

#include "crc32.h"
#include <string_view>

// Big-endian 32-bit fields (PNG chunk lengths, dimensions and CRCs). Both
// throw std::out_of_range past the end of data; writeBe32 also throws for a
// value that does not fit in 32 bits.
void writeBe32(std::span<Byte> data, std::size_t offset, std::size_t value);
[[nodiscard]] uint32_t readBe32(std::span<const Byte> data, std::size_t offset);

[[nodiscard]] std::size_t checkedAdd(std::size_t lhs, std::size_t rhs, std::string_view context);
[[nodiscard]] std::size_t checkedMultiply(std::size_t lhs, std::size_t rhs, std::string_view context);

namespace binary_utils_detail {
	[[noreturn]] void throwOutOfRange(std::string_view fn_name);
}

[[nodiscard]] inline uint16_t readLe16(std::span<const Byte> data, std::size_t offset) {
	if (offset > data.size() || data.size() - offset < 2) {
		binary_utils_detail::throwOutOfRange("readLe16");
	}
	return static_cast<uint16_t>(
		  static_cast<uint16_t>(data[offset])
		| (static_cast<uint16_t>(data[offset + 1]) << 8));
}

[[nodiscard]] inline uint32_t readLe32(std::span<const Byte> data, std::size_t offset) {
	if (offset > data.size() || data.size() - offset < 4) {
		binary_utils_detail::throwOutOfRange("readLe32");
	}
	return  static_cast<uint32_t>(data[offset])
	     | (static_cast<uint32_t>(data[offset + 1]) << 8)
	     | (static_cast<uint32_t>(data[offset + 2]) << 16)
	     | (static_cast<uint32_t>(data[offset + 3]) << 24);
}

inline void writeLe16(std::span<Byte> data, std::size_t offset, uint16_t value) {
	if (offset > data.size() || data.size() - offset < 2) {
		binary_utils_detail::throwOutOfRange("writeLe16");
	}
	data[offset]     = static_cast<Byte>(value & 0xFF);
	data[offset + 1] = static_cast<Byte>((value >> 8) & 0xFF);
}

inline void writeLe32(std::span<Byte> data, std::size_t offset, uint32_t value) {
	if (offset > data.size() || data.size() - offset < 4) {
		binary_utils_detail::throwOutOfRange("writeLe32");
	}
	data[offset]     = static_cast<Byte>(value & 0xFF);
	data[offset + 1] = static_cast<Byte>((value >> 8) & 0xFF);
	data[offset + 2] = static_cast<Byte>((value >> 16) & 0xFF);
	data[offset + 3] = static_cast<Byte>((value >> 24) & 0xFF);
}

[[nodiscard]] inline bool hasLe32Signature(std::span<const Byte> data, std::size_t offset, uint32_t signature) {
	return offset <= data.size() && data.size() - offset >= 4 && readLe32(data, offset) == signature;
}
