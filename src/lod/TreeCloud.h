#pragma once
// Splits a tree model into flat cards (a billboard cloud): every leaf goes on exactly one card, the
// plane that fits its position and direction best. Cards that each show the whole tree stack its
// leaves once per card, so an airy crown turns solid; here the gaps stay as open as the model's.
// After Garcia et al., "Tree Rendering with Billboard Clouds" (k-means on planes).
#include "Nif.h"
#include "ViewBaker.h"

#include <vector>

namespace lodlite::lod {

struct TreeCloudSettings {
	int leafCards = 8;
	int woodCards = 2;  // vertical planes through the trunk; one more for a tree with no leaves
	bool operator==(const TreeCloudSettings&) const = default;
};

struct TreeCloudCard {
	render::PartView part;  // what the card shows; the view looks at it from outside the crown
	float offset = 0;       // the card's plane: distance from the model origin along part.view.dir
};

// Same meshes and settings, same cards. Empty when the model has no triangles.
std::vector<TreeCloudCard> treeCloud(const std::vector<nif::Mesh>& meshes, const TreeCloudSettings& settings);

}
