#pragma once
#include "esp/Format.h"
#include "util/MappedFile.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace lodlite::esp {

struct RecordView {
	Sig type;
	uint32_t flags;
	uint32_t formId;  // file-local; resolve with LoadOrder::globalize
	std::span<const uint8_t> raw;  // as stored (may be compressed)

	// Field data, decompressed if needed. A compressed record decompresses into a
	// per-thread buffer, so the span is valid until the next data() call on this thread.
	// Empty on a corrupt record.
	std::span<const uint8_t> data() const;
};

// Calls fn(fieldSig, fieldData) for each subrecord; handles XXXX large fields.
void forEachField(std::span<const uint8_t> data, const std::function<void(Sig, std::span<const uint8_t>)>& fn);

struct WalkContext {
	Sig topLabel = 0;     // record type of the top group being walked
	uint32_t world = 0;   // file-local WRLD formid while inside its children group
	uint32_t cell = 0;    // file-local CELL formid while inside its children group
	int32_t groupType = GroupType::Top;
};

// One plugin file, memory-mapped. Walks records without building a tree.
class Plugin {
public:
	// headerOnly: reads the TES4 record alone and keeps no mapping, so walk() visits nothing and the
	// file stays writable. For plugins whose records nothing reads (generated LOD plugins: lodlite
	// rewrites its own while it is in the load order, and Windows refuses to replace a mapped file).
	static std::optional<Plugin> open(const std::filesystem::path& path, std::string name, bool headerOnly = false);

	const std::string& name() const { return name_; }
	const std::vector<std::string>& masters() const { return masters_; }
	bool isMasterFlagged() const { return master_; }
	bool isLight() const { return light_; }
	bool isLocalized() const { return localized_; }

	// Walks every record under the top groups whose label passes topFilter.
	void walk(const std::function<bool(Sig)>& topFilter,
		const std::function<void(const RecordView&, const WalkContext&)>& fn) const;

private:
	void walkGroupBody(size_t begin, size_t end, WalkContext ctx,
		const std::function<void(const RecordView&, const WalkContext&)>& fn) const;

	std::string name_;
	MappedFile file_;
	std::vector<std::string> masters_;
	bool master_ = false;
	bool light_ = false;
	bool localized_ = false;
	size_t bodyStart_ = 0;
};

}
