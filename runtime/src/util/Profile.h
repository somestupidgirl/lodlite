#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>

namespace lodlite::prof
{
	using Clock = std::chrono::steady_clock;

	enum class Bucket : std::uint8_t
	{
		kStandIn = 0,
		kDetach,
		kWaterUnreg,
		kDeliver,
		kSwap,
		kAttach,
		kAnimStart,
		kWaterReg,
		kRingTick,
		kRingEnter,
		kRingLeave,
		kDynAnim,
		kDynEval,
		kRefresh,
		kOcclusion,
		kCount
	};

	namespace detail
	{
		inline std::atomic<bool> g_enabled{ false };
	}

	inline bool Enabled() noexcept
	{
		return detail::g_enabled.load(std::memory_order_relaxed);
	}

	// Initializes profiler settings from lodlite.ini [Debug]. Call once at plugin load.
	void Init(bool a_enabled, double a_spikeThresholdMs);

	// Thread-safe accumulation into the current frame's counters (microseconds + call count).
	void Add(Bucket a_bucket, std::uint64_t a_us, std::uint32_t a_count = 1) noexcept;

	// Records the slowest named operation (e.g., NIF path) seen this frame (main thread only).
	void NoteSlowest(std::string_view a_tag, std::string_view a_name, double a_ms);

	// Called once per frame at the end of FramePoint::thunk() on the main thread.
	void EndFrame(std::size_t a_loaderQueued);

	// Zero-overhead-when-disabled RAII scope timer.
	class Scope
	{
	public:
		explicit Scope(Bucket a_bucket, std::uint32_t a_count = 1) noexcept :
			bucket_(a_bucket), count_(a_count), active_(Enabled())
		{
			if (active_)
				start_ = Clock::now();
		}

		~Scope() noexcept
		{
			if (!active_)
				return;
			const auto us = static_cast<std::uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start_).count());
			Add(bucket_, us, count_);
		}

		void SetCount(std::uint32_t a_count) noexcept { count_ = a_count; }

		double ElapsedMs() const noexcept
		{
			if (!active_)
				return 0.0;
			return std::chrono::duration<double, std::milli>(Clock::now() - start_).count();
		}

	private:
		Bucket bucket_;
		std::uint32_t count_;
		bool active_;
		Clock::time_point start_{};
	};
}
