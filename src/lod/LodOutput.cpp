#include "LodOutput.h"
#include "util/Files.h"
#include "world/Builder.h"

#include "WorldSelection.h"

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <stdexcept>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	const fs::path kMarker = fs::path("lodlite") / "output";

	// The last component of a folder path, lower case ("a\\b\\" -> "b").
	std::wstring lowerName(const fs::path& dir)
	{
		std::wstring n = (dir.has_filename() ? dir : dir.parent_path()).filename().wstring();
		std::ranges::transform(n, n.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
		return n;
	}
}

void markLodOutput(const fs::path& dir)
{
	// A marked folder is left out of every later run's inputs, so only an empty folder (MO2's
	// meta.ini aside) or one lodlite already wrote to may be marked: never overwrite or a real mod.
	std::error_code ec;
	if (!fs::is_directory(dir / kMarker.parent_path(), ec))
		for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
			if (it->path().filename() != "meta.ini")
				throw std::runtime_error("--out " + pathU8(dir) + " holds other files and no lodlite output; use an empty or lodlite folder");
	fs::create_directories(dir / kMarker.parent_path());
	std::ofstream marker(dir / kMarker, std::ios::app);  // unmarked, our output would be read as input next run
	finishFile(marker, dir / kMarker);
}

bool isLodOutput(const fs::path& dir)
{
	std::error_code ec;
	// one lookup for the many mod folders without a lodlite folder
	return fs::is_directory(dir / kMarker.parent_path(), ec) &&
		(fs::is_regular_file(dir / kMarker, ec) || fs::is_regular_file(dir / lodWorldsPath(), ec));
}

vfs::Mo2Instance openInputs(const fs::path& instance, const std::string& profile, const fs::path& alsoSkip, std::vector<fs::path>* leftOut, const vfs::Mo2Overrides& overrides)
{
	// alsoSkip's folder name, case and a trailing separator aside: a cheap test before fs::equivalent
	std::wstring skipName;
	if (!alsoSkip.empty()) {
		if (!fs::is_directory(alsoSkip))
			throw std::runtime_error("not a folder: " + pathU8(alsoSkip));
		skipName = lowerName(alsoSkip);
	}
	return vfs::Mo2Instance::open(instance, profile, [&](const fs::path& dir) {
		std::error_code ec;
		const bool skip = isLodOutput(dir) || (!skipName.empty() && lowerName(dir) == skipName && fs::equivalent(dir, alsoSkip, ec));
		if (skip && leftOut)
			leftOut->push_back(dir);
		return skip;
	}, overrides);
}

esp::LoadOrder loadInputOrder(const std::vector<std::pair<std::string, std::filesystem::path>>& files, std::vector<std::string>* problems)
{
	return esp::LoadOrder::build(files, problems, world::isGeneratedLodPlugin);
}

}
