#include "ImpostorLod.h"

#include "ImageIo.h"
#include "Nif.h"
#include "PbrPatcher.h"
#include "util/Files.h"
#include "util/Text.h"
#include "util/Time.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <numbers>

namespace lodlite::lod {

namespace {
	std::string meshPath(const std::string& model)
	{
		std::string p = lowerPath(model);
		return p.starts_with("meshes\\") ? p : "meshes\\" + p;
	}

	std::array<float, 3> apply(const Mat3& m, const std::array<float, 3>& v)
	{
		return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2], m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
			m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
	}

	float byte(uint32_t b) { return static_cast<float>(std::min(b, 255u)) / 255.0f; }  // the writer stores round(c * 255)
}

std::string impostorTexturePath(const std::string& model)
{
	std::string p = meshPath(model).substr(7);
	if (p.ends_with(".nif"))
		p.resize(p.size() - 4);
	std::replace(p.begin(), p.end(), '\\', '_');
	return std::string(kImpostorTextures) + p + ".dds";
}

ImpostorSet::ImpostorSet(const vfs::AssetSource& assets, render::Gpu& gpu, ImpostorLodConfig cfg, const PbrPatcher* pbr) :
	assets_(assets), pbr_(pbr), cfg_(std::move(cfg)),
	baker_(std::make_unique<render::ViewBaker>(gpu, [this](const std::string& p) { return assets_.read(p); }))
{
}

ImpostorSet::~ImpostorSet() = default;

const std::vector<std::string>& ImpostorSet::missingTextures() const { return baker_->missingTextures(); }

ImpostorSet::Entry& ImpostorSet::entry(const std::string& path)
{
	auto [it, added] = entries_.try_emplace(path);
	Entry& e = it->second;
	if (!added)
		return e;
	auto bytes = assets_.read(path);
	e.meshes = bytes ? nif::readMeshes(*bytes) : std::nullopt;
	if (!e.meshes) {
		++stats_.failed;
		stats_.failedModels.push_back(path);
		return e;
	}
	if (e.meshes->empty()) {  // a removal mod's empty model: the tree is meant to be gone
		++stats_.empty;
		e.meshes.reset();
		return e;
	}
	if (pbr_)
		pbr_->apply(*e.meshes, path);
	float top = -1e30f;
	for (auto& m : *e.meshes)
		for (auto& p : m.positions)
			top = std::max(top, p[2]);
	if (top > -1e30f)
		e.top = top;
	return e;
}

std::optional<float> ImpostorSet::top(const std::string& model) { return entry(meshPath(model)).top; }

const ImpostorSheet* ImpostorSet::get(const std::string& model)
{
	const std::string path = meshPath(model);
	Entry& e = entry(path);
	if (e.baked || !e.meshes)
		return e.sheet.get();
	e.baked = true;
	const auto t0 = std::chrono::steady_clock::now();
	auto sheet = bakeImpostor(*baker_, *e.meshes, cfg_.bake);
	stats_.bakeSeconds += secondsSince(t0);
	e.meshes.reset();
	if (!sheet) {
		++stats_.failed;
		stats_.failedModels.push_back(path);
		return nullptr;
	}
	++stats_.baked;
	e.sheet = std::make_unique<ImpostorSheet>(std::move(*sheet));
	return e.sheet.get();
}

size_t ImpostorSet::write(const std::filesystem::path& out, render::Gpu* gpu) const
{
	size_t n = 0;
	for (auto& [model, e] : entries_) {
		const auto& sheet = e.sheet;
		if (!sheet)
			continue;
		const auto file = pathBelow(out, impostorTexturePath(model));
		// Albedo: mip alpha kept for the alpha test, as the tree atlas. Normals: A holds depth,
		// averaged plainly.
		render::saveDds(sheet->albedo, file, {render::DdsFormat::BC7, 0.5f, true}, gpu);
		auto nf = file;
		nf.replace_filename(file.stem().string() + "_n.dds");
		render::saveDds(sheet->normal, nf, {render::DdsFormat::BC7}, gpu);
		++n;
	}
	return n;
}

ImpostorTreeStats appendImpostorTrees(std::vector<nif::LodShape>& shapes, const std::vector<TreeInstance>& trees, ImpostorSet& set,
	const BillboardStyle& style)
{
	ImpostorTreeStats st;
	const auto& rules = set.config().rules;
	std::map<std::pair<std::string, bool>, size_t> open;  // (model, large) -> shape index
	for (auto& t : trees) {
		const std::string model = meshPath(t.model);
		const auto top = set.top(model);
		if (top && *top * t.scale < rules.minHeight) {
			++st.small;
			continue;
		}
		const ImpostorSheet* sheet = top ? set.get(model) : nullptr;
		if (!sheet) {
			++st.skipped;
			continue;
		}
		++st.trees;
		auto [it, added] = open.try_emplace({model, t.large}, SIZE_MAX);
		if (added)
			++st.models;
		size_t& slot = it->second;
		if (slot == SIZE_MAX || !nif::shapeHasRoom(shapes[slot], 4, 2)) {
			nif::LodShape s;
			s.name = "treepassthru";
			s.diffuse = impostorTexturePath(model);
			s.normal = s.diffuse.substr(0, s.diffuse.size() - 4) + "_n.dds";
			s.softLighting = s.rimPower = 0;  // as the cards
			s.flags1 = style.flags1;
			s.flags2 = style.flags2;
			s.largeRef = t.large;
			shapes.push_back(std::move(s));
			slot = shapes.size() - 1;
		}
		auto& s = shapes[slot];
		const auto c = apply(t.rot, {sheet->centre[0] * t.scale, sheet->centre[1] * t.scale, sheet->centre[2] * t.scale});
		const std::array<float, 3> centre{c[0] + t.pos[0], c[1] + t.pos[1], c[2] + t.pos[2]};
		const float radius = sheet->radius * t.scale;
		s.boundsPad = std::max(s.boundsPad, radius * std::numbers::sqrt2_v<float>);
		float yaw = std::atan2(t.rot[1][0], t.rot[0][0]);  // where the model's +X points
		if (yaw < 0)
			yaw += 2 * std::numbers::pi_v<float>;
		const uint32_t yawStep = static_cast<uint32_t>(std::lround(yaw / (2 * std::numbers::pi_v<float>) * 256)) & 255;
		const uint32_t r4 = std::min<uint32_t>(static_cast<uint32_t>(std::lround(radius * 4)), 65535);
		const uint32_t b = static_cast<uint32_t>(s.positions.size());
		for (uint32_t k = 0; k < 4; ++k) {
			s.positions.push_back(centre);
			s.normals.push_back({0, 0, 1});
			s.uvs.push_back({0, 1});
			s.colors.push_back({byte(k | static_cast<uint32_t>(sheet->frames) << 2), byte(yawStep), byte(r4 >> 8), byte(r4 & 255)});
		}
		s.triangles.push_back({b, b + 1, b + 2});
		s.triangles.push_back({b, b + 2, b + 3});
		s.segments.insert(s.segments.end(), 2, t.segment);
	}
	return st;
}

}
