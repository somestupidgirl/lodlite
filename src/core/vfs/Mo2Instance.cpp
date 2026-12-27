#include "vfs/Mo2Instance.h"
#include "util/Files.h"
#include "util/Parallel.h"
#include "util/Text.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <stdexcept>
#include <unordered_set>

namespace lodlite::vfs {

namespace fs = std::filesystem;

namespace {

	std::vector<std::string> readLines(const fs::path& p)
	{
		std::ifstream in(winLongPath(p), std::ios::binary);
		std::vector<std::string> lines;
		std::string line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			if (lines.empty() && line.starts_with("\xEF\xBB\xBF"))
				line.erase(0, 3);
			lines.push_back(line);
		}
		return lines;
	}

	// ModOrganizer.ini value: strips surrounding whitespace, @ByteArray(...) and doubled backslashes.
	std::string iniValue(std::string v)
	{
		while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(0, 1);
		while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
		if (v.starts_with("@ByteArray(") && v.ends_with(")"))
			v = v.substr(11, v.size() - 12);
		std::string out;
		for (size_t i = 0; i < v.size(); ++i) {
			out += v[i];
			if (v[i] == '\\' && i + 1 < v.size() && v[i + 1] == '\\')
				++i;
		}
		return out;
	}

	std::string trimKey(std::string s)
	{
		while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(0, 1);
		while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
		return s;
	}

	// Plugins the game loads without a plugins.txt entry.
	constexpr const char* kImplicit[] = {"Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm"};
	// Terrain LOD generation plugins (Sheson), preferred first: Extend has the plain one's cells and more.
	constexpr const char* kTerrainOnly[] = {"SSE-Terrain-Tamriel-Extend.esm", "SSE-Terrain-Tamriel.esm"};

	// Lower-case names of the plugins plugins.txt marks active ('*').
	std::unordered_set<std::string> activePluginNames(const fs::path& pluginsTxt)
	{
		std::unordered_set<std::string> enabled;
		for (auto& line : readLines(pluginsTxt))
			if (line.starts_with('*'))
				enabled.insert(lower(std::string_view(line).substr(1)));
		return enabled;
	}

	// Implicit masters for total conversions (loaded without a plugins.txt entry only when present on disk).
	constexpr const char* kOptionalImplicit[] = {"Enderal - Forgotten Stories.esm"};

	// Appends sResourceArchiveList then sResourceArchiveList2 from [Archive] in one INI file.
	void appendIniArchives(const fs::path& iniFile, std::vector<std::string>& out)
	{
		std::vector<std::string> list1, list2;
		bool inArchive = false;
		auto splitInto = [](const std::string& list, std::vector<std::string>& dst) {
			size_t start = 0;
			while (start <= list.size()) {
				size_t end = list.find(',', start);
				if (end == std::string::npos)
					end = list.size();
				std::string item = trimKey(list.substr(start, end - start));
				if (!item.empty())
					dst.push_back(std::move(item));
				start = end + 1;
			}
		};
		for (auto& raw : readLines(iniFile)) {
			const std::string line = trimKey(raw);
			if (line.empty() || line[0] == ';' || line[0] == '#')
				continue;
			if (line[0] == '[') {
				const size_t close = line.find(']');
				inArchive = close != std::string::npos && iequals(trimKey(line.substr(1, close - 1)), "Archive");
				continue;
			}
			if (!inArchive)
				continue;
			const auto eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string k = trimKey(line.substr(0, eq));
			if (iequals(k, "sResourceArchiveList"))
				splitInto(line.substr(eq + 1), list1);
			else if (iequals(k, "sResourceArchiveList2"))
				splitInto(line.substr(eq + 1), list2);
		}
		out.insert(out.end(), std::make_move_iterator(list1.begin()), std::make_move_iterator(list1.end()));
		out.insert(out.end(), std::make_move_iterator(list2.begin()), std::make_move_iterator(list2.end()));
	}

	fs::path siblingCustomIni(const fs::path& baseIni)
	{
		if (baseIni.empty())
			return {};
		const std::string stem = pathU8(baseIni.stem());
		if (stem.empty())
			return {};
		return baseIni.parent_path() / u8path(stem + "Custom.ini");
	}

}

Mo2Instance Mo2Instance::open(const fs::path& instanceDir, std::string profile, const std::function<bool(const fs::path&)>& skipMod, const Mo2Overrides& overrides)
{
	Mo2Instance m;
	fs::path modsDir = instanceDir / "mods", overwriteDir = instanceDir / "overwrite", profilesDir = instanceDir / "profiles";
	const std::string base = pathU8(instanceDir);
	auto expand = [&](std::string v) {
		if (auto p = v.find("%BASE_DIR%"); p != std::string::npos)
			v.replace(p, 10, base);
		return u8path(v);
	};
	std::error_code iniEc;
	const fs::path mo2Ini = instanceDir / "ModOrganizer.ini";
	const bool hasMo2Ini = !instanceDir.empty() && fs::is_regular_file(mo2Ini, iniEc);
	if (hasMo2Ini) {
		for (auto& line : readLines(mo2Ini)) {
			auto eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string key = trimKey(line.substr(0, eq)), value = iniValue(line.substr(eq + 1));
			if (key == "gamePath")
				m.gameDir_ = u8path(value);
			else if (key == "selected_profile" && profile.empty())
				profile = value;
			else if (key == "mod_directory")
				modsDir = expand(value);
			else if (key == "overwrite_directory")
				overwriteDir = expand(value);
			else if (key == "profiles_directory")
				profilesDir = expand(value);
			else if (key.ends_with("\\binary") && !value.empty())
				m.executables_.push_back(u8path(value));
		}
	}
	if (!overrides.gameDir.empty())
		m.gameDir_ = overrides.gameDir;
	if (!overrides.modsDir.empty())
		modsDir = overrides.modsDir;
	if (!overrides.overwriteDir.empty())
		overwriteDir = overrides.overwriteDir;
	if (m.gameDir_.empty() && overrides.dataDir.empty()) {
		if (!hasMo2Ini)
			throw std::runtime_error(std::format("ModOrganizer.ini not found in {} (and --game not provided)", pathU8(instanceDir)));
		throw std::runtime_error("no gamePath in ModOrganizer.ini (and --game not provided)");
	}
	if (m.gameDir_.empty())
		m.gameDir_ = overrides.dataDir.parent_path();
	m.dataDir_ = !overrides.dataDir.empty() ? overrides.dataDir : m.gameDir_ / "Data";
	if (!overrides.profileDir.empty()) {
		m.profileDir_ = overrides.profileDir;
		if (profile.empty())
			profile = fromU8(m.profileDir_.filename().u8string());
	} else {
		m.profileDir_ = profilesDir / u8path(profile);
	}
	m.profile_ = profile;
	if (m.profileDir_.empty() || !fs::is_directory(m.profileDir_))
		throw std::runtime_error(std::format("MO2 profile '{}' not found in {}", profile, pathU8(m.profileDir_.parent_path())));
	m.skyrimIni_ = !overrides.skyrimIni.empty() ? overrides.skyrimIni : m.profileDir_ / "Skyrim.ini";
	{
		std::error_code ec;
		if (!fs::is_regular_file(winLongPath(m.skyrimIni_), ec)) {
			const fs::path enderalIni = m.skyrimIni_.parent_path() / "Enderal.ini";
			if (fs::is_regular_file(winLongPath(enderalIni), ec))
				m.skyrimIni_ = enderalIni;
		}
	}

	const auto skip = [&](const fs::path& dir) { return skipMod && skipMod(dir); };
	if (!skip(overwriteDir))
		m.searchOrder_.push_back(overwriteDir);
	for (auto& line : readLines(m.profileDir_ / "modlist.txt"))  // listed highest priority first
		if (line.starts_with('+')) {
			fs::path dir = modsDir / u8path(std::string_view(line).substr(1));
			if (skip(dir))
				continue;
			m.searchOrder_.push_back(std::move(dir));
		}
	m.searchOrder_.push_back(m.dataDir_);

	std::vector<std::vector<std::string>> names(m.searchOrder_.size());
	parallelFor(names.size(), 0, [&](size_t i) {
		std::error_code ec;
		for (fs::directory_iterator it(m.searchOrder_[i], fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
			std::error_code e2;
			if (it->is_regular_file(e2)) {
				names[i].push_back(lower(fromU8(it->path().filename().u8string())));
			}
		}
	});
	for (size_t i = 0; i < names.size(); ++i)
		for (auto& n : names[i])
			m.rootFiles_.try_emplace(std::move(n), i);
	return m;
}

std::vector<std::string> Mo2Instance::iniArchives(const std::vector<std::string>& pluginsInOrder) const
{
	std::vector<std::string> out;
	appendIniArchives(skyrimIni_, out);
	if (const fs::path custom = siblingCustomIni(skyrimIni_); !custom.empty())
		appendIniArchives(custom, out);
	// Per-plugin INIs (<PluginStem>.ini, e.g. Enderal - Forgotten Stories.ini): loaded by the
	// engine alongside their plugin and used to mount custom-named BSAs.
	std::unordered_set<std::string> seenInis;
	for (const auto& plugin : pluginsInOrder) {
		const std::string stem = pathU8(u8path(plugin).stem());
		if (stem.empty() || !seenInis.insert(lower(stem)).second)
			continue;
		if (auto ini = resolve(u8path(stem + ".ini")))
			appendIniArchives(*ini, out);
	}
	return out;
}

std::string Mo2Instance::iniSetting(std::string_view section, std::string_view key) const
{
	auto readFrom = [&](const fs::path& file) -> std::string {
		bool inSection = false;
		for (auto& raw : readLines(file)) {
			const std::string line = trimKey(raw);
			if (line.empty() || line[0] == ';' || line[0] == '#')
				continue;
			if (line.starts_with('[')) {
				const size_t close = line.find(']');
				inSection = close != std::string::npos && iequals(trimKey(line.substr(1, close - 1)), section);
				continue;
			}
			const auto eq = line.find('=');
			if (inSection && eq != std::string::npos && iequals(trimKey(line.substr(0, eq)), key))
				return trimKey(line.substr(eq + 1));
		}
		return {};
	};
	if (const fs::path custom = siblingCustomIni(skyrimIni_); !custom.empty())
		if (std::string v = readFrom(custom); !v.empty())
			return v;
	return readFrom(skyrimIni_);
}

std::optional<fs::path> Mo2Instance::resolve(const fs::path& relative) const
{
	if (!relative.has_parent_path()) {
		auto it = rootFiles_.find(lower(fromU8(relative.u8string())));
		return it == rootFiles_.end() ? std::nullopt : std::optional(searchOrder_[it->second] / relative);
	}
	std::error_code ec;
	for (auto& dir : searchOrder_) {
		fs::path p = dir / relative;
		if (fs::is_regular_file(p, ec))
			return p;
	}
	return std::nullopt;
}

std::span<const char* const> Mo2Instance::implicitPlugins()
{
	return kImplicit;
}

std::optional<std::pair<std::string, fs::path>> Mo2Instance::terrainOnlyPlugin() const
{
	const auto enabled = activePluginNames(profileDir_ / "plugins.txt");
	for (auto name : kTerrainOnly)
		if (enabled.contains(lower(name)))
			return std::nullopt;
	for (auto name : kTerrainOnly)
		if (auto p = resolve(u8path(name)))
			return std::pair{std::string(name), *p};
	return std::nullopt;
}

std::vector<std::pair<std::string, fs::path>> Mo2Instance::plugins(std::vector<std::string>* problems) const
{
	const auto enabled = activePluginNames(profileDir_ / "plugins.txt");

	std::vector<std::string> order;
	std::unordered_set<std::string> seen;
	auto add = [&](const std::string& name) {
		if (seen.insert(lower(name)).second)
			order.push_back(name);
	};
	for (auto name : kImplicit)
		add(name);
	for (auto name : kOptionalImplicit)
		if (resolve(u8path(name)))
			add(name);
	for (auto& line : readLines(gameDir_ / "Skyrim.ccc"))  // Creation Club plugins present on disk
		if (!line.empty() && resolve(u8path(line)))
			add(line);
	for (auto& line : readLines(profileDir_ / "loadorder.txt"))
		if (!line.empty() && !line.starts_with('#') && enabled.contains(lower(line)))
			add(line);

	std::vector<std::pair<std::string, fs::path>> out;
	for (auto& name : order) {
		if (auto p = resolve(u8path(name)))
			out.emplace_back(name, *p);
		else if (problems)
			problems->push_back(std::format("plugin {} not found", name));
	}
	return out;
}

}
