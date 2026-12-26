#pragma once

#include "crc32.h"
#include <memory>
#include <utility>
#include <vector>

using vBytes = std::vector<Byte>;

// Owning contiguous byte buffer whose sized constructor uses default
// initialization (make_unique_for_overwrite), avoiding an upfront zero-fill of
// large buffers that are overwritten immediately (e.g. archive reads or
// resized pixel buffers).
class ByteBuffer {
public:
	ByteBuffer() noexcept = default;
	explicit ByteBuffer(std::size_t size)
		: data_(size ? std::make_unique_for_overwrite<Byte[]>(size) : nullptr),
		  size_(size) {}
	ByteBuffer(ByteBuffer&& other) noexcept
		: data_(std::move(other.data_)),
		  size_(std::exchange(other.size_, 0)) {}
	ByteBuffer& operator=(ByteBuffer&& other) noexcept {
		if (this != &other) {
			data_ = std::move(other.data_);
			size_ = std::exchange(other.size_, 0);
		}
		return *this;
	}
	ByteBuffer(const ByteBuffer&) = delete;
	ByteBuffer& operator=(const ByteBuffer&) = delete;
	~ByteBuffer() = default;

	[[nodiscard]] Byte* data() noexcept { return data_.get(); }
	[[nodiscard]] const Byte* data() const noexcept { return data_.get(); }
	[[nodiscard]] std::size_t size() const noexcept { return size_; }

	[[nodiscard]] Byte& operator[](std::size_t index) noexcept { return data_[index]; }
	[[nodiscard]] const Byte& operator[](std::size_t index) const noexcept { return data_[index]; }

	[[nodiscard]] Byte* begin() noexcept { return data_.get(); }
	[[nodiscard]] Byte* end() noexcept { return data_.get() + size_; }
	[[nodiscard]] const Byte* begin() const noexcept { return data_.get(); }
	[[nodiscard]] const Byte* end() const noexcept { return data_.get() + size_; }

	void reset() noexcept {
		data_.reset();
		size_ = 0;
	}

private:
	std::unique_ptr<Byte[]> data_{};
	std::size_t size_{0};
};
