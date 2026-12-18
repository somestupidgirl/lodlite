#pragma once
// Replaces a 5-byte call in game code with T::thunk; T::func keeps the call's original target.

#include <cstring>

namespace lodlite::engine {

// a_target: the function the call reaches in the game (engine/Runtime.h). Another plugin may have
// hooked the same call first: it then reaches that plugin's code, which T::func calls in turn (logged).
// A call that reaches other game code is a different call (another game build): not hooked.
template <class T>
bool HookCall(REL::ID a_id, std::ptrdiff_t a_offset, REL::ID a_target, std::string_view a_what)
{
	const REL::Relocation<std::uintptr_t> site{ a_id, a_offset };
	const auto* code = reinterpret_cast<const std::uint8_t*>(site.address());
	if (code[0] != 0xE8) {
		logger::error("{}: unexpected code at ID {}+0x{:X}, not installed", a_what, a_id.id(), a_offset);
		return false;
	}
	std::int32_t rel = 0;
	std::memcpy(&rel, code + 1, sizeof(rel));
	const std::uintptr_t reached = site.address() + 5 + static_cast<std::intptr_t>(rel);
	const auto text = REL::Module::get().segment(REL::Segment::textx);
	if (reached != a_target.address() && reached >= text.address() && reached < text.address() + text.size()) {
		logger::error("{}: the call at ID {}+0x{:X} reaches game code at +0x{:X}, not ID {}: not installed", a_what, a_id.id(), a_offset,
			reached - REL::Module::get().base(), a_target.id());
		return false;
	}
	T::func = SKSE::GetTrampoline().write_call<5>(site.address(), T::thunk);
	if (T::func.address() != a_target.address())
		logger::warn("{}: the call at ID {}+0x{:X} reached 0x{:X}, not ID {} (another plugin hooks it too): chained", a_what, a_id.id(), a_offset,
			T::func.address(), a_target.id());
	return true;
}

}
