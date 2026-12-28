#pragma once
// Form specs as Base Object Swapper and Seasons of Skyrim write them: "0xABC~Plugin.esp" (the
// plugin's local FormID; resolved to the runtime FormID through the load order, light plugins
// included) or an editor ID (base objects, locations, regions, worldspaces).
#include "esp/LoadOrder.h"
#include "util/Hash.h"
#include "util/Text.h"
#include "world/Model.h"

#include <cctype>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

namespace lodlite::lod {

namespace formspecs_detail {
	inline std::string trim(std::string_view s)
	{
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
			s.remove_prefix(1);
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
			s.remove_suffix(1);
		return std::string(s);
	}
}

struct FormSpecs {
	enum class FilterKind { None, World, Location, Region };

	std::unordered_map<std::string, size_t> pluginByName;
	std::unordered_map<std::string, uint32_t> baseByEdid;
	std::unordered_map<std::string, uint32_t> locByEdid;
	std::unordered_map<std::string, uint32_t> regnByEdid;
	std::unordered_map<std::string, uint32_t> worldByEdid;
	const world::WorldModel& model;
	const esp::LoadOrder& lo;

	FormSpecs(const world::WorldModel& m, const esp::LoadOrder& loadOrder) : model(m), lo(loadOrder)
	{
		for (size_t i = 0; i < lo.size(); ++i)
			pluginByName.emplace(lower(lo.entry(i).plugin.name()), i);
		for (const auto& [id, b] : m.bases)
			if (!b.editorId.empty())
				baseByEdid.emplace(lower(b.editorId), id);
		for (const auto& [id, l] : m.locations)
			if (!l.editorId.empty())
				locByEdid.emplace(lower(l.editorId), id);
		for (const auto& [id, edid] : m.regions)
			if (!edid.empty())
				regnByEdid.emplace(lower(edid), id);
		for (const auto& [id, w] : m.worlds)
			if (!w.editorId.empty())
				worldByEdid.emplace(lower(w.editorId), id);
	}

	uint32_t resolvePluginForm(std::string_view spec) const
	{
		const size_t tilde = spec.find('~');
		if (tilde == std::string_view::npos)
			return 0;
		std::string hex = formspecs_detail::trim(spec.substr(0, tilde));
		const std::string plug = lower(formspecs_detail::trim(spec.substr(tilde + 1)));
		if (hex.starts_with("0x") || hex.starts_with("0X"))
			hex.erase(0, 2);
		uint32_t local = 0;
		const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), local, 16);
		if (ec != std::errc{} || ptr != hex.data() + hex.size())
			return 0;
		const auto it = pluginByName.find(plug);
		if (it == pluginByName.end())
			return 0;
		const auto& e = lo.entry(it->second);
		if (e.plugin.isLight())
			return (0xFE000000u | (uint32_t(e.slot) << 12) | (local & 0xFFFu));
		return (uint32_t(e.slot) << 24) | (local & 0xFFFFFFu);
	}

	// The canonical FormKey of "0xID~Plugin", whether or not the plugin is loaded; 0: not such a spec.
	static uint64_t parseFormKey(std::string_view spec)
	{
		const size_t tilde = spec.find('~');
		if (tilde == std::string_view::npos)
			return 0;
		std::string hex = formspecs_detail::trim(spec.substr(0, tilde));
		const std::string plug = lower(formspecs_detail::trim(spec.substr(tilde + 1)));
		if (plug.empty())
			return 0;
		if (hex.starts_with("0x") || hex.starts_with("0X"))
			hex.erase(0, 2);
		uint32_t local = 0;
		const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), local, 16);
		if (ec != std::errc{} || ptr != hex.data() + hex.size())
			return 0;
		return Fnv{Fnv{}.str(plug).h}.add(local & 0xFFFFFFu).h;
	}

	uint32_t resolveBase(std::string_view spec) const
	{
		const std::string t = formspecs_detail::trim(spec);
		if (t.empty() || iequals(t, "NONE"))
			return 0;
		if (t.find('~') != std::string::npos)
			return resolvePluginForm(t);
		const auto it = baseByEdid.find(lower(t));
		return it != baseByEdid.end() ? it->second : 0;
	}

	uint32_t resolveRef(std::string_view spec) const
	{
		const std::string t = formspecs_detail::trim(spec);
		return t.find('~') != std::string::npos ? resolvePluginForm(t) : 0;
	}

	uint32_t resolveFilter(std::string_view spec, FilterKind& kindOut) const
	{
		kindOut = FilterKind::None;
		const std::string t = formspecs_detail::trim(spec);
		if (t.empty())
			return 0;
		if (t.find('~') != std::string::npos) {
			const uint32_t id = resolvePluginForm(t);
			if (!id)
				return 0;
			if (model.worlds.contains(id)) {
				kindOut = FilterKind::World;
				return id;
			}
			if (model.regions.contains(id)) {
				kindOut = FilterKind::Region;
				return id;
			}
			if (model.locations.contains(id)) {
				kindOut = FilterKind::Location;
				return id;
			}
			return 0;
		}
		const std::string l = lower(t);
		if (const auto wit = worldByEdid.find(l); wit != worldByEdid.end()) {
			kindOut = FilterKind::World;
			return wit->second;
		}
		if (const auto rit = regnByEdid.find(l); rit != regnByEdid.end()) {
			kindOut = FilterKind::Region;
			return rit->second;
		}
		if (const auto lit = locByEdid.find(l); lit != locByEdid.end()) {
			kindOut = FilterKind::Location;
			return lit->second;
		}
		return 0;
	}
};

}
