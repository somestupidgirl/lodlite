#pragma once
// AssetSource over an MO2 instance: loose files (overwrite, mods by priority, Data)
// beat archives; archives from the ini load first, then each plugin's own BSAs in
// load order, later ones winning. The loose files of every search folder are indexed once, at
// construction: one parallel walk (about 400k files in a second once Windows has the folders
// cached, as it does after MO2 starts the game).
#include "vfs/AssetSource.h"
#include "vfs/Bsa.h"
#include "vfs/Mo2Instance.h"

#include <span>

namespace lodlite::vfs {

class Mo2Assets : public AssetSource {
public:
	Mo2Assets(const Mo2Instance& mo2, const std::vector<std::string>& pluginsInOrder, std::vector<std::string>* problems = nullptr);

	std::optional<std::vector<uint8_t>> read(std::string_view dataPath) const override;
	std::string origin(std::string_view dataPath) const override;
	std::string fileName(std::string_view dataPath) const override;  // reads the file's folder
	void listFiles(std::string_view folder, const std::function<void(const std::string&)>& fn) const override;
	uint64_t stamp(std::string_view dataPath) const override;
	uint32_t priority(std::string_view dataPath) const override;
	std::optional<Mod> mod(std::string_view dataPath) const override;
	uint64_t copiesStamp(std::string_view dataPath) const override;
	void forEachCopy(std::string_view dataPath, const std::function<void(const std::vector<uint8_t>&)>& fn) const override;
	uint64_t fingerprint(const std::vector<std::string>& folders, const std::vector<std::string>& except) const override;
	uint64_t lodDiscoveryFingerprint() const override;
	size_t archiveCount() const { return archives_.size(); }
	size_t looseCount() const { return loose_.size(); }

private:
	// One loose copy of a file. Kept sorted by path, then search folder: a path's copies are
	// adjacent, the winner first, and a folder's files are one range.
	struct Loose {
		std::string path;     // normalized
		uint32_t folder = 0;  // search folder, 0 = highest priority
		uint64_t size = 0;
		int64_t time = 0;     // last write
	};
	std::span<const Loose> looseCopies(const std::string& normalized) const;
	std::vector<Loose>::const_iterator looseBelow(const std::string& prefix) const;
	std::filesystem::path fullPath(const Loose& l) const;
	const Bsa* archiveOwner(const std::string& normalized) const;

	const Mo2Instance& mo2_;
	std::vector<Loose> loose_;
	std::vector<Bsa> archives_;            // lowest priority first
	std::vector<uint64_t> archiveStamps_;  // per archive: file name, size, time
	std::vector<size_t> archiveFolders_;   // per archive: search folder holding it
};

}
