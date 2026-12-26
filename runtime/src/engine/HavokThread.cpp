#include "engine/HavokThread.h"

namespace lodlite::engine {

namespace {
	constexpr std::size_t kRouterOffset = 0x1C0;
	constexpr std::uint32_t kDefaultStackSize = 0x5000;
	constexpr std::uint32_t kInitAllFlags = 3;  // hkMemorySystem::FlagBits::kAll

	RE::hkMemorySystem* memorySystem()
	{
		using Fn = RE::hkMemorySystem*();
		static REL::Relocation<Fn*> fn{ REL::RelocationID(57558, 58064) };  // hkMemorySystem::getInstance
		return fn();
	}

	void* constructThreadMemoryRouter(void* a_storage, const RE::BSFixedString* a_name, std::uint32_t a_stackSize, bool a_deferInit, std::uint32_t a_flags)
	{
		using Fn = void*(void*, const RE::BSFixedString*, std::uint32_t, bool, std::uint32_t);
		static REL::Relocation<Fn*> fn{ REL::RelocationID(77459, 79336) };  // bhkThreadMemoryRouter::ctor
		return fn(a_storage, a_name, a_stackSize, a_deferInit, a_flags);
	}

	void destroyThreadMemoryRouter(void* a_storage)
	{
		using Fn = void(void*);
		static REL::Relocation<Fn*> fn{ REL::RelocationID(77460, 79337) };  // bhkThreadMemoryRouter::dtor
		fn(a_storage);
	}
}

HavokThreadScope::HavokThreadScope(const char* a_name)
{
	if (RE::hkMemoryRouter::GetInstancePtr()) {
		ok_ = true;
		return;
	}
	if (!memorySystem()) {
		logger::error("havok: no memory system yet, {} gets no router", a_name ? a_name : "");
		return;
	}
	const RE::BSFixedString name(a_name ? a_name : "");
	constructThreadMemoryRouter(storage_, &name, kDefaultStackSize, false, kInitAllFlags);
	initialized_ = true;
	auto* expected = reinterpret_cast<RE::hkMemoryRouter*>(storage_ + kRouterOffset);
	ok_ = RE::hkMemoryRouter::GetInstancePtr() == expected;
	if (!ok_)
		logger::error("havok: router for {} not in the TLS slot after bhkThreadMemoryRouter init", a_name ? a_name : "");
}

HavokThreadScope::~HavokThreadScope()
{
	if (!initialized_)
		return;
	destroyThreadMemoryRouter(storage_);
}

}
