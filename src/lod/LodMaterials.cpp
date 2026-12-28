#include "LodMaterials.h"
#include "util/Files.h"
#include "util/Parallel.h"
#include "util/Text.h"

#include "ImageIo.h"
#include "ImageOps.h"
#include "ModelShapes.h"
#include "PbrPatcher.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <fstream>
#include <sstream>
#include <vector>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	// textures\a\b.dds -> textures\pbr\a\b.dds (Community Shaders True PBR).

	std::string normalOf(const std::string& diffuse)
	{
		if (diffuse.size() < 4 || !iequals(std::string_view(diffuse).substr(diffuse.size() - 4), ".dds"))
			return {};
		return diffuse.substr(0, diffuse.size() - 4) + "_n.dds";
	}

	// File name without folder or extension: the same texture moved by a replacer or PBR pack.
	std::string textureStem(const std::string& p) { return lower(fileStem(p)); }

	bool coloredRgb(const nif::Mesh& m)
	{
		if (m.colors.empty())
			return false;
		size_t white = 0;
		for (auto& c : m.colors)
			white += 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2] > 0.98f;
		return double(white) / double(m.colors.size()) < 0.999;
	}
}

bool isLodTexture(std::string_view p)
{
	if (p.starts_with("textures\\lodlite\\texgen\\"))
		return true;
	if (p.starts_with(kLodliteTextures))
		return false;
	return p.find("\\lod\\") != std::string_view::npos || p.substr(p.find_last_of('\\') + 1).find("lod") != std::string_view::npos;
}

namespace {
	std::vector<uint8_t> flatNormalDds()
	{
		render::Image img(4, 4);
		render::fillRect(img, 0, 0, 4, kFlatNormal);
		return render::encodeDds(img, {render::DdsFormat::RGBA8});  // uncompressed: exact and the same every run
	}
}

bool flatNormalTexturePresent(const fs::path& out) { return readBytes(pathBelow(out, std::string(kFlatNormalTexture))) == flatNormalDds(); }

bool writeFlatNormalTexture(const fs::path& out)
{
	if (flatNormalTexturePresent(out))
		return false;
	replaceFile(pathBelow(out, std::string(kFlatNormalTexture)), flatNormalDds());
	return true;
}

std::string texturesPath(const std::string& p)
{
	std::string s = lower(vfs::normalizePath(p));
	return s.empty() || s.starts_with("textures\\") ? s : "textures\\" + s;
}

namespace {
	// The PBR twin of a texturesPath (textures\pbr\<the rest>), where PBR patchers put it.
	std::string pbrCounterpart(const std::string& diffuse)
	{
		constexpr std::string_view kTex = "textures\\";
		if (!diffuse.starts_with(kTex))
			return {};
		return "textures\\pbr\\" + diffuse.substr(kTex.size());
	}
}

std::string pbrLodTexturePath(const std::string& pbrDiffuse)
{
	const std::string p = texturesPath(pbrDiffuse);
	return std::string(kLodliteTextures) + p.substr(std::string("textures\\").size());
}

std::string tilingLodTexturePath(const std::string& srcTexture)
{
	const std::string p = texturesPath(srcTexture);
	constexpr std::string_view kTex = "textures\\";
	if (p.starts_with(kTex))
		return std::string(kLodliteTextures) + "tiling\\" + p.substr(kTex.size());
	return std::string(kLodliteTextures) + "tiling\\" + p;
}

std::string opaqueTilingLodTexturePath(const std::string& srcTexture)
{
	const std::string p = texturesPath(srcTexture);
	constexpr std::string_view kTex = "textures\\";
	if (p.starts_with(kTex))
		return std::string(kLodliteTextures) + "tiling\\opaque\\" + p.substr(kTex.size());
	return std::string(kLodliteTextures) + "tiling\\opaque\\" + p;
}

const std::vector<FullModelMaterials::FullShape>* FullModelMaterials::shapesOf(const std::string& fullModel)
{
	std::string key = lower(vfs::normalizePath(fullModel));
	if (!key.starts_with("meshes\\"))
		key = "meshes\\" + key;
	{
		std::lock_guard lock(mutex_);
		if (auto it = full_.find(key); it != full_.end())
			return it->second ? &*it->second : nullptr;
	}
	std::optional<std::vector<FullShape>> shapes;
	if (auto bytes = assets_.read(key))
		if (auto meshes = nif::readMeshes(*bytes)) {
			if (pbrPatcher_)
				pbrPatcher_->apply(*meshes, key);
			shapes.emplace();
			for (auto& m : *meshes)
				if (isSolidShape(m))
					shapes->push_back({m.name, m.material.textures[0], m.material.textures[1], coloredRgb(m)});
		}
	std::lock_guard lock(mutex_);
	auto it = full_.try_emplace(key, std::move(shapes)).first;
	return it->second ? &*it->second : nullptr;
}

std::vector<TextureSwap> textureSwaps(const world::WorldModel& m, const world::BaseObject& b)
{
	std::vector<TextureSwap> out;
	out.reserve(b.alternates.size());
	for (auto& a : b.alternates) {
		TextureSwap s{a.shape};
		if (const auto it = m.textureSets.find(a.textureSet); it != m.textureSets.end() && !it->second.textures[0].empty()) {
			s.diffuse = texturesPath(it->second.textures[0]);
			s.normal = texturesPath(it->second.textures[1]);
		}
		out.push_back(std::move(s));
	}
	return out;
}

bool FullModelMaterials::anyPbr(const std::vector<FullShape>* full)
{
	return full && std::ranges::any_of(*full, [](const FullShape& f) { return nif::isPbrTexture(f.diffuse); });
}

std::optional<std::pair<std::string, std::string>> FullModelMaterials::pbrVersion(const std::string& diffuse) const
{
	std::string pbr = pbrCounterpart(texturesPath(diffuse));
	if (pbr.empty() || !assets_.stamp(pbr))
		return std::nullopt;
	std::string normal = normalOf(pbr);
	if (!normal.empty() && !assets_.stamp(normal))
		normal.clear();
	return std::pair{std::move(pbr), std::move(normal)};
}

// The texture set's files, or their textures\pbr\ counterparts on a PBR full model (the PBR
// patcher gives the game's shapes every texture that has one, so a swapped shape too); a set with
// no normal: the diffuse's own _n when it exists. Both empty for a swap that is ignored.
std::pair<std::string, std::string> FullModelMaterials::swapTextures(const TextureSwap& s, bool fullIsPbr) const
{
	if (s.diffuse.empty())
		return {};
	std::string diffuse = s.diffuse, normal = s.normal;
	if (fullIsPbr && !nif::isPbrTexture(diffuse))
		if (auto pbr = pbrVersion(diffuse)) {
			diffuse = std::move(pbr->first);
			if (!pbr->second.empty())
				normal = std::move(pbr->second);
		}
	if (normal.empty())
		if (std::string own = normalOf(diffuse); assets_.stamp(own))
			normal = std::move(own);
	return {std::move(diffuse), std::move(normal)};
}

uint64_t FullModelMaterials::swapsKey(const std::string& fullModel, std::span<const TextureSwap> swaps)
{
	if (swaps.empty())
		return 0;
	const bool pbr = anyPbr(fullModel.empty() ? nullptr : shapesOf(fullModel));
	Fnv h;
	for (auto& s : swaps) {
		const auto [diffuse, normal] = swapTextures(s, pbr);
		h.str(s.shape).str(diffuse).str(normal);
	}
	return h.h;
}

FullModelMaterials::StandIn FullModelMaterials::standIn(const nif::Mesh& lodShape, const std::vector<FullShape>& full)
{
	StandIn r;
	const std::string stem = textureStem(lodShape.material.textures[0]);
	for (auto& f : full) {
		if (!r.byName && iequals(f.name, lodShape.name))
			r.byName = &f;
		if (!f.diffuse.empty() && textureStem(f.diffuse) == stem)
			r.byTexture.push_back(&f);
	}
	r.nameSameTexture = r.byName && textureStem(r.byName->diffuse) == stem;
	return r;
}

int FullModelMaterials::swapFor(const StandIn& s, std::span<const TextureSwap> swaps)
{
	auto swapOf = [&](const FullShape& f) {
		for (size_t k = 0; k < swaps.size(); ++k)
			if (!swaps[k].diffuse.empty() && iequals(swaps[k].shape, f.name))
				return static_cast<int>(k);
		return -1;
	};
	if (s.nameSameTexture)
		return swapOf(*s.byName);
	int pick = -1;
	for (const FullShape* f : s.byTexture) {
		const int k = swapOf(*f);
		if (k < 0 || (pick >= 0 && (swaps[k].diffuse != swaps[pick].diffuse || swaps[k].normal != swaps[pick].normal)))
			return -1;
		pick = k;
	}
	return pick;
}

std::vector<int> FullModelMaterials::swapsTaken(const std::vector<nif::Mesh>& lod, const std::string& fullModel, std::span<const TextureSwap> swaps)
{
	std::vector<int> taken(lod.size(), -1);
	const auto* full = swaps.empty() || fullModel.empty() ? nullptr : shapesOf(fullModel);
	if (!full)
		return taken;
	for (size_t i = 0; i < lod.size(); ++i)
		if (!lod[i].material.textures[0].empty())
			taken[i] = swapFor(standIn(lod[i], *full), swaps);
	return taken;
}

std::vector<nif::Mesh> FullModelMaterials::dress(const std::vector<nif::Mesh>& lod, const std::string& fullModel, std::span<const TextureSwap> swaps)
{
	std::vector<nif::Mesh> out = lod;
	const auto* full = fullModel.empty() ? nullptr : shapesOf(fullModel);
	const bool fullIsPbr = anyPbr(full);
	std::set<std::string> pbr;
	std::set<TexGenTexture> stitched;
	for (auto& m : out) {
		auto& tex = m.material.textures;
		if (full && !tex[0].empty()) {
			const StandIn s = standIn(m, *full);
			// In order: an alternate texture the game puts on the full shape this one stands for
			// (swapFor); the full shape's texture where it shows the same one under another path
			// (replacer, PBR pack; a different file is the LOD author's own: atlas, LOD texture);
			// a TexGen-stitched LOD texture; the LOD author's texture's PBR counterpart.
			const int swap = swaps.empty() ? -1 : swapFor(s, swaps);
			const FullShape* same = s.nameSameTexture ? s.byName : s.byTexture.empty() ? nullptr : s.byTexture.front();
			if (swap >= 0) {
				auto [diffuse, normal] = swapTextures(swaps[swap], fullIsPbr);
				tex[0] = std::move(diffuse);
				if (!normal.empty())
					tex[1] = std::move(normal);
			} else if (same) {
				tex[0] = same->diffuse;
				if (!same->normal.empty())
					tex[1] = same->normal;
			} else if (const TexGenRule* rule = texGen_ ? texGen_->find(texturesPath(tex[0])) : nullptr; rule && texGenBuildable(*rule, *texGen_, assets_)) {
				// A LOD texture TexGen stitches from full textures: lodlite stitches it from the
				// textures this load order shows (the PBR versions when the full model is PBR).
				const TexGenTexture t{rule->dest, fullIsPbr};
				tex[0] = texGenTexturePath(t);
				tex[1] = texGenNormalPath(t);
				stitched.insert(t);
			} else if (fullIsPbr && !nif::isPbrTexture(tex[0])) {
				// The LOD author's own texture (rock LOD on mountainslab02, say): the PBR patcher
				// gave the full model every texture that has a textures\pbr\ counterpart, so the
				// LOD takes that counterpart too, or it stands out as the one stock-lit surface.
				if (auto p = pbrVersion(tex[0])) {
					tex[0] = std::move(p->first);
					if (!p->second.empty())
						tex[1] = std::move(p->second);
				}
			}
			// Vertex colours follow the full shape(s) this LOD shape stands for.
			if (s.byName ? !s.byName->colored : !s.byTexture.empty() && std::ranges::none_of(s.byTexture, &FullShape::colored))
				m.colors.clear();
		}
		if (nif::isPbrTexture(tex[0])) {
			pbr.insert(texturesPath(tex[0]));
			tex[0] = pbrLodTexturePath(tex[0]);
		}
	}
	if (!pbr.empty() || !stitched.empty()) {
		std::lock_guard lock(mutex_);
		pbr_.insert(pbr.begin(), pbr.end());
		texGenUsed_.insert(stitched.begin(), stitched.end());
	}
	return out;
}

void FullModelMaterials::hashInputs(Fnv& h, const std::vector<nif::Mesh>& lod) const
{
	for (auto& m : lod) {
		const std::string diffuse = texturesPath(m.material.textures[0]);
		if (diffuse.empty())
			continue;
		// Record diffuse/normal textures in AssetSource dependency trackers even when a texture is
		// missing or not atlased (does not change chunkHash value).
		(void)assets_.stamp(diffuse);
		const std::string explicitNormal = texturesPath(m.material.textures[1]);
		(void)assets_.stamp(explicitNormal.empty() ? normalOf(diffuse) : explicitNormal);
		const TexGenRule* rule = texGen_ ? texGen_->find(diffuse) : nullptr;
		const std::string pbr = pbrCounterpart(diffuse);
		h.add(rule && texGenBuildable(*rule, *texGen_, assets_)).add(assets_.stamp(pbr) != 0).add(assets_.stamp(normalOf(pbr)) != 0);
	}
}

uint64_t FullModelMaterials::fullModelKey(const std::string& fullModel)
{
	Fnv h;
	if (const auto* shapes = shapesOf(fullModel))
		for (auto& f : *shapes)
			h.str(f.name).str(f.diffuse).str(f.normal).add(f.colored);
	else
		h.add(uint64_t{0});
	return h.h;
}

std::set<std::string> FullModelMaterials::pbrSources(const std::set<std::string>* lodTextures) const
{
	std::lock_guard lock(mutex_);
	if (!lodTextures)
		return pbr_;
	std::set<std::string> r;
	std::ranges::copy_if(pbr_, std::inserter(r, r.end()), [&](const std::string& s) { return lodTextures->contains(lower(pbrLodTexturePath(s))); });
	return r;
}

std::set<TexGenTexture> FullModelMaterials::texGenTextures(const std::set<std::string>* lodTextures) const
{
	std::lock_guard lock(mutex_);
	if (!lodTextures)
		return texGenUsed_;
	std::set<TexGenTexture> r;
	std::ranges::copy_if(texGenUsed_, std::inserter(r, r.end()), [&](const TexGenTexture& t) { return lodTextures->contains(lower(texGenTexturePath(t))); });
	return r;
}

namespace {
	using json = nlohmann::json;

	float linearToSrgb(float v)
	{
		v = std::clamp(v, 0.0f, 1.0f);
		return v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
	}

	void applyLinearLightingJson(const json& obj, PbrLodTone& tone)
	{
		if (!obj.is_object())
			return;
		if (auto it = obj.find("enableLinearLighting"); it != obj.end()) {
			if (it->is_boolean())
				tone.linearLighting = it->get<bool>();
			else if (it->is_number_integer())
				tone.linearLighting = it->get<int>() != 0;
		}
		if (auto it = obj.find("colorGamma"); it != obj.end() && it->is_number())
			tone.colorGamma = std::clamp(it->get<float>(), 0.5f, 4.0f);
		if (auto it = obj.find("vanillaDiffuseColorMult"); it != obj.end() && it->is_number())
			tone.diffuseMult = std::clamp(it->get<float>(), 0.1f, 4.0f);
	}

	void readLinearLightingSettings(const vfs::AssetSource& assets, std::string_view path, PbrLodTone& tone, bool rootSection)
	{
		auto bytes = assets.read(path);
		if (!bytes)
			return;
		auto j = json::parse(bytes->begin(), bytes->end(), nullptr, false);
		if (j.is_discarded() || !j.is_object())
			return;
		if (rootSection) {
			applyLinearLightingJson(j, tone);
		} else if (auto it = j.find("Linear Lighting"); it != j.end()) {
			applyLinearLightingJson(*it, tone);
		}
	}

	struct PbrCopy {
		uint64_t stamp = 0, content = 0;  // the source's stamp and bytes when its copy was written
	};

	struct PbrManifest {
		std::string header;
		bool current = false;
		std::map<std::string, PbrCopy> entries;
	};

	std::string pbrManifestHeader(const PbrLodTone& tone, uint32_t maxSize)
	{
		return std::format("pbrlod 3 tone {} max {}", pbrLodToneTag(tone), maxSize);
	}

	// Reads pbrlod.manifest even when its header is from an older format or another tone, so
	// previously written sources stay tracked and get refreshed instead of going stale.
	std::optional<PbrManifest> readPbrManifest(const fs::path& out, const std::string* expectedHeader = nullptr)
	{
		std::ifstream in(out / "lodlite" / "pbrlod.manifest");
		std::string line;
		if (!std::getline(in, line) || !line.starts_with("pbrlod "))
			return std::nullopt;
		PbrManifest m;
		m.header = line;
		m.current = !expectedHeader || line == *expectedHeader;
		while (std::getline(in, line)) {
			std::istringstream s(line);
			PbrCopy c;
			std::string path;
			if (s >> std::hex >> c.stamp >> c.content && std::getline(s >> std::ws, path))
				m.entries[path] = c;
		}
		return m;
	}

	void writePbrManifest(const fs::path& out, const std::string& header, const std::map<std::string, PbrCopy>& copies)
	{
		std::string text = header + "\n";
		for (auto& [p, c] : copies)
			std::format_to(std::back_inserter(text), "{:016x} {:016x} {}\n", c.stamp, c.content, p);
		replaceFile(out / "lodlite" / "pbrlod.manifest", text);
	}
}

PbrLodTone detectPbrLodTone(const vfs::AssetSource& assets)
{
	PbrLodTone tone;
	readLinearLightingSettings(assets, "skse\\plugins\\communityshaders\\settingsdefault.json", tone, false);
	readLinearLightingSettings(assets, "skse\\plugins\\communityshaders\\settingsuser.json", tone, false);
	std::vector<std::string> overrides;
	assets.listFiles("skse\\plugins\\communityshaders\\overrides", [&](const std::string& f) {
		const std::string l = lower(f);
		if (l.ends_with("linearlighting.json"))
			overrides.push_back(f);
	});
	std::ranges::sort(overrides);
	for (const auto& f : overrides)
		readLinearLightingSettings(assets, f, tone, true);
	return tone;
}

std::array<uint8_t, 256> pbrLodLut(const PbrLodTone& tone)
{
	std::array<uint8_t, 256> lut{};
	for (int i = 0; i < 256; ++i) {
		const float lin = i / 255.0f;
		const float out = tone.linearLighting
			? std::pow(std::clamp(lin / tone.diffuseMult, 0.0f, 1.0f), 1.0f / tone.colorGamma)
			: std::clamp(tone.pbrScale * linearToSrgb(lin), 0.0f, 1.0f);
		lut[i] = static_cast<uint8_t>(std::lround(255.0f * out));
	}
	return lut;
}

std::string pbrLodToneTag(const PbrLodTone& tone)
{
	if (!tone.linearLighting)
		return std::format("srgb-{:.3f}", tone.pbrScale);
	return std::format("ll-{:.3f}-{:.3f}", tone.colorGamma, tone.diffuseMult);
}

uint64_t pbrLodToneKey(const PbrLodTone& tone)
{
	return Fnv{}.str(pbrLodToneTag(tone)).h;
}

size_t removeUnusedPbrLodTextures(const fs::path& out, const std::set<std::string>& inUse)
{
	auto m = readPbrManifest(out);
	if (!m)
		return 0;
	std::error_code ec;
	const size_t n = std::erase_if(m->entries, [&](const auto& e) {
		const std::string path = pbrLodTexturePath(e.first);
		if (inUse.contains(lower(path)))
			return false;
		fs::remove(pathBelow(out, path), ec);
		return true;
	});
	if (n)
		writePbrManifest(out, m->header, m->entries);
	return n;
}

bool pbrLodTexturesPresent(const fs::path& out, const PbrLodTone& tone, uint32_t maxSize)
{
	std::error_code ec;
	if (!fs::exists(out / "lodlite" / "pbrlod.manifest", ec))
		return true;
	const std::string header = pbrManifestHeader(tone, maxSize);
	const auto m = readPbrManifest(out, &header);
	return m && m->current && std::ranges::all_of(m->entries, [&](const auto& e) { return fs::exists(pathBelow(out, pbrLodTexturePath(e.first)), ec); });
}

PbrLodTextureStats writePbrLodTextures(const std::set<std::string>& sources, const vfs::AssetSource& assets, const fs::path& out, render::Gpu* gpu,
	unsigned threads, const PbrLodTone& tone, uint32_t maxSize)
{
	PbrLodTextureStats st;
	const std::string header = pbrManifestHeader(tone, maxSize);
	const auto parsed = readPbrManifest(out, &header);
	const bool manifestCurrent = parsed && parsed->current;
	const auto& old = parsed ? parsed->entries : std::map<std::string, PbrCopy>{};
	std::set<std::string> all = sources;
	for (auto& [p, s] : old)
		all.insert(p);
	const std::array<uint8_t, 256> lut = pbrLodLut(tone);

	// Each source on its own thread (saveDds takes the GPU one at a time); counted in source order after.
	enum class Outcome { Gone, Unchanged, Written, Failed };
	struct Result {
		Outcome outcome = Outcome::Gone;  // source gone: its copy is no longer used
		PbrCopy copy;
	};
	const std::vector<std::string> list(all.begin(), all.end());
	std::vector<Result> results(list.size());
	// Cap concurrent 4K DDS decode/re-encode workers so high-core CPUs do not spike multi-GB
	// transient buffers while waiting on the single GPU BC7 encoder.
	const unsigned texThreads = std::min(threadCount(threads), 8u);
	parallelFor(list.size(), texThreads, [&](size_t i) {
		const std::string& src = list[i];
		Result& r = results[i];
		const uint64_t stamp = assets.stamp(src);
		const fs::path dst = pathBelow(out, pbrLodTexturePath(src));
		std::error_code ec;
		if (!stamp)
			return;
		const auto o = old.find(src);
		const bool have = manifestCurrent && o != old.end() && fs::exists(dst, ec);
		if (have && o->second.stamp == stamp) {
			r = {Outcome::Unchanged, o->second};
			return;
		}
		auto bytes = assets.read(src);
		const uint64_t content = bytes ? Fnv{}.bytes(bytes->data(), bytes->size()).h : 0;
		if (have && content && o->second.content == content) {
			r = {Outcome::Unchanged, {stamp, content}};
			return;
		}
		// loadDds samples like the GPU: sRGB-flagged files come back as linear values.
		// Request the smallest mip >= maxSize so 2K/4K/8K sources do not decompress their top mip.
		auto img = bytes ? render::loadDds(*bytes, maxSize) : std::nullopt;
		bytes.reset();  // workers waiting for the GPU hold only the shrunk image
		if (!img) {
			r.outcome = Outcome::Failed;
			return;
		}
		while (img->width > maxSize || img->height > maxSize)
			*img = render::halve(*img);
		for (size_t k = 0; k < img->rgba.size(); k += 4)
			for (int c = 0; c < 3; ++c)
				img->rgba[k + c] = lut[img->rgba[k + c]];
		render::saveDds(*img, dst, {render::DdsFormat::BC7}, gpu);
		r = {Outcome::Written, {stamp, content}};
	});

	std::map<std::string, PbrCopy> now;
	for (size_t i = 0; i < list.size(); ++i) {
		const Result& r = results[i];
		const std::string lodPath = lower(pbrLodTexturePath(list[i]));
		if (r.outcome == Outcome::Gone || r.outcome == Outcome::Failed) {
			if (r.outcome == Outcome::Failed) {
				++st.failed;
				st.failedPaths.push_back(list[i]);
			}
			// Its copy, if any, stays listed: a later run retries it, or removeUnusedPbrLodTextures
			// deletes it once no chunk points at it.
			if (auto o = old.find(list[i]); o != old.end()) {
				now.insert(*o);
				std::error_code ec;
				if (fs::exists(pathBelow(out, lodPath), ec))
					st.ready.insert(lodPath);
			}
		} else {
			now.emplace_hint(now.end(), list[i], r.copy);  // list is sorted
			st.ready.insert(lodPath);
			++(r.outcome == Outcome::Written ? st.written : st.unchanged);
		}
	}
	writePbrManifest(out, header, now);
	return st;
}

namespace {
	std::string tilingManifestHeader(uint32_t maxSize)
	{
		return std::format("tilinglod 1 max {}", maxSize);
	}

	std::optional<PbrManifest> readTilingManifest(const fs::path& out, const std::string* expectedHeader = nullptr)
	{
		std::ifstream in(out / "lodlite" / "tiling.manifest");
		std::string line;
		if (!std::getline(in, line) || !line.starts_with("tilinglod "))
			return std::nullopt;
		PbrManifest m;
		m.header = line;
		m.current = !expectedHeader || line == *expectedHeader;
		while (std::getline(in, line)) {
			std::istringstream s(line);
			PbrCopy c;
			std::string path;
			if (s >> std::hex >> c.stamp >> c.content && std::getline(s >> std::ws, path))
				m.entries[path] = c;
		}
		return m;
	}

	void writeTilingManifest(const fs::path& out, const std::string& header, const std::map<std::string, PbrCopy>& copies)
	{
		std::string text = header + "\n";
		for (auto& [p, c] : copies)
			std::format_to(std::back_inserter(text), "{:016x} {:016x} {}\n", c.stamp, c.content, p);
		replaceFile(out / "lodlite" / "tiling.manifest", text);
	}
}

size_t removeUnusedTilingLodTextures(const fs::path& out, const std::set<std::string>& inUse)
{
	auto m = readTilingManifest(out);
	if (!m)
		return 0;
	std::error_code ec;
	const size_t n = std::erase_if(m->entries, [&](const auto& e) {
		const std::string path = lower(tilingLodTexturePath(e.first));
		if (inUse.contains(path))
			return false;
		fs::remove(pathBelow(out, path), ec);
		return true;
	});
	if (n)
		writeTilingManifest(out, m->header, m->entries);
	return n;
}

bool tilingLodTexturesPresent(const fs::path& out, uint32_t maxSize)
{
	std::error_code ec;
	if (!fs::exists(out / "lodlite" / "tiling.manifest", ec))
		return true;
	const std::string header = tilingManifestHeader(maxSize);
	const auto m = readTilingManifest(out, &header);
	return m && m->current && std::ranges::all_of(m->entries, [&](const auto& e) { return fs::exists(pathBelow(out, tilingLodTexturePath(e.first)), ec); });
}

TilingLodTextureStats writeTilingLodTextures(const std::set<std::string>& sources, const vfs::AssetSource& assets, const fs::path& out,
	render::Gpu* gpu, unsigned threads, uint32_t maxSize)
{
	TilingLodTextureStats st;
	const std::string header = tilingManifestHeader(maxSize);
	const auto parsed = readTilingManifest(out, &header);
	const bool manifestCurrent = parsed && parsed->current;
	const auto& old = parsed ? parsed->entries : std::map<std::string, PbrCopy>{};
	std::set<std::string> all = sources;
	for (auto& [p, s] : old)
		all.insert(p);

	enum class Outcome { Gone, Unchanged, Written, Failed };
	struct Result {
		Outcome outcome = Outcome::Gone;
		bool sliced = false;
		PbrCopy copy;
	};
	const std::vector<std::string> list(all.begin(), all.end());
	std::vector<Result> results(list.size());
	// Cap concurrent 4K DDS decode/re-encode workers so high-core CPUs do not spike multi-GB
	// transient buffers while waiting on the single GPU BC7 encoder.
	const unsigned texThreads = std::min(threadCount(threads), 8u);
	parallelFor(list.size(), texThreads, [&](size_t i) {
		const std::string& src = list[i];
		Result& r = results[i];
		const uint64_t stamp = assets.stamp(src);
		const fs::path dst = pathBelow(out, tilingLodTexturePath(src));
		std::error_code ec;
		if (!stamp)
			return;
		const auto o = old.find(src);
		const bool have = manifestCurrent && o != old.end() && fs::exists(dst, ec);
		if (have && o->second.stamp == stamp) {
			r = {Outcome::Unchanged, false, o->second};
			return;
		}
		auto bytes = assets.read(src);
		const uint64_t content = bytes ? Fnv{}.bytes(bytes->data(), bytes->size()).h : 0;
		if (have && content && o->second.content == content) {
			r = {Outcome::Unchanged, false, {stamp, content}};
			return;
		}
		auto ds = bytes ? render::downscaleDdsToMax(*bytes, maxSize, gpu) : std::nullopt;
		bytes.reset();
		if (!ds) {
			r.outcome = Outcome::Failed;
			return;
		}
		replaceFile(dst, ds->bytes);
		r = {Outcome::Written, ds->sliced, {stamp, content}};
	});

	std::map<std::string, PbrCopy> now;
	for (size_t i = 0; i < list.size(); ++i) {
		const Result& r = results[i];
		if (r.outcome == Outcome::Gone || r.outcome == Outcome::Failed) {
			if (r.outcome == Outcome::Failed) {
				++st.failed;
				st.failedPaths.push_back(list[i]);
			}
			if (auto o = old.find(list[i]); o != old.end()) {
				now.insert(*o);
				std::error_code ec;
				if (fs::exists(pathBelow(out, tilingLodTexturePath(list[i])), ec))
					st.ready.insert(list[i]);
			}
		} else {
			now.emplace_hint(now.end(), list[i], r.copy);
			st.ready.insert(list[i]);
			if (r.outcome == Outcome::Written) {
				++st.written;
				++(r.sliced ? st.sliced : st.reencoded);
			} else {
				++st.unchanged;
			}
		}
	}
	if (!now.empty() || parsed)
		writeTilingManifest(out, header, now);
	return st;
}

namespace {
	std::string opaqueManifestHeader(const PbrLodTone& tone, uint32_t maxSize)
	{
		return std::format("opaquelod 1 tone {} max {}", pbrLodToneTag(tone), maxSize);
	}

	std::optional<PbrManifest> readOpaqueManifest(const fs::path& out, const std::string* expectedHeader = nullptr)
	{
		std::ifstream in(out / "lodlite" / "opaque.manifest");
		std::string line;
		if (!std::getline(in, line) || !line.starts_with("opaquelod "))
			return std::nullopt;
		PbrManifest m;
		m.header = line;
		m.current = !expectedHeader || line == *expectedHeader;
		while (std::getline(in, line)) {
			std::istringstream s(line);
			PbrCopy c;
			std::string path;
			if (s >> std::hex >> c.stamp >> c.content && std::getline(s >> std::ws, path))
				m.entries[path] = c;
		}
		return m;
	}

	void writeOpaqueManifest(const fs::path& out, const std::string& header, const std::map<std::string, PbrCopy>& copies)
	{
		std::string text = header + "\n";
		for (auto& [p, c] : copies)
			std::format_to(std::back_inserter(text), "{:016x} {:016x} {}\n", c.stamp, c.content, p);
		replaceFile(out / "lodlite" / "opaque.manifest", text);
	}
}

size_t removeUnusedOpaqueTilingLodTextures(const fs::path& out, const std::set<std::string>& inUse)
{
	auto m = readOpaqueManifest(out);
	if (!m)
		return 0;
	std::error_code ec;
	const size_t n = std::erase_if(m->entries, [&](const auto& e) {
		const std::string path = lower(opaqueTilingLodTexturePath(e.first));
		if (inUse.contains(path))
			return false;
		fs::remove(pathBelow(out, path), ec);
		return true;
	});
	if (n)
		writeOpaqueManifest(out, m->header, m->entries);
	return n;
}

bool opaqueTilingLodTexturesPresent(const fs::path& out, const PbrLodTone& tone, uint32_t maxSize)
{
	std::error_code ec;
	if (!fs::exists(out / "lodlite" / "opaque.manifest", ec))
		return true;
	const std::string header = opaqueManifestHeader(tone, maxSize);
	const auto m = readOpaqueManifest(out, &header);
	return m && m->current && std::ranges::all_of(m->entries, [&](const auto& e) { return fs::exists(pathBelow(out, opaqueTilingLodTexturePath(e.first)), ec); });
}

TilingLodTextureStats writeOpaqueTilingLodTextures(const std::set<std::string>& sources, const vfs::AssetSource& assets, const fs::path& out,
	render::Gpu* gpu, unsigned threads, const PbrLodTone& tone, uint32_t maxSize)
{
	TilingLodTextureStats st;
	const std::string header = opaqueManifestHeader(tone, maxSize);
	const auto parsed = readOpaqueManifest(out, &header);
	const bool manifestCurrent = parsed && parsed->current;
	const auto& old = parsed ? parsed->entries : std::map<std::string, PbrCopy>{};
	std::set<std::string> all = sources;
	for (auto& [p, s] : old)
		all.insert(p);
	const std::array<uint8_t, 256> lut = pbrLodLut(tone);

	enum class Outcome { Gone, Unchanged, Written, Failed };
	struct Result {
		Outcome outcome = Outcome::Gone;
		PbrCopy copy;
	};
	const std::vector<std::string> list(all.begin(), all.end());
	std::vector<Result> results(list.size());
	// Cap concurrent 4K DDS decode/re-encode workers so high-core CPUs do not spike multi-GB
	// transient buffers while waiting on the single GPU BC7 encoder.
	const unsigned texThreads = std::min(threadCount(threads), 8u);
	parallelFor(list.size(), texThreads, [&](size_t i) {
		const std::string& src = list[i];
		Result& r = results[i];
		const uint64_t stamp = assets.stamp(src);
		const fs::path dst = pathBelow(out, opaqueTilingLodTexturePath(src));
		std::error_code ec;
		if (!stamp)
			return;
		const auto o = old.find(src);
		const bool have = manifestCurrent && o != old.end() && fs::exists(dst, ec);
		if (have && o->second.stamp == stamp) {
			r = {Outcome::Unchanged, o->second};
			return;
		}
		auto bytes = assets.read(src);
		const uint64_t content = bytes ? Fnv{}.bytes(bytes->data(), bytes->size()).h : 0;
		if (have && content && o->second.content == content) {
			r = {Outcome::Unchanged, {stamp, content}};
			return;
		}
		const std::array<uint8_t, 256>* rgbLut = nif::isPbrTexture(src) ? &lut : nullptr;
		auto ds = bytes ? render::makeOpaqueLodDds(*bytes, maxSize, gpu, rgbLut) : std::nullopt;
		bytes.reset();
		if (!ds) {
			r.outcome = Outcome::Failed;
			return;
		}
		replaceFile(dst, ds->bytes);
		r = {Outcome::Written, {stamp, content}};
	});

	std::map<std::string, PbrCopy> now;
	for (size_t i = 0; i < list.size(); ++i) {
		const Result& r = results[i];
		if (r.outcome == Outcome::Gone || r.outcome == Outcome::Failed) {
			if (r.outcome == Outcome::Failed) {
				++st.failed;
				st.failedPaths.push_back(list[i]);
			}
			if (auto o = old.find(list[i]); o != old.end()) {
				now.insert(*o);
				std::error_code ec;
				if (fs::exists(pathBelow(out, opaqueTilingLodTexturePath(list[i])), ec))
					st.ready.insert(list[i]);
			}
		} else {
			now.emplace_hint(now.end(), list[i], r.copy);
			st.ready.insert(list[i]);
			if (r.outcome == Outcome::Written) {
				++st.written;
				++st.reencoded;
			} else {
				++st.unchanged;
			}
		}
	}
	if (!now.empty() || parsed)
		writeOpaqueManifest(out, header, now);
	return st;
}

}
