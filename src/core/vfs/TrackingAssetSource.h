#pragma once
// Thread-safe AssetSource wrapper that records every Data-relative asset path queried during a
// world build, so subsequent launches can verify only the exact files that world depends on.
#include "util/Hash.h"
#include "vfs/AssetSource.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lodlite::vfs {

struct AssetDep {
	std::string path;
	uint64_t stamp = 0;
	bool copies = false;  // true: verified with copiesStamp(); false: verified with stamp()
};

class TrackingAssetSource final : public AssetSource {
public:
	explicit TrackingAssetSource(const AssetSource& base) : base_(base) {}

	std::optional<std::vector<uint8_t>> read(std::string_view p) const override
	{
		record(p, false);
		return base_.read(p);
	}

	std::string origin(std::string_view p) const override
	{
		record(p, false);
		return base_.origin(p);
	}

	std::string fileName(std::string_view p) const override
	{
		record(p, false);
		return base_.fileName(p);
	}

	void listFiles(std::string_view folder, const std::function<void(const std::string&)>& fn) const override
	{
		base_.listFiles(folder, fn);
	}

	uint64_t stamp(std::string_view p) const override
	{
		record(p, false);
		return base_.stamp(p);
	}

	uint32_t priority(std::string_view p) const override
	{
		record(p, false);
		return base_.priority(p);
	}

	std::optional<Mod> mod(std::string_view p) const override
	{
		record(p, false);
		return base_.mod(p);
	}

	uint64_t copiesStamp(std::string_view p) const override
	{
		record(p, true);
		return base_.copiesStamp(p);
	}

	void forEachCopy(std::string_view p, const std::function<void(const std::vector<uint8_t>&)>& fn) const override
	{
		record(p, true);
		base_.forEachCopy(p, fn);
	}

	uint64_t fingerprint(const std::vector<std::string>& folders, const std::vector<std::string>& except) const override
	{
		return base_.fingerprint(folders, except);
	}

	uint64_t lodDiscoveryFingerprint() const override
	{
		return base_.lodDiscoveryFingerprint();
	}

	void record(std::string_view dataPath, bool copies = false) const
	{
		std::string n = normalizePath(dataPath);
		if (n.empty() || n.find_first_of("\r\n") != std::string::npos)
			return;
		if (n.starts_with("lodlite\\") || n.starts_with("textures\\lodlite\\") || n.starts_with("meshes\\lodlite\\"))
			return;
		auto& shard = shards_[Fnv{}.str(n).h & (kShards - 1)];
		std::lock_guard lock(shard.mutex);
		uint8_t& flag = shard.paths[std::move(n)];
		flag |= copies ? uint8_t{2} : uint8_t{1};
	}

	// Snapshot of all recorded paths, sorted, stamped against the underlying AssetSource.
	std::vector<AssetDep> snapshot() const
	{
		std::vector<AssetDep> out;
		for (auto& shard : shards_) {
			std::lock_guard lock(shard.mutex);
			out.reserve(out.size() + shard.paths.size());
			for (const auto& [path, flag] : shard.paths) {
				const bool copies = (flag & uint8_t{2}) != 0;
				out.push_back({path, copies ? base_.copiesStamp(path) : base_.stamp(path), copies});
			}
		}
		std::ranges::sort(out, {}, &AssetDep::path);
		return out;
	}

private:
	static constexpr size_t kShards = 16;
	struct Shard {
		mutable std::mutex mutex;
		std::unordered_map<std::string, uint8_t> paths;
	};

	const AssetSource& base_;
	mutable std::array<Shard, kShards> shards_;
};

}
