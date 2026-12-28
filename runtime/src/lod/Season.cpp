#include "lod/Season.h"

#include "util/GamePath.h"

#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <unordered_map>

namespace lodlite::lod
{
	namespace
	{
		constexpr std::array<std::string_view, 4> kSuffixes{ "WIN", "SPR", "SUM", "AUT" };  // Season Type 1-4
		// Month keys in calendar order (RE::Calendar::GetMonth: 0 = Morning Star) and the plugin's defaults.
		constexpr std::array<std::pair<std::string_view, int>, 12> kMonths{ { { "Morning Star", 1 }, { "Sun's Dawn", 1 }, { "First Seed", 2 },
			{ "Rain's Hand", 2 }, { "Second Seed", 2 }, { "Mid Year", 3 }, { "Sun's Height", 3 }, { "Last Seed", 3 }, { "Hearthfire", 4 },
			{ "Frost Fall", 4 }, { "Sun's Dusk", 4 }, { "Evening Star", 1 } } };

		std::string lower(std::string_view s)
		{
			std::string r(s);
			for (auto& c : r)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return r;
		}

		std::string_view trim(std::string_view s)
		{
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
				s.remove_prefix(1);
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
				s.remove_suffix(1);
			return s;
		}

		struct Config
		{
			bool installed = false;
			int type = 5;
			std::array<int, 12> months{};
		};

		Config load()
		{
			Config c;
			for (std::size_t i = 0; i < kMonths.size(); ++i)
				c.months[i] = kMonths[i].second;
			std::error_code ec;
			c.installed = std::filesystem::exists(lodlite::util::GamePath("Data\\SKSE\\Plugins\\po3_SeasonsOfSkyrim.dll"), ec);
			if (!c.installed) {
				logger::info("season: Seasons of Skyrim not installed: default lists");
				return c;
			}
			// [Settings] keys, case-blind; a value that is not a whole number keeps the default.
			std::unordered_map<std::string, int> settings;
			std::ifstream in(lodlite::util::GamePath("Data\\SKSE\\Plugins\\po3_SeasonsOfSkyrim.ini"));
			std::string section;
			for (std::string line; std::getline(in, line);) {
				if (line.starts_with("\xEF\xBB\xBF"))  // UTF-8 byte order mark (the plugin's own ini has one)
					line.erase(0, 3);
				if (const auto semi = line.find_first_of(";#"); semi != std::string::npos)
					line.resize(semi);
				const std::string_view t = trim(line);
				if (t.empty())
					continue;
				if (t.front() == '[' && t.back() == ']') {
					section = lower(trim(t.substr(1, t.size() - 2)));
					continue;
				}
				const auto eq = t.find('=');
				if (eq == std::string_view::npos || section != "settings")
					continue;
				const std::string_view v = trim(t.substr(eq + 1));
				int n = 0;
				if (const auto [end, err] = std::from_chars(v.data(), v.data() + v.size(), n); err == std::errc{} && end == v.data() + v.size())
					settings[lower(trim(t.substr(0, eq)))] = n;
			}
			if (const auto it = settings.find("season type"); it != settings.end())
				c.type = it->second;
			for (std::size_t i = 0; i < kMonths.size(); ++i)
				if (const auto it = settings.find(lower(kMonths[i].first)); it != settings.end())
					c.months[i] = it->second;
			logger::info("season: Seasons of Skyrim installed, Season Type {}", c.type);
			return c;
		}

		const Config& config()
		{
			static const Config c = load();
			return c;
		}

		std::string_view suffixOf(int a_season)
		{
			return a_season >= 1 && a_season <= 4 ? kSuffixes[static_cast<std::size_t>(a_season - 1)] : std::string_view{};
		}

		// Seasons of Skyrim's own answer (its exported GetCurrentSeason: 0 none, 1-4 as Season Type), which
		// follows season overrides too. Null: not loaded, or a version without the export.
		using GetCurrentSeason_t = std::uint32_t (*)();
		GetCurrentSeason_t pluginSeason()
		{
			static const GetCurrentSeason_t fn = [] {
				const auto module = REX::W32::GetModuleHandleW(L"po3_SeasonsOfSkyrim.dll");
				const auto f = module ? reinterpret_cast<GetCurrentSeason_t>(REX::W32::GetProcAddress(module, "GetCurrentSeason")) : nullptr;
				if (f)
					logger::info("season: asking Seasons of Skyrim (GetCurrentSeason)");
				else if (module)
					logger::info("season: this Seasons of Skyrim does not export GetCurrentSeason: worked out from its settings, overrides not seen");
				return f;
			}();
			return fn;
		}

		std::mutex mutex;
		std::unordered_map<std::string, bool> listThere;  // under mutex: lower-case "<name>.<ext>" -> file exists
		std::string lastLogged = "?";                     // under mutex
	}

	std::string_view CurrentSeason()
	{
		if (const auto fn = pluginSeason())
			return suffixOf(static_cast<int>(fn()));
		const Config& c = config();
		if (!c.installed || c.type == 0)
			return {};
		if (c.type >= 1 && c.type <= 4)
			return suffixOf(c.type);
		const auto* calendar = RE::Calendar::GetSingleton();
		if (!calendar)
			return {};
		const std::uint32_t month = calendar->GetMonth();
		return month < c.months.size() ? suffixOf(c.months[month]) : std::string_view{};
	}

	std::string SeasonalListName(std::string_view a_world, std::string_view a_ext)
	{
		const std::string_view season = CurrentSeason();
		std::lock_guard lock(mutex);
		if (season != lastLogged) {
			lastLogged = std::string(season);
			logger::info("season: {}", season.empty() ? std::string_view("none (default lists)") : season);
		}
		if (season.empty())
			return std::string(a_world);
		std::string name = std::format("{}.{}", a_world, season);
		const std::string key = lower(std::format("{}.{}", name, a_ext));
		auto it = listThere.find(key);
		if (it == listThere.end()) {
			std::error_code ec;
			it = listThere.emplace(key, std::filesystem::exists(lodlite::util::GamePath(std::format("Data\\lodlite\\{}.{}", name, a_ext)), ec)).first;
			if (!it->second)
				logger::info("season: no {} list for {} in {}: the default one", a_ext, a_world, season);
		}
		return it->second ? name : std::string(a_world);
	}
}
