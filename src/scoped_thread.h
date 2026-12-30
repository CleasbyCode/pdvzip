#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <thread>
#include <utility>

class ScopedThread {
public:
	ScopedThread() noexcept = default;
	template <typename Fn, typename... Args>
	explicit ScopedThread(Fn&& fn, Args&&... args)
		: thread_(std::forward<Fn>(fn), std::forward<Args>(args)...) {}
	ScopedThread(ScopedThread&&) noexcept = default;
	ScopedThread& operator=(ScopedThread&& other) noexcept {
		if (this != &other) {
			if (thread_.joinable()) thread_.join();
			thread_ = std::move(other.thread_);
		}
		return *this;
	}
	ScopedThread(const ScopedThread&) = delete;
	ScopedThread& operator=(const ScopedThread&) = delete;
	~ScopedThread() { if (thread_.joinable()) thread_.join(); }

private:
	std::thread thread_{};
};

inline constexpr std::size_t MAX_SLICES = 8;
inline constexpr std::size_t MIN_SLICE_BYTES = 4 * 1024 * 1024;
inline constexpr std::size_t PARALLEL_SLICE_THRESHOLD = 2 * MIN_SLICE_BYTES;

template <typename Fn>
void forEachSlice(std::size_t size, const Fn& fn) {
	if (size < PARALLEL_SLICE_THRESHOLD) {
		fn(0, 0, size);
		return;
	}
	const std::size_t count = std::min<std::size_t>({
		size / MIN_SLICE_BYTES, MAX_SLICES, std::max(1U, std::thread::hardware_concurrency())});
	const std::size_t slice = size / count + (size % count != 0);
	const auto run = [&fn, size, slice](std::size_t idx) {
		const std::size_t off = idx * slice;
		fn(idx, off, std::min(slice, size - off));
	};

	std::array<ScopedThread, MAX_SLICES - 1> workers;
	std::size_t started = 1;
	try {
		for (; started < count; ++started) workers[started - 1] = ScopedThread(run, started);
	} catch (const std::exception&) {}
	run(0);
	for (std::size_t idx = started; idx < count; ++idx) run(idx);
}
