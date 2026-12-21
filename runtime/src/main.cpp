// lodlite (SKSE plugin)
//
// The in-game half of lodlite: the engine fixes object LOD needs, the mid ring (full models of
// landmark refs past the loaded cells) and the stand-ins (child-world LOD in loaded cells). The runtime LOD build (buildWorldLod in game) will live here too.

#include "engine/Frame.h"
#include "engine/LargeRefLod.h"
#include "lod/DynamicLod.h"
#include "lod/MidRing.h"
#include "lod/Occlusion.h"
#include "lod/StandIns.h"

#include <cctype>
#include <fstream>
#include <string>
#include <string_view>

namespace
{
	bool readIniBool(std::string_view a_section, std::string_view a_key, bool a_default)
	{
		std::ifstream in("Data\\SKSE\\Plugins\\lodlite.ini");
		if (!in)
			return a_default;
		auto trim = [](std::string_view s) {
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
				s.remove_prefix(1);
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
				s.remove_suffix(1);
			return s;
		};
		auto lower = [](std::string_view s) {
			std::string r(s);
			for (char& c : r)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return r;
		};
		const std::string wantSec = lower(a_section), wantKey = lower(a_key);
		std::string section, line;
		while (std::getline(in, line)) {
			if (const auto semi = line.find(';'); semi != std::string::npos)
				line.resize(semi);
			if (const auto hash = line.find('#'); hash != std::string::npos)
				line.resize(hash);
			const std::string_view t = trim(line);
			if (t.empty())
				continue;
			if (t.front() == '[' && t.back() == ']') {
				section = lower(trim(t.substr(1, t.size() - 2)));
				continue;
			}
			const auto eq = t.find('=');
			if (eq == std::string_view::npos || section != wantSec)
				continue;
			if (lower(trim(t.substr(0, eq))) == wantKey) {
				const std::string v = lower(trim(t.substr(eq + 1)));
				return v == "1" || v == "true" || v == "yes";
			}
		}
		return a_default;
	}
}

SKSEPluginInfo(
	.Version = REL::Version{ LODLITE_VERSION_MAJOR, LODLITE_VERSION_MINOR, LODLITE_VERSION_PATCH, 0 },
	.Name = "lodlite"sv,
	.Author = "Mentally0Unstable"sv)

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SKSE::AllocTrampoline(512);
	logger::info("lodlite {} loaded (Skyrim {})", LODLITE_VERSION, REL::Module::get().version().string());
	const bool midRingEnabled = readIniBool("MidRing", "bEnabled", true);
	const bool occlusionEnabled = readIniBool("Occlusion", "bEnabled", true);
	static bool s_standInsEnabled = true;
	s_standInsEnabled = readIniBool("StandIns", "bEnabled", true);
	if (occlusionEnabled)
		lodlite::lod::InstallOcclusion();
	else
		logger::info("occlusion: disabled via lodlite.ini");
	if (!lodlite::engine::InstallFrameHook()) {
		logger::error("no frame hook: mid ring and stand-ins off");
		lodlite::engine::InstallLargeRefLodFix(nullptr);
		return true;
	}
	if (!midRingEnabled)
		logger::info("ring: disabled via lodlite.ini");
	lodlite::engine::InstallLargeRefLodFix(midRingEnabled ? lodlite::lod::MidRingListener() : nullptr);
	SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* a_msg) {
		if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
			if (s_standInsEnabled)
				lodlite::lod::InstallStandIns();
			else
				logger::info("stand-ins: disabled via lodlite.ini");
			lodlite::lod::InstallDynamicLod();
		} else if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame) {
			lodlite::lod::NotifyDynamicLodSaveLoaded();
		}
	});
	return true;
}
