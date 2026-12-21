#pragma once
// Runtime TVDT occlusion override: reads Data\lodlite\<world>.tvdt and hooks the two
// BGSTerrainNode::CheckVisibility calls in BGSTerrainNode::Update (ID 31835).

namespace lodlite::lod {

bool InstallOcclusion();

}
