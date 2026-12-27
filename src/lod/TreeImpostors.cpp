#include "TreeImpostors.h"
#include "util/Time.h"
#include "util/Files.h"
#include "util/Hash.h"

#include "PbrPatcher.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>

namespace lodlite::lod {

namespace {
	// Bump when the baked images change meaning (shader, resolve, layout): old cache files
	// then no longer match any key.
	constexpr uint64_t kBakeVersion = 8;  // 8: billboard cloud (each leaf on one card), near and far sets, coverage-preserving cut; 7: fixed tangent-space normal map frame + 3D crown-envelope normal blend + 1.85 PBR gamma; 6: unlit albedo + linear crown AO, camera-Z-only normal flip, 3 views (60 deg); 5: light from above baked in, front + side views; 4: skinned shapes in bind pose, inactive switch children left out; 2: Tree_Anim vertex alpha is sway, not opacity; 3: PBR albedo gamma
	constexpr uint32_t kMagic = 0x4C4C5449;  // "ITLL"

	std::vector<uint64_t> bakeValues(const TreeBakeConfig& c)
	{
		const auto& im = c.image;
		return {kBakeVersion, uint64_t(c.nearCards.leafCards), uint64_t(c.nearCards.woodCards), uint64_t(c.farCards.leafCards), uint64_t(c.farCards.woodCards),
			uint64_t(c.farResolution * 1000), uint64_t(im.maxSize), uint64_t(im.supersample), uint64_t(im.padding), uint64_t(im.dilatePasses), uint64_t(im.greenUp),
			uint64_t(im.pbrAlbedoGamma * 1000), uint64_t(im.crownOcclusion * 1000), uint64_t(im.crownNormalBlend * 1000), uint64_t(im.lightAmbient * 1000),
			uint64_t(im.lightDirect * 1000)};
	}

	std::filesystem::path memoPath(const std::filesystem::path& dir) { return dir / "textures.memo"; }

	std::string meshPath(std::string p)
	{
		p = vfs::normalizePath(p);
		return p.starts_with("meshes\\") ? p : "meshes\\" + p;
	}

	// --- cache file: zlib-compressed, fixed little-endian layout
	struct Writer {
		std::vector<uint8_t> b;
		template <class T>
		void put(const T& v)
		{
			auto* p = reinterpret_cast<const uint8_t*>(&v);
			b.insert(b.end(), p, p + sizeof v);
		}
		void bytes(const void* p, size_t n) { b.insert(b.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); }
	};
	struct Reader {
		const std::vector<uint8_t>& b;
		size_t at = 0;
		bool ok = true;
		template <class T>
		T get()
		{
			T v{};
			read(&v, sizeof v);
			return v;
		}
		void read(void* p, size_t n)
		{
			if (!ok || at + n > b.size()) {
				ok = false;
				return;
			}
			std::memcpy(p, b.data() + at, n);
			at += n;
		}
	};

	std::vector<uint8_t> serialize(const TreeImpostor& t)
	{
		Writer w;
		w.put(kMagic);
		w.put(t.key);
		w.put(t.bottom);
		w.put(t.top);
		w.put(t.nearCount);
		w.put(static_cast<uint32_t>(t.cards.size()));
		for (auto& card : t.cards) {
			const render::BakedView& v = card.image;
			w.put(card.offset);
			w.put(v.view);
			w.put(v.rect);
			w.put(v.color.width);
			w.put(v.color.height);
			w.bytes(v.color.rgba.data(), v.color.rgba.size());
			w.bytes(v.normal.rgba.data(), v.normal.rgba.size());
		}
		uLongf n = compressBound(static_cast<uLong>(w.b.size()));
		std::vector<uint8_t> z(n + 8);
		const uint64_t raw = w.b.size();
		std::memcpy(z.data(), &raw, 8);
		if (compress2(z.data() + 8, &n, w.b.data(), static_cast<uLong>(w.b.size()), 6) != Z_OK)
			return {};
		z.resize(n + 8);
		return z;
	}

	bool deserialize(const std::vector<uint8_t>& z, TreeImpostor& t)
	{
		if (z.size() < 8)
			return false;
		uint64_t raw = 0;
		std::memcpy(&raw, z.data(), 8);
		std::vector<uint8_t> b(raw);
		uLongf n = static_cast<uLongf>(raw);
		if (uncompress(b.data(), &n, z.data() + 8, static_cast<uLong>(z.size() - 8)) != Z_OK || n != raw)
			return false;
		Reader r{b};
		if (r.get<uint32_t>() != kMagic || r.get<uint64_t>() != t.key)
			return false;
		t.bottom = r.get<float>();
		t.top = r.get<float>();
		t.nearCount = r.get<uint32_t>();
		const uint32_t count = r.get<uint32_t>();
		for (uint32_t i = 0; i < count && r.ok; ++i) {
			TreeCard card;
			card.offset = r.get<float>();
			render::BakedView& v = card.image;
			v.view = r.get<render::View>();
			v.rect = r.get<render::ViewRect>();
			const uint32_t w = r.get<uint32_t>(), h = r.get<uint32_t>();
			if (!r.ok || size_t(w) * h > (1u << 26))
				return false;
			v.color = render::Image(w, h);
			v.normal = render::Image(w, h);
			r.read(v.color.rgba.data(), v.color.rgba.size());
			r.read(v.normal.rgba.data(), v.normal.rgba.size());
			t.cards.push_back(std::move(card));
		}
		return r.ok && r.at == b.size() && !t.cards.empty() && t.nearCount <= t.cards.size();
	}

}

void bakeTreeCards(TreeImpostor& tree, render::ViewBaker& baker, const std::vector<nif::Mesh>& meshes, const TreeBakeConfig& cfg)
{
	std::array<float, 3> lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
	for (auto& m : meshes)
		for (auto& t : m.triangles)
			for (uint32_t i : t)
				for (int c = 0; c < 3; ++c)
					lo[c] = std::min(lo[c], m.positions[i][c]), hi[c] = std::max(hi[c], m.positions[i][c]);
	tree.cards.clear();
	tree.nearCount = 0;
	const float size = std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]});
	if (size <= 0)
		return;
	tree.bottom = lo[2], tree.top = hi[2];

	auto addSet = [&](const TreeCloudSettings& set, float resolution) {
		const auto cloud = treeCloud(meshes, set);
		std::vector<render::PartView> parts;
		for (auto& c : cloud)
			parts.push_back(c.part);
		render::BakeSettings image = cfg.image;
		image.pixelsPerUnit = (cfg.image.maxSize - 2.0f * cfg.image.padding) * resolution / size;
		auto baked = baker.bakeParts(meshes, parts, image);
		for (size_t i = 0; i < baked.size(); ++i) {
			const auto& rgba = baked[i].color.rgba;
			bool drawn = false;
			for (size_t p = 3; p < rgba.size() && !drawn; p += 4)
				drawn = rgba[p] != 0;
			if (!drawn)
				continue;
			baked[i].depth = {};
			tree.cards.push_back({std::move(baked[i]), cloud[i].offset});
		}
	};
	addSet(cfg.nearCards, 1);
	tree.nearCount = static_cast<uint32_t>(tree.cards.size());
	addSet(cfg.farCards, cfg.farResolution);
}

TreeImpostorCache::TreeImpostorCache(const vfs::AssetSource& assets, render::Gpu& gpu, std::filesystem::path dir, TreeBakeConfig cfg, const PbrPatcher* pbr) :
	assets_(assets), pbr_(pbr), dir_(std::move(dir)), cfg_(cfg),
	baker_(std::make_unique<render::ViewBaker>(gpu, [this](const std::string& p) { return assets_.read(p); }))
{
	std::ifstream in(memoPath(dir_));
	uint64_t stamp = 0, hash = 0;
	while (in >> std::hex >> stamp >> hash)
		memo_[stamp] = hash;
}

TreeImpostorCache::~TreeImpostorCache()
{
	if (!memoChanged_)
		return;
	std::string text;
	for (auto& [stamp, hash] : memo_)
		std::format_to(std::back_inserter(text), "{:016x} {:016x}\n", stamp, hash);
	tryReplaceFile(memoPath(dir_), text);  // a cache: else hashed again next run
}

uint64_t treeBakeKey(const TreeBakeConfig& cfg)
{
	Fnv h;
	for (uint64_t v : bakeValues(cfg))
		h.add(v);
	return h.h;
}

const std::vector<std::string>& TreeImpostorCache::missingTextures() const { return baker_->missingTextures(); }

uint64_t TreeImpostorCache::textureHash(const std::string& raw)
{
	std::string p = vfs::normalizePath(raw);
	if (!p.empty() && !p.starts_with("textures\\"))
		p = "textures\\" + p;
	auto it = textureHashes_.find(p);
	if (it == textureHashes_.end()) {
		const uint64_t stamp = assets_.stamp(p);
		uint64_t h = 0;
		if (auto m = memo_.find(stamp); stamp && m != memo_.end())
			h = m->second;
		else {
			auto bytes = assets_.read(p);
			Fnv f;
			f.bytes(p.data(), p.size());
			h = (bytes ? f.bytes(bytes->data(), bytes->size()) : f.add(uint64_t{0})).h;
			if (stamp) {
				memo_[stamp] = h;
				memoChanged_ = true;
			}
		}
		it = textureHashes_.emplace(p, h).first;
	}
	return it->second;
}

const TreeImpostor* TreeImpostorCache::find(const std::string& model) const
{
	auto it = trees_.find(meshPath(model));
	return it == trees_.end() ? nullptr : it->second.get();
}

void TreeImpostorCache::release()
{
	for (auto it = trees_.begin(); it != trees_.end();)
		if (it->second) {  // failed and empty models stay: nothing to hold, nothing to try again
			released_[it->first] = {it->second->key, std::move(it->second->deps)};
			it = trees_.erase(it);
		} else
			++it;
}

const TreeImpostor* TreeImpostorCache::get(const std::string& model)
{
	const std::string path = meshPath(model);
	if (auto it = trees_.find(path); it != trees_.end())
		return it->second.get();
	auto& slot = trees_[path];
	if (const auto rk = released_.find(path); rk != released_.end()) {  // dropped by release(): its file has it
		auto t = std::make_unique<TreeImpostor>();
		t->model = path;
		t->key = rk->second.key;
		std::error_code ec;
		const auto file = dir_ / std::format("{:016x}.bin", rk->second.key);
		if (std::filesystem::is_regular_file(file, ec) && deserialize(readFile(file), *t)) {
			t->deps = rk->second.deps;  // the next world records them too
			slot = std::move(t);
			return slot.get();
		}
		released_.erase(rk);  // the file went: from the model, as the first time
	}

	auto bytes = assets_.read(path);
	auto meshes = bytes ? nif::readMeshes(*bytes) : std::nullopt;
	if (meshes && pbr_)  // the key below takes the textures as patched
		pbr_->apply(*meshes, path);
	if (meshes && meshes->empty()) {  // a removal mod's empty model: the tree is meant to be gone
		stats_.emptyModels.push_back(path);
		return nullptr;
	}
	if (!meshes) {
		++stats_.failed;
		stats_.failedModels.push_back(path);
		return nullptr;
	}
	Fnv key;
	key.bytes(bytes->data(), bytes->size());
	std::vector<std::string> deps;
	deps.push_back(path);
	auto addTexDep = [&](const std::string& raw) {
		std::string p = vfs::normalizePath(raw);
		if (p.empty())
			return;
		if (!p.starts_with("textures\\"))
			p = "textures\\" + p;
		deps.push_back(std::move(p));
	};
	for (auto& m : *meshes) {
		key.add(textureHash(m.material.textures[0])).add(textureHash(m.material.textures[1]));
		addTexDep(m.material.textures[0]);
		addTexDep(m.material.textures[1]);
	}
	std::ranges::sort(deps);
	deps.erase(std::ranges::unique(deps).begin(), deps.end());
	for (uint64_t v : bakeValues(cfg_))
		key.add(v);

	auto t = std::make_unique<TreeImpostor>();
	t->model = path;
	t->key = key.h;
	t->deps = std::move(deps);
	const auto file = dir_ / std::format("{:016x}.bin", key.h);
	std::error_code ec;
	if (std::filesystem::is_regular_file(file, ec)) {
		if (deserialize(readFile(file), *t)) {
			t->deps = [&] {
				// deserialize overwrites fields it serializes; keep deps populated from current NIF.
				std::vector<std::string> d;
				d.push_back(path);
				for (auto& m : *meshes) {
					for (int k = 0; k < 2; ++k) {
						std::string p = vfs::normalizePath(m.material.textures[k]);
						if (!p.empty()) {
							if (!p.starts_with("textures\\"))
								p = "textures\\" + p;
							d.push_back(std::move(p));
						}
					}
				}
				std::ranges::sort(d);
				d.erase(std::ranges::unique(d).begin(), d.end());
				return d;
			}();
			++stats_.loaded;
			slot = std::move(t);
			return slot.get();
		}
		t->cards.clear();
	}

	const auto t0 = std::chrono::steady_clock::now();
	bakeTreeCards(*t, *baker_, *meshes, cfg_);
	stats_.bakeSeconds += secondsSince(t0);
	if (t->cards.empty()) {
		++stats_.failed;
		stats_.failedModels.push_back(path);
		return nullptr;
	}
	++stats_.baked;
	if (auto z = serialize(*t); !z.empty())
		tryReplaceFile(file, z);  // a cache: else baked again next run
	slot = std::move(t);
	return slot.get();
}

}
