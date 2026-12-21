#include "LodCover.h"
#include "util/Text.h"

#include <algorithm>

namespace lodlite::lod {

namespace {
	bool contains(std::string_view s, std::string_view part)
	{
		return lower(s).find(part) != std::string::npos;
	}
}

CoverIndex::CoverIndex(const world::WorldModel& model, MeshCache& meshes)
{
	for (auto& [id, mo] : model.materials) {
		const bool isAsh = contains(mo.editorId, "ash");
		const bool isSnow = contains(mo.editorId, "snow") || (mo.snowFlag && !isAsh);
		Cover c = isSnow ? Cover::Snow : isAsh ? Cover::Ash : Cover::None;
		// Multipass materials with a blank MODL are switched off (e.g. Better Dynamic Snow on glaciers);
		// single-pass materials project via DATA and do not use MODL.
		if (c != Cover::None && !mo.singlePass && !mo.model.empty())
			if (const auto* m = meshes.get(mo.model); m && m->empty())
				c = Cover::None;
		if (c != Cover::None)
			byMaterial_.emplace(id, c);
	}
}

Cover CoverIndex::of(const world::BaseObject& base) const
{
	if (!base.material)
		return Cover::None;
	auto it = byMaterial_.find(base.material);
	return it == byMaterial_.end() ? Cover::None : it->second;
}

size_t CoverIndex::count(Cover c) const
{
	return static_cast<size_t>(std::ranges::count_if(byMaterial_, [&](auto& kv) { return kv.second == c; }));
}

const char* coverShapeName(Cover c)
{
	return c == Cover::Snow ? "objsnow" : c == Cover::Ash ? "objash" : "obj";
}

}
