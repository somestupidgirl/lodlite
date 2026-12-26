#include "TexGenTextures.h"
#include "util/Files.h"
#include "util/Text.h"

#include "ImageIo.h"
#include "ImageOps.h"
#include "LodMaterials.h"
#include "util/Hash.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	constexpr std::string_view kTemp = "dyndolod-temp\\";
	constexpr std::string_view kTextures = "textures\\";
	constexpr int kMaxDepth = 4;  // temp textures feeding temp textures

	std::string pbrPath(const std::string& p)
	{
		return p.starts_with(kTextures) ? "textures\\pbr\\" + p.substr(kTextures.size()) : std::string();
	}

	std::string normalOf(const std::string& p)
	{
		const size_t dot = p.rfind('.');
		return (dot == std::string::npos ? p : p.substr(0, dot)) + "_n.dds";
	}


	// The file a tile reads. Empty path: a normal map with no file (flat normal).
	struct Source {
		std::string path;
		bool pbr = false;  // PBR albedo: gets the 1/gamma lift
	};

	Source resolve(const std::string& src, bool pbr, bool normal, const TexGenRules& rules, const vfs::AssetSource& assets)
	{
		const std::string p = pbr ? pbrPath(src) : std::string();
		if (!normal)
			return !p.empty() && assets.stamp(p) ? Source{p, true} : Source{src, false};
		for (const std::string& c : {p.empty() ? std::string() : normalOf(p), normalOf(src), rules.normalAlias(normalOf(src))})
			if (!c.empty() && assets.stamp(c))
				return {c, false};
		return {};
	}

	class Builder {
	public:
		Builder(const TexGenRules& rules, const vfs::AssetSource& assets, const PbrLodTone& tone, uint32_t base, uint32_t maxSize)
			: rules_(rules), assets_(assets), pbrLut_(pbrLodLut(tone)), base_(base), maxSize_(maxSize)
		{}

		void key(Fnv& h, const TexGenRule& r, bool pbr, int depth = 0) const
		{
			h.str(r.dest).add(r.width).add(r.height).add(r.alpha);
			for (const auto& t : r.tiles) {
				h.str(t.source).add(t.brightness).add(t.gamma).add(t.w).add(t.h).add(t.x).add(t.y);
				if (t.source.starts_with(kTemp)) {
					if (const auto* tr = rules_.find(t.source); tr && depth < kMaxDepth)
						key(h, *tr, pbr, depth + 1);
					continue;
				}
				for (bool normal : {false, true}) {
					const Source s = resolve(t.source, pbr, normal, rules_, assets_);
					h.str(s.path).add(s.path.empty() ? 0 : assets_.stamp(s.path));
				}
			}
		}

		// nullopt: a colour source is missing or unreadable (or the rule nests too deep).
		std::optional<render::Image> build(const TexGenRule& r, bool pbr, bool normal, int depth = 0)
		{
			double base = base_;
			if (const double big = std::max(r.width, r.height) * base; big > maxSize_)
				base *= maxSize_ / big;
			const uint32_t W = std::max(1u, static_cast<uint32_t>(std::lround(r.width * base)));
			const uint32_t H = std::max(1u, static_cast<uint32_t>(std::lround(r.height * base)));
			render::Image img(W, H);
			for (size_t i = 0; i < img.rgba.size(); i += 4) {
				const uint8_t fill[4] = {128, 128, normal ? uint8_t(255) : uint8_t(128), normal ? uint8_t(0) : uint8_t(255)};
				std::copy(fill, fill + 4, &img.rgba[i]);
			}
			for (const auto& t : r.tiles) {
				std::optional<render::Image> src;
				bool lift = false;
				if (t.source.starts_with(kTemp)) {
					const auto* tr = rules_.find(t.source);
					if (!tr || depth >= kMaxDepth)
						return std::nullopt;
					src = build(*tr, pbr, normal, depth + 1);
				} else {
					const Source s = resolve(t.source, pbr, normal, rules_, assets_);
					if (s.path.empty())
						continue;  // no normal map: flat
					if (const render::Image* f = file(s.path))
						src = *f;
					lift = s.pbr;
				}
				if (!src)
					return std::nullopt;
				const int px = static_cast<int>(std::lround(t.x * base)), py = static_cast<int>(std::lround(t.y * base));
				const uint32_t pw = std::max(1u, static_cast<uint32_t>(std::lround(t.w * base)));
				const uint32_t ph = std::max(1u, static_cast<uint32_t>(std::lround(t.h * base)));
				const render::Image tile = render::resample(*src, pw, ph);
				std::array<std::array<uint8_t, 256>, 3> lut{};
				for (int c = 0; c < 3; ++c)
					for (int v = 0; v < 256; ++v)
						lut[c][v] = normal ? static_cast<uint8_t>(v) : texGenTint(lift ? pbrLut_[v] : v, t.gamma[c], t.brightness);
				for (uint32_t y = 0; y < ph; ++y)
					for (uint32_t x = 0; x < pw; ++x) {
						const int dx = px + static_cast<int>(x), dy = py + static_cast<int>(y);
						if (dx < 0 || dy < 0 || dx >= static_cast<int>(W) || dy >= static_cast<int>(H))
							continue;
						const uint8_t* s = tile.at(x, y);
						uint8_t* d = img.at(dx, dy);
						for (int c = 0; c < 3; ++c)
							d[c] = lut[c][s[c]];
						d[3] = normal || r.alpha ? s[3] : 255;
					}
			}
			return img;
		}

	private:
		// Decoded source, halved down to the largest LOD size (sources are often 2K-4K).
		const render::Image* file(const std::string& path)
		{
			if (auto it = files_.find(path); it != files_.end())
				return it->second ? &*it->second : nullptr;
			if (files_.size() > 64)
				files_.clear();
			std::optional<render::Image> img;
			if (auto bytes = assets_.read(path))
				img = render::loadDds(*bytes);
			while (img && (img->width > maxSize_ || img->height > maxSize_))
				*img = render::halve(*img);
			auto& e = files_[path] = std::move(img);
			return e ? &*e : nullptr;
		}

		const TexGenRules& rules_;
		const vfs::AssetSource& assets_;
		uint32_t base_, maxSize_;
		std::array<uint8_t, 256> pbrLut_{};
		std::map<std::string, std::optional<render::Image>> files_;
	};
}

std::string texGenTexturePath(const TexGenTexture& t)
{
	const std::string rel = t.dest.starts_with(kTextures) ? t.dest.substr(kTextures.size()) : t.dest;
	return std::string(t.pbr ? "textures\\lodlite\\texgen\\pbr\\" : "textures\\lodlite\\texgen\\") + rel;
}

std::string texGenNormalPath(const TexGenTexture& t) { return normalOf(texGenTexturePath(t)); }

bool texGenBuildable(const TexGenRule& rule, const TexGenRules& rules, const vfs::AssetSource& assets)
{
	auto ok = [&](auto& self, const TexGenRule& r, int depth) -> bool {
		for (const auto& t : r.tiles)
			if (t.source.starts_with(kTemp)) {
				const auto* tr = rules.find(t.source);
				if (!tr || depth >= kMaxDepth || !self(self, *tr, depth + 1))
					return false;
			} else if (!assets.stamp(t.source) && !assets.stamp(pbrPath(t.source)))
				return false;
		return !r.tiles.empty();
	};
	return ok(ok, rule, 0);
}

namespace {
	struct TexGenManifest {
		std::string header;
		bool current = false;
		std::map<TexGenTexture, uint64_t> entries;
	};

	std::string texGenManifestHeader(const PbrLodTone& tone, uint32_t baseSize, uint32_t maxSize)
	{
		return std::format("texgen 2 base {} max {} tone {}", baseSize, maxSize, pbrLodToneTag(tone));
	}

	// Reads texgen.manifest even when its header is from an older format or another tone, so
	// previously stitched textures stay tracked and get refreshed instead of going stale.
	std::optional<TexGenManifest> readTexGenManifest(const fs::path& out, const std::string* expectedHeader = nullptr)
	{
		std::ifstream in(out / "lodlite" / "texgen.manifest");
		std::string line;
		if (!std::getline(in, line) || !line.starts_with("texgen "))
			return std::nullopt;
		TexGenManifest m;
		m.header = line;
		m.current = !expectedHeader || line == *expectedHeader;
		while (std::getline(in, line)) {
			std::istringstream s(line);
			uint64_t key = 0;
			int pbr = 0;
			std::string dest;
			if (s >> std::hex >> key >> std::dec >> pbr && std::getline(s >> std::ws, dest))
				m.entries[{dest, pbr != 0}] = key;
		}
		return m;
	}

	void writeTexGenManifest(const fs::path& out, const std::string& header, const std::map<TexGenTexture, uint64_t>& textures)
	{
		std::string text = header + "\n";
		for (auto& [t, k] : textures)
			std::format_to(std::back_inserter(text), "{:016x} {} {}\n", k, t.pbr ? 1 : 0, t.dest);
		replaceFile(out / "lodlite" / "texgen.manifest", text);
	}

}

bool texGenTexturesPresent(const fs::path& out, const PbrLodTone& tone, uint32_t baseSize, uint32_t maxSize)
{
	std::error_code ec;
	if (!fs::exists(out / "lodlite" / "texgen.manifest", ec))
		return true;
	const std::string header = texGenManifestHeader(tone, baseSize, maxSize);
	const auto m = readTexGenManifest(out, &header);
	return m && m->current && std::ranges::all_of(m->entries, [&](const auto& e) {
		return fs::exists(pathBelow(out, texGenTexturePath(e.first)), ec) && fs::exists(pathBelow(out, texGenNormalPath(e.first)), ec);
	});
}

TexGenTextureStats writeTexGenTextures(const std::set<TexGenTexture>& wanted, const TexGenRules& rules, const vfs::AssetSource& assets, const fs::path& out,
	render::Gpu* gpu, const PbrLodTone& tone, uint32_t baseSize, uint32_t maxSize)
{
	TexGenTextureStats st;
	const std::string header = texGenManifestHeader(tone, baseSize, maxSize);
	const auto parsed = readTexGenManifest(out, &header);
	const bool manifestCurrent = parsed && parsed->current;
	const auto& old = parsed ? parsed->entries : std::map<TexGenTexture, uint64_t>{};
	std::set<TexGenTexture> all = wanted;
	for (auto& [t, k] : old)
		all.insert(t);

	Builder b(rules, assets, tone, baseSize, maxSize);
	std::map<TexGenTexture, uint64_t> now;
	for (const auto& t : all) {
		const std::string lodPath = lower(texGenTexturePath(t));
		const fs::path color = pathBelow(out, texGenTexturePath(t)), normal = pathBelow(out, texGenNormalPath(t));
		std::error_code ec;
		const TexGenRule* rule = rules.find(t.dest);
		// Rule gone or failed: its files, if any, stay listed; a later run retries it, or
		// removeUnusedTexGenTextures deletes them once no chunk points at them.
		auto keepOld = [&] {
			if (auto o = old.find(t); o != old.end()) {
				now.insert(*o);
				if (fs::exists(color, ec) && fs::exists(normal, ec))
					st.ready.insert(lodPath);
			}
		};
		if (!rule) {
			keepOld();
			continue;
		}
		Fnv h;
		b.key(h, *rule, t.pbr);
		if (manifestCurrent) {
			if (auto o = old.find(t); o != old.end() && o->second == h.h && fs::exists(color, ec) && fs::exists(normal, ec)) {
				now[t] = h.h;
				st.ready.insert(lodPath);
				++st.unchanged;
				continue;
			}
		}
		auto c = b.build(*rule, t.pbr, false);
		auto n = c ? b.build(*rule, t.pbr, true) : std::nullopt;
		if (!c || !n) {
			++st.failed;
			st.failedPaths.push_back(t.dest);
			keepOld();
			continue;
		}
		fs::create_directories(color.parent_path());
		render::saveDds(*c, color, {render::DdsFormat::BC7, rule->alpha ? 0.5f : 0.0f}, gpu);
		render::saveDds(*n, normal, {render::DdsFormat::BC7}, gpu);
		now[t] = h.h;
		st.ready.insert(lodPath);
		++st.written;
	}
	writeTexGenManifest(out, header, now);
	return st;
}

size_t removeUnusedTexGenTextures(const fs::path& out, const std::set<std::string>& inUse)
{
	auto m = readTexGenManifest(out);
	if (!m)
		return 0;
	const size_t n = std::erase_if(m->entries, [&](const auto& e) {
		if (inUse.contains(lower(texGenTexturePath(e.first))))
			return false;
		std::error_code ec;
		fs::remove(pathBelow(out, texGenNormalPath(e.first)), ec);
		fs::remove(pathBelow(out, texGenTexturePath(e.first)), ec);
		return true;
	});
	if (n)
		writeTexGenManifest(out, m->header, m->entries);
	return n;
}

}
