#include "MidRing.h"
#include "util/Files.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <tuple>
#include <vector>

namespace lodlite::lod {

namespace fs = std::filesystem;

std::unordered_set<uint32_t> ringRefs(const world::WorldModel& model, const world::Worldspace& world,
	const std::unordered_set<uint32_t>* exclude)
{
	std::unordered_set<uint32_t> out;
	for (const uint32_t id : world.listedLargeRefs) {
		if (exclude && exclude->contains(id))
			continue;
		const auto r = world.refs.find(id);
		if (r == world.refs.end() || !r->second.alwaysPresent() || r->second.isFullLod())
			continue;
		// Non-persistent refs whose DATA sits >2 cells outside their winning CELL XCLC never load
		// at their DATA position in-game (and runtime ShouldCullCopyForRef could never cull them).
		if (r->second.hasOwnerCell) {
			const auto posCell = r->second.cell();
			if (std::abs(posCell[0] - r->second.ownerCell[0]) > 2 || std::abs(posCell[1] - r->second.ownerCell[1]) > 2)
				continue;
		}
		const auto b = model.bases.find(r->second.base);
		if (b != model.bases.end() && !b->second.model.empty())
			out.insert(id);
	}
	return out;
}

const std::unordered_set<uint32_t>& largeRefSet(LargeRefMode mode, const world::Worldspace& world, const std::unordered_set<uint32_t>& ring)
{
	return mode == LargeRefMode::Ring ? ring : world.largeRefs;
}

std::string ringListPath(std::string_view world)
{
	return std::format("lodlite\\{}.ring", world);
}

RingList writeRingList(const fs::path& out, const world::WorldModel& model, const world::Worldspace& world,
	const std::unordered_set<uint32_t>& refs, const RotationConvention& rotation, std::string_view listName)
{
	RingList res;
	struct Line {
		std::array<int, 2> cell;
		uint64_t key;
		std::string text;
	};
	std::vector<Line> lines;
	for (const uint32_t id : refs) {
		const auto& r = world.refs.at(id);
		const auto ref = model.formKeys.name(id);
		const auto base = model.formKeys.name(r.base);
		if (!ref || !base) {
			++res.unnamed;
			continue;
		}
		const auto c = r.cell();
		const Mat3 m = rotationMatrix(r.rot, rotation);
		lines.push_back({c, model.formKeys.of(id),
			std::format("{}\t{:06X}\t{}\t{:06X}\t{}\t{}\t{} {} {} {} {} {} {} {} {} {} {} {} {}\n", ref->plugin, ref->local, base->plugin, base->local, c[0], c[1],
				r.pos[0], r.pos[1], r.pos[2], m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2], m[2][0], m[2][1], m[2][2], r.scale)});
	}
	std::ranges::sort(lines, {}, [](const Line& l) { return std::tie(l.cell, l.key, l.text); });
	std::string text = std::format("{}\n", kRingListHeader);
	for (size_t i = 0; i < lines.size(); ++i) {
		text += lines[i].text;
		res.cells += i == 0 || lines[i].cell != lines[i - 1].cell;
	}
	res.refs = lines.size();
	const fs::path file = out / ringListPath(listName.empty() ? std::string_view(world.editorId) : listName);
	if (readText(file) == text)
		return res;
	replaceFile(file, text);
	res.written = true;
	return res;
}

bool removeRingList(const fs::path& out, std::string_view world)
{
	std::error_code ec;
	return fs::remove(out / ringListPath(world), ec);
}

bool ringListCurrent(const fs::path& out, std::string_view world, LargeRefMode mode)
{
	std::error_code ec;
	return fs::exists(out / ringListPath(world), ec) == (mode == LargeRefMode::Ring);
}

}
