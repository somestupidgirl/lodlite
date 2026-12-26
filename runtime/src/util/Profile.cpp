#include "util/Profile.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace lodlite::prof
{
	namespace
	{
		constexpr std::size_t kBucketCount = static_cast<std::size_t>(Bucket::kCount);
		constexpr auto kSummaryEvery = std::chrono::seconds(15);
		constexpr double kLodliteSpikeMs = 4.0;
		constexpr double kMaxValidFrameMs = 500.0;  // larger gaps are loading screens / alt-tab / pause resume
		constexpr int kMaxSpikesPerSec = 5;

		struct FrameCounters
		{
			std::array<std::atomic<std::uint64_t>, kBucketCount> us{};
			std::array<std::atomic<std::uint32_t>, kBucketCount> cnt{};
		};

		FrameCounters g_cur;
		double g_spikeThresholdMs = 25.0;

		struct Slowest
		{
			double ms = 0.0;
			std::string tag;
			std::string name;
		};

		struct State
		{
			bool hasLastFrame = false;
			Clock::time_point lastFrame{};
			Clock::time_point windowStart{};
			Clock::time_point spikeSecStart{};
			int spikesThisSec = 0;
			int skipFrames = 0;
			bool hasCell = false;
			std::int32_t lastCx = 0, lastCy = 0;
			Slowest slowest{};

			std::vector<double> frameSamples;
			std::vector<double> lodliteSamples;
			std::array<double, kBucketCount> maxBucketMs{};
			std::uint32_t spikeCount = 0;
			std::uint32_t borderSpikeCount = 0;
			std::uint32_t droppedSpikes = 0;
		};

		State g_state;

		std::array<std::uint64_t, kBucketCount> drainUs()
		{
			std::array<std::uint64_t, kBucketCount> out{};
			for (std::size_t i = 0; i < kBucketCount; ++i)
				out[i] = g_cur.us[i].exchange(0, std::memory_order_relaxed);
			return out;
		}

		std::array<std::uint32_t, kBucketCount> drainCnt()
		{
			std::array<std::uint32_t, kBucketCount> out{};
			for (std::size_t i = 0; i < kBucketCount; ++i)
				out[i] = g_cur.cnt[i].exchange(0, std::memory_order_relaxed);
			return out;
		}

		double percentile(std::vector<double>& v, double p)
		{
			if (v.empty())
				return 0.0;
			const std::size_t idx = std::min(v.size() - 1, static_cast<std::size_t>(std::floor(p * static_cast<double>(v.size() - 1))));
			std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(idx), v.end());
			return v[idx];
		}

		bool isActiveExteriorGameplay(std::int32_t& a_cx, std::int32_t& a_cy)
		{
			auto* ui = RE::UI::GetSingleton();
			if (!ui || ui->GameIsPaused() ||
				ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) ||
				ui->IsMenuOpen(RE::MainMenu::MENU_NAME) ||
				ui->IsMenuOpen(RE::FaderMenu::MENU_NAME))
				return false;
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player || !player->GetWorldspace())
				return false;
			const auto pos = player->GetPosition();
			a_cx = static_cast<std::int32_t>(std::floor(pos.x / 4096.0f));
			a_cy = static_cast<std::int32_t>(std::floor(pos.y / 4096.0f));
			return true;
		}

		double msOf(const std::array<std::uint64_t, kBucketCount>& us, Bucket b)
		{
			return static_cast<double>(us[static_cast<std::size_t>(b)]) / 1000.0;
		}

		std::uint32_t cntOf(const std::array<std::uint32_t, kBucketCount>& cnt, Bucket b)
		{
			return cnt[static_cast<std::size_t>(b)];
		}

		void flushSummary(Clock::time_point a_now)
		{
			if (g_state.frameSamples.empty()) {
				g_state.windowStart = a_now;
				return;
			}
			const double secs = std::max(0.001, std::chrono::duration<double>(a_now - g_state.windowStart).count());
			const std::size_t n = g_state.frameSamples.size();
			const double fps = static_cast<double>(n) / secs;

			const double fMax = *std::ranges::max_element(g_state.frameSamples);
			const double fP50 = percentile(g_state.frameSamples, 0.50);
			const double fP95 = percentile(g_state.frameSamples, 0.95);
			const double fP99 = percentile(g_state.frameSamples, 0.99);

			const double lMax = *std::ranges::max_element(g_state.lodliteSamples);
			const double lP50 = percentile(g_state.lodliteSamples, 0.50);
			const double lP95 = percentile(g_state.lodliteSamples, 0.95);
			const double lP99 = percentile(g_state.lodliteSamples, 0.99);

			logger::info("prof: {:.0f}s ({} frames, {:.1f} fps): frame p50={:.1f} p95={:.1f} p99={:.1f} max={:.1f}ms | lodlite p50={:.2f} p95={:.2f} p99={:.2f} max={:.2f}ms | spikes={} (border={}{})",
				secs, n, fps, fP50, fP95, fP99, fMax, lP50, lP95, lP99, lMax,
				g_state.spikeCount, g_state.borderSpikeCount,
				g_state.droppedSpikes ? std::format(", {} throttled", g_state.droppedSpikes) : "");

			auto m = [&](Bucket b) { return g_state.maxBucketMs[static_cast<std::size_t>(b)]; };
			logger::info("prof: max(ms) standin={:.2f} detach={:.2f}(w={:.2f}) deliver={:.2f}(swap={:.2f} att={:.2f} anim={:.2f} w={:.2f}) ringTick={:.2f} ringIn={:.2f} ringOut={:.2f} dynAnim={:.2f} dynEval={:.2f} refresh={:.2f} occ={:.2f}",
				m(Bucket::kStandIn), m(Bucket::kDetach), m(Bucket::kWaterUnreg),
				m(Bucket::kDeliver), m(Bucket::kSwap), m(Bucket::kAttach), m(Bucket::kAnimStart), m(Bucket::kWaterReg),
				m(Bucket::kRingTick), m(Bucket::kRingEnter), m(Bucket::kRingLeave),
				m(Bucket::kDynAnim), m(Bucket::kDynEval), m(Bucket::kRefresh), m(Bucket::kOcclusion));

			g_state.frameSamples.clear();
			g_state.lodliteSamples.clear();
			g_state.maxBucketMs.fill(0.0);
			g_state.spikeCount = 0;
			g_state.borderSpikeCount = 0;
			g_state.droppedSpikes = 0;
			g_state.windowStart = a_now;
		}
	}

	void Init(bool a_enabled, double a_spikeThresholdMs)
	{
		g_spikeThresholdMs = std::clamp(a_spikeThresholdMs, 8.0, 250.0);
		detail::g_enabled.store(a_enabled, std::memory_order_release);
		if (a_enabled)
			logger::info("prof: stutter profiler enabled (spike >= {:.1f} ms or lodlite >= {:.1f} ms, summary every 15s)", g_spikeThresholdMs, kLodliteSpikeMs);
	}

	void Add(Bucket a_bucket, std::uint64_t a_us, std::uint32_t a_count) noexcept
	{
		const auto idx = static_cast<std::size_t>(a_bucket);
		g_cur.us[idx].fetch_add(a_us, std::memory_order_relaxed);
		if (a_count)
			g_cur.cnt[idx].fetch_add(a_count, std::memory_order_relaxed);
	}

	void NoteSlowest(std::string_view a_tag, std::string_view a_name, double a_ms)
	{
		if (a_ms > g_state.slowest.ms) {
			g_state.slowest.ms = a_ms;
			g_state.slowest.tag.assign(a_tag);
			g_state.slowest.name.assign(a_name);
		}
	}

	void EndFrame(std::size_t a_loaderQueued)
	{
		if (!Enabled())
			return;

		const auto now = Clock::now();
		const auto us = drainUs();
		const auto cnt = drainCnt();
		Slowest slowest = std::move(g_state.slowest);
		g_state.slowest = {};

		std::int32_t cx = 0, cy = 0;
		if (!isActiveExteriorGameplay(cx, cy)) {
			g_state.hasLastFrame = false;
			g_state.hasCell = false;
			g_state.skipFrames = 3;
			return;
		}

		if (!g_state.hasLastFrame) {
			g_state.hasLastFrame = true;
			g_state.lastFrame = now;
			g_state.windowStart = now;
			g_state.spikeSecStart = now;
			g_state.hasCell = true;
			g_state.lastCx = cx;
			g_state.lastCy = cy;
			return;
		}

		const double frameMs = std::chrono::duration<double, std::milli>(now - g_state.lastFrame).count();
		g_state.lastFrame = now;

		const bool border = g_state.hasCell && (cx != g_state.lastCx || cy != g_state.lastCy);
		g_state.hasCell = true;
		g_state.lastCx = cx;
		g_state.lastCy = cy;

		if (g_state.skipFrames > 0) {
			--g_state.skipFrames;
			return;
		}
		if (frameMs <= 0.0 || frameMs > kMaxValidFrameMs)
			return;

		// Top-level lodlite buckets (kSwap/kAttach/kAnimStart/kWaterReg are sub-timers inside kDeliver;
		// kWaterUnreg is a sub-timer inside kDetach).
		const double lodliteMs =
			msOf(us, Bucket::kStandIn) +
			msOf(us, Bucket::kDetach) +
			msOf(us, Bucket::kDeliver) +
			msOf(us, Bucket::kRingTick) +
			msOf(us, Bucket::kRingEnter) +
			msOf(us, Bucket::kRingLeave) +
			msOf(us, Bucket::kDynAnim) +
			msOf(us, Bucket::kDynEval) +
			msOf(us, Bucket::kRefresh) +
			msOf(us, Bucket::kOcclusion);
		const double gameMs = std::max(0.0, frameMs - lodliteMs);

		g_state.frameSamples.push_back(frameMs);
		g_state.lodliteSamples.push_back(lodliteMs);
		for (std::size_t i = 0; i < kBucketCount; ++i)
			g_state.maxBucketMs[i] = std::max(g_state.maxBucketMs[i], static_cast<double>(us[i]) / 1000.0);

		const bool isSpike = frameMs >= g_spikeThresholdMs || lodliteMs >= kLodliteSpikeMs;
		if (isSpike) {
			++g_state.spikeCount;
			if (border)
				++g_state.borderSpikeCount;
			if (now - g_state.spikeSecStart >= std::chrono::seconds(1)) {
				g_state.spikeSecStart = now;
				g_state.spikesThisSec = 0;
			}
			if (g_state.spikesThisSec < kMaxSpikesPerSec) {
				++g_state.spikesThisSec;
				std::string parts;
				auto addPart = [&](const char* label, Bucket b) {
					const double ms = msOf(us, b);
					const std::uint32_t c = cntOf(cnt, b);
					if (ms >= 0.05 || c > 0) {
						if (!parts.empty())
							parts += ' ';
						if (c > 0)
							parts += std::format("{}={:.2f}({})", label, ms, c);
						else
							parts += std::format("{}={:.2f}", label, ms);
					}
				};
				addPart("standin", Bucket::kStandIn);
				if (msOf(us, Bucket::kDetach) >= 0.05 || cntOf(cnt, Bucket::kDetach) > 0) {
					if (!parts.empty())
						parts += ' ';
					parts += std::format("detach={:.2f}({}", msOf(us, Bucket::kDetach), cntOf(cnt, Bucket::kDetach));
					if (msOf(us, Bucket::kWaterUnreg) >= 0.05)
						parts += std::format(" w={:.2f}", msOf(us, Bucket::kWaterUnreg));
					parts += ')';
				}
				if (msOf(us, Bucket::kDeliver) >= 0.05 || cntOf(cnt, Bucket::kDeliver) > 0) {
					if (!parts.empty())
						parts += ' ';
					parts += std::format("deliver={:.2f}({}", msOf(us, Bucket::kDeliver), cntOf(cnt, Bucket::kDeliver));
					if (msOf(us, Bucket::kSwap) >= 0.05)
						parts += std::format(" swap={:.2f}({})", msOf(us, Bucket::kSwap), cntOf(cnt, Bucket::kSwap));
					if (msOf(us, Bucket::kAttach) >= 0.05)
						parts += std::format(" att={:.2f}", msOf(us, Bucket::kAttach));
					if (msOf(us, Bucket::kAnimStart) >= 0.05)
						parts += std::format(" anim={:.2f}", msOf(us, Bucket::kAnimStart));
					if (msOf(us, Bucket::kWaterReg) >= 0.05)
						parts += std::format(" w={:.2f}", msOf(us, Bucket::kWaterReg));
					parts += ')';
				}
				addPart("ringTick", Bucket::kRingTick);
				addPart("ringIn", Bucket::kRingEnter);
				addPart("ringOut", Bucket::kRingLeave);
				addPart("dynAnim", Bucket::kDynAnim);
				addPart("dynEval", Bucket::kDynEval);
				addPart("refresh", Bucket::kRefresh);
				addPart("occ", Bucket::kOcclusion);

				std::string slowStr;
				if (slowest.ms >= 0.5 && !slowest.name.empty())
					slowStr = std::format(" | slowest {}:{} ({:.2f}ms)", slowest.tag, slowest.name, slowest.ms);

				logger::info("prof: SPIKE frame={:.1f}ms (lodlite={:.2f}ms, game={:.1f}ms) cell={},{} {}q={} | {}{}",
					frameMs, lodliteMs, gameMs, cx, cy, border ? "BORDER " : "", a_loaderQueued,
					parts.empty() ? "idle" : parts, slowStr);
			} else {
				++g_state.droppedSpikes;
			}
		}

		if (now - g_state.windowStart >= kSummaryEvery)
			flushSummary(now);
	}
}
