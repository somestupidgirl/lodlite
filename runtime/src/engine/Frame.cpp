#include "engine/Frame.h"

#include "engine/CallHook.h"
#include "lod/CloneLoader.h"
#include "util/Profile.h"

#include <mutex>
#include <vector>

namespace lodlite::engine {

namespace {

	std::vector<std::function<void()>> s_callbacks;  // main thread only (added at load)
	std::mutex s_tasksMutex;
	std::vector<std::function<void()>> s_tasks;

	// Main::Update (SE 35565, AE 36564) -> post-render call (SE 21400, AE 21873).
	struct FramePoint
	{
		static void thunk()
		{
			func();
			std::vector<std::function<void()>> tasks;
			{
				std::lock_guard lock(s_tasksMutex);
				tasks.swap(s_tasks);
			}
			for (auto& t : tasks)
				t();
			for (auto& c : s_callbacks)
				c();
			if (lodlite::prof::Enabled())
				lodlite::prof::EndFrame(lodlite::lod::CloneLoaderQueued());
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

}

bool InstallFrameHook()
{
	const auto ver = REL::Module::get().version();
	std::ptrdiff_t hint = 0xC26;
	if (REL::Module::IsSE())
		hint = 0x743;
	else if (ver < SKSE::RUNTIME_SSE_1_6_1130)
		hint = 0xC21;
	else if (ver >= SKSE::RUNTIME_SSE_1_7_99)
		hint = 0xC38;
	return HookCall<FramePoint>(REL::RelocationID(35565, 36564), REL::RelocationID(21400, 21873), 0xF00, 0, hint, "frame hook");
}

void AddFrameCallback(std::function<void()> a_callback)
{
	s_callbacks.push_back(std::move(a_callback));
}

void QueueMainThreadTask(std::function<void()> a_task)
{
	std::lock_guard lock(s_tasksMutex);
	s_tasks.push_back(std::move(a_task));
}

}
