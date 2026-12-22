#include "esp/LoadOrder.h"
#include "util/Text.h"

#include <algorithm>
#include <format>

namespace lodlite::esp {

LoadOrder LoadOrder::build(const std::vector<std::pair<std::string, std::filesystem::path>>& files,
	std::vector<std::string>* problems, const std::function<bool(std::string_view)>& headerOnly)
{
	LoadOrder lo;
	uint16_t full = 0, light = 0;
	for (auto& [name, path] : files) {
		if (lo.byName_.contains(lower(name)))
			continue;
		auto p = Plugin::open(path, name, headerOnly && headerOnly(name));
		if (!p) {
			if (problems)
				problems->push_back(std::format("cannot read {}", name));
			continue;
		}
		Entry e{std::move(*p)};
		e.slot = e.plugin.isLight() ? light++ : full++;
		(e.plugin.isLight() ? lo.lightBySlot_ : lo.fullBySlot_).push_back(static_cast<int>(lo.entries_.size()));
		for (auto& m : e.plugin.masters()) {
			int idx = lo.find(m);
			if (idx < 0 && problems)
				problems->push_back(std::format("{}: master {} not loaded", name, m));
			e.masterEntries.push_back(idx);
		}
		lo.byName_.emplace(lower(name), static_cast<int>(lo.entries_.size()));
		lo.entries_.push_back(std::move(e));
	}
	if (problems && full > 0xFD)
		problems->push_back(std::format("{} full plugins, the game allows 253", full));
	lo.active_ = lo.entries_.size();
	return lo;
}

bool LoadOrder::addTerrainOnly(const std::string& name, const std::filesystem::path& path, size_t position, std::vector<std::string>* problems)
{
	auto fail = [&](std::string why) {
		if (problems)
			problems->push_back(std::format("terrain-only plugin {}: {}", name, why));
		return false;
	};
	if (find(name) >= 0)
		return fail("active, loaded as any plugin");
	for (auto& [e, pos] : terrainOnly_)
		if (lower(entries_[e].plugin.name()) == lower(name))
			return fail("added twice");
	auto p = Plugin::open(path, name, false);
	if (!p)
		return fail("cannot read it");
	Entry e{std::move(*p)};
	auto& slots = e.plugin.isLight() ? lightBySlot_ : fullBySlot_;
	if (slots.size() >= (e.plugin.isLight() ? 0xFFFu : 0xFEu))
		return fail("no plugin slot left");
	e.slot = static_cast<uint16_t>(slots.size());
	slots.push_back(static_cast<int>(entries_.size()));
	for (auto& m : e.plugin.masters()) {
		const int idx = find(m);
		if (idx < 0 && problems)
			problems->push_back(std::format("{}: master {} not loaded", name, m));
		e.masterEntries.push_back(idx);
	}
	terrainOnly_.emplace_back(entries_.size(), std::min(position, active_));
	entries_.push_back(std::move(e));
	return true;
}

std::vector<size_t> LoadOrder::landOrder() const
{
	std::vector<size_t> order;
	order.reserve(entries_.size());
	for (size_t i = 0; i <= active_; ++i) {
		for (auto& [e, pos] : terrainOnly_)
			if (pos == i)
				order.push_back(e);
		if (i < active_)
			order.push_back(i);
	}
	return order;
}

int LoadOrder::find(std::string_view name) const
{
	auto it = byName_.find(lower(name));
	return it == byName_.end() ? -1 : it->second;
}

int LoadOrder::ownerOf(uint32_t id) const
{
	if ((id >> 24) == 0xFE) {
		const uint32_t slot = (id >> 12) & 0xFFF;
		return slot < lightBySlot_.size() ? lightBySlot_[slot] : -1;
	}
	const uint32_t slot = id >> 24;
	return slot < fullBySlot_.size() ? fullBySlot_[slot] : -1;
}

uint32_t LoadOrder::globalize(size_t i, uint32_t local) const
{
	const Entry& e = entries_[i];
	const size_t top = local >> 24;
	const Entry* owner = &e;
	if (top < e.masterEntries.size()) {
		const int m = e.masterEntries[top];
		if (m < 0)
			return 0;
		owner = &entries_[m];
	}
	if (owner->plugin.isLight())
		return 0xFE000000u | (uint32_t(owner->slot) << 12) | (local & 0xFFF);
	return (uint32_t(owner->slot) << 24) | (local & 0xFFFFFF);
}

}
