#include "ObjectAtlas.h"
#include "LodMaterials.h"
#include "util/Files.h"
#include "util/Parallel.h"
#include "util/Text.h"

#include "ImageIo.h"
#include "ImageOps.h"
#include "util/Hash.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <random>
#include <sstream>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	constexpr std::string_view kStateHeader = "lodlite atlas 1";
	constexpr std::string_view kOwnTextures = "textures\\lodlite\\";  // written to the output, not in the asset index


	uint64_t newGeneration()
	{
		Fnv h;
		h.add(std::chrono::system_clock::now().time_since_epoch().count()).add(std::random_device{}());
		return h.h ? h.h : 1;
	}

	std::string configLine(const ObjectAtlasConfig& c)
	{
		return std::format("{} page {} lod {} full {} min {}", kStateHeader, c.page, c.maxLodTile, c.maxFullTile, c.minTile);
	}

	struct State {
		uint64_t generation = 0;
		uint32_t next = 1;
		std::vector<bool> pageAlpha;
		std::vector<AtlasSlot> slots;
	};

	// header: the exact first line wanted, or empty for any state of this format.
	std::optional<State> readState(const fs::path& f, const std::string& header)
	{
		std::ifstream in(f);
		std::string line;
		if (!std::getline(in, line) || !(header.empty() ? line.starts_with(kStateHeader) : line == header))
			return std::nullopt;
		State st;
		while (std::getline(in, line)) {
			std::vector<std::string> fields;
			for (size_t a = 0;;) {
				const size_t b = line.find('\t', a);
				fields.push_back(line.substr(a, b - a));
				if (b == std::string::npos)
					break;
				a = b + 1;
			}
			std::istringstream s(fields[0]);
			std::string tag;
			s >> tag;
			if (tag == "generation")
				s >> std::hex >> st.generation;
			else if (tag == "next")
				s >> st.next;
			else if (tag == "page") {
				uint32_t i = 0;
				int alpha = 0;
				if (s >> i >> alpha) {
					if (i >= st.pageAlpha.size())
						st.pageAlpha.resize(i + 1);
					st.pageAlpha[i] = alpha != 0;
				}
			}
			else if (tag == "slot" && fields.size() == 3) {
				AtlasSlot sl;
				int alpha = 0;
				if (s >> sl.id >> sl.page >> sl.x >> sl.y >> sl.side >> sl.width >> sl.height >> std::hex >> sl.stamp >> std::dec >> alpha) {
					sl.key = {fields[1], fields[2], alpha != 0};
					st.slots.push_back(std::move(sl));
				}
			}
		}
		if (!st.generation)
			return std::nullopt;
		return st;
	}

	std::string pagePath(std::string_view world, uint32_t page, bool normal)
	{
		return std::format("textures\\lodlite\\atlas\\{}.{}{}.dds", vfs::normalizePath(world), page, normal ? "_n" : "");
	}

	constexpr std::array<uint8_t, 4> kGrey{128, 128, 128, 255};
}

std::string objectAtlasStatePath(std::string_view world) { return std::format("lodlite\\{}.atlas", vfs::normalizePath(world)); }

AtlasKey atlasKey(const nif::Material& m, bool alphaTested) { return {texturesPath(m.textures[0]), texturesPath(m.textures[1]), alphaTested}; }

std::optional<std::array<float, 2>> atlasUvShift(const nif::Mesh& m)
{
	if (m.uvs.empty() || m.material.textures[0].empty())
		return std::nullopt;
	std::array<float, 2> lo{FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX};
	for (auto& uv : m.uvs)
		for (int c = 0; c < 2; ++c) {
			const float v = uv[c] * m.material.uvScale[c] + m.material.uvOffset[c];
			if (!std::isfinite(v))
				return std::nullopt;
			lo[c] = std::min(lo[c], v);
			hi[c] = std::max(hi[c], v);
		}
	std::array<float, 2> shift{};
	for (int c = 0; c < 2; ++c) {
		shift[c] = std::floor(lo[c] + kAtlasUvSlack);
		if (lo[c] < shift[c] - kAtlasUvSlack || hi[c] > shift[c] + 1 + kAtlasUvSlack)
			return std::nullopt;
	}
	return shift;
}

ObjectAtlas::ObjectAtlas(fs::path out, std::string world, const ObjectAtlasConfig& cfg, const vfs::AssetSource& assets)
	: out_(std::move(out)), world_(std::move(world)), cfg_(cfg), assets_(assets)
{
	if (auto st = readState(pathBelow(out_, objectAtlasStatePath(world_)), configLine(cfg_))) {
		generation_ = st->generation;
		next_ = st->next;
		pages_.resize(st->pageAlpha.size());
		for (size_t i = 0; i < pages_.size(); ++i)
			pages_[i].alpha = st->pageAlpha[i];
		for (auto& sl : st->slots) {
			if (sl.page >= pages_.size())
				pages_.resize(sl.page + 1);
			pages_[sl.page].slots.push_back(sl.id);
			byKey_[sl.key] = sl.id;
			next_ = std::max(next_, sl.id + 1);
			slots_.emplace(sl.id, std::move(sl));
		}
		return;
	}
	generation_ = newGeneration();
	std::error_code ec;
	// <world>.<page>[_n].dds only: <world>.<season>.<page>.dds are another atlas's (Seasons of Skyrim).
	const std::string prefix = lower(vfs::normalizePath(world_)) + ".";
	for (auto& e : fs::directory_iterator(pathBelow(out_, "textures\\lodlite\\atlas"), ec))
		if (const std::string name = lower(pathU8(e.path().filename()));
			name.starts_with(prefix) && name.size() > prefix.size() && std::isdigit(static_cast<unsigned char>(name[prefix.size()])))
			fs::remove(e.path(), ec);
}

const AtlasKey* ObjectAtlas::keyOf(uint32_t id) const
{
	const auto it = slots_.find(id);
	return it == slots_.end() ? nullptr : &it->second.key;
}

const AtlasSlot* ObjectAtlas::find(const AtlasKey& key) const
{
	const auto it = byKey_.find(key);
	return it == byKey_.end() ? nullptr : &slots_.at(it->second);
}

std::array<float, 2> ObjectAtlas::map(const AtlasSlot& s, std::array<float, 2> uv) const
{
	const float g = static_cast<float>(gutter(s.side)), inner = static_cast<float>(s.side) - 2 * g, page = static_cast<float>(cfg_.page);
	return {(s.x + g + std::clamp(uv[0], 0.0f, 1.0f) * inner) / page, (s.y + g + std::clamp(uv[1], 0.0f, 1.0f) * inner) / page};
}

std::string ObjectAtlas::diffusePath(uint32_t page) const { return pagePath(world_, page, false); }
std::string ObjectAtlas::normalPath(uint32_t page) const { return pagePath(world_, page, true); }

uint32_t ObjectAtlas::wantedSide(const AtlasKey& k, uint32_t width, uint32_t height) const
{
	const uint32_t cap = std::min(cfg_.page, isLodTexture(k.diffuse) ? cfg_.maxLodTile : cfg_.maxFullTile);
	return std::clamp(std::bit_ceil(std::max(width, height)), std::min(cfg_.minTile, cap), cap);
}

std::optional<std::vector<uint8_t>> ObjectAtlas::read(const std::string& dataPath) const
{
	if (!dataPath.starts_with(kOwnTextures))
		return assets_.read(dataPath);
	return readBytes(pathBelow(out_, dataPath));
}

uint64_t ObjectAtlas::stamp(const AtlasKey& k) const
{
	auto one = [&](const std::string& p) -> uint64_t {
		if (p.empty())
			return 0;
		if (!p.starts_with(kOwnTextures))
			return assets_.stamp(p);
		std::error_code ec;
		const fs::path f = pathBelow(out_, p);
		const auto t = fs::last_write_time(f, ec);
		if (ec)
			return 0;
		return Fnv{}.add(t.time_since_epoch().count()).add(fs::file_size(f, ec)).h;
	};
	return Fnv{}.add(one(k.diffuse)).add(one(k.normal)).h;
}

std::optional<std::array<uint32_t, 2>> ObjectAtlas::sourceSize(const AtlasKey& k) const
{
	const auto bytes = read(k.diffuse);
	return bytes ? render::ddsSize(*bytes) : std::nullopt;
}

std::optional<std::array<uint32_t, 2>> ObjectAtlas::freeBlock(const Page& page, uint32_t x, uint32_t y, uint32_t size, uint32_t side) const
{
	bool partly = false;
	for (uint32_t id : page.slots) {
		const AtlasSlot& s = slots_.at(id);
		if (s.x >= x + size || x >= s.x + s.side || s.y >= y + size || y >= s.y + s.side)
			continue;
		if (s.side >= size)
			return std::nullopt;  // the block is inside a slot (aligned powers of two nest)
		partly = true;
	}
	if (!partly)
		return std::array{x, y};
	if (size == side)
		return std::nullopt;
	const uint32_t h = size / 2;
	for (auto [dx, dy] : {std::pair{0u, 0u}, {h, 0u}, {0u, h}, {h, h}})
		if (auto r = freeBlock(page, x + dx, y + dy, h, side))
			return r;
	return std::nullopt;
}

void ObjectAtlas::place(AtlasSlot& s)
{
	for (uint32_t p = 0; p < pages_.size(); ++p) {
		Page& page = pages_[p];
		if (!page.slots.empty() && page.alpha != s.key.alpha)
			continue;
		if (auto at = freeBlock(page, 0, 0, cfg_.page, s.side)) {
			page.alpha = s.key.alpha;
			s.page = p;
			s.x = (*at)[0];
			s.y = (*at)[1];
			return;
		}
	}
	Page fresh;
	fresh.alpha = s.key.alpha;
	pages_.push_back(std::move(fresh));
	s.page = static_cast<uint32_t>(pages_.size() - 1);
	s.x = s.y = 0;
}

void ObjectAtlas::release(uint32_t id)
{
	const auto it = slots_.find(id);
	auto& ids = pages_[it->second.page].slots;
	ids.erase(std::ranges::find(ids, id));
	byKey_.erase(it->second.key);
	slots_.erase(it);
}

std::set<uint32_t> ObjectAtlas::update(const std::set<AtlasKey>& used)
{
	stats_ = {};
	std::set<uint32_t> gone;
	std::vector<uint32_t> unused;
	for (auto& [id, s] : slots_)
		if (!used.contains(s.key))
			unused.push_back(id);
	for (uint32_t id : unused) {
		release(id);
		gone.insert(id);
		++stats_.freed;
	}

	struct Fresh {
		AtlasKey key;
		std::array<uint32_t, 2> size;
		uint32_t side;
		uint64_t stamp;
		bool moved;
	};
	std::vector<Fresh> fresh;
	auto unavailable = [&](const AtlasKey& k) {
		++stats_.unavailable;
		if (stats_.unavailablePaths.size() < 8)
			stats_.unavailablePaths.push_back(k.diffuse);
	};
	for (const auto& k : used) {
		const uint64_t now = stamp(k);
		const auto b = byKey_.find(k);
		if (b != byKey_.end() && slots_.at(b->second).stamp == now)
			continue;
		const auto size = sourceSize(k);
		if (b == byKey_.end()) {
			if (size)
				fresh.push_back({k, *size, wantedSide(k, (*size)[0], (*size)[1]), now, false});
			else
				unavailable(k);
			continue;
		}
		// Placed earlier, its source changed since.
		AtlasSlot& s = slots_.at(b->second);
		if (size && wantedSide(k, (*size)[0], (*size)[1]) == s.side) {
			s.stamp = now;
			s.width = (*size)[0];
			s.height = (*size)[1];
			pages_[s.page].dirty = true;
			++stats_.repainted;
			continue;
		}
		gone.insert(s.id);
		release(s.id);
		if (size)
			fresh.push_back({k, *size, wantedSide(k, (*size)[0], (*size)[1]), now, true});
		else
			unavailable(k);
	}
	// Largest first: smaller slots fill the gaps they leave.
	std::ranges::sort(fresh, [](const Fresh& a, const Fresh& b) { return a.side != b.side ? a.side > b.side : a.key < b.key; });
	for (auto& f : fresh) {
		AtlasSlot s;
		s.id = next_++;
		s.side = f.side;
		s.width = f.size[0];
		s.height = f.size[1];
		s.stamp = f.stamp;
		s.key = f.key;
		place(s);
		pages_[s.page].slots.push_back(s.id);
		pages_[s.page].dirty = true;
		byKey_[s.key] = s.id;
		slots_.emplace(s.id, std::move(s));
		++(f.moved ? stats_.moved : stats_.added);
	}
	stats_.slots = slots_.size();
	for (auto& p : pages_)
		stats_.pages += !p.slots.empty();
	for (auto& [id, s] : slots_)
		stats_.usedPixels += uint64_t(s.side) * s.side;
	return gone;
}

bool ObjectAtlas::paint(const AtlasSlot& s, render::Image& color, render::Image& normal) const
{
	const uint32_t g = gutter(s.side), inner = s.side - 2 * g;
	auto load = [&](const std::string& path) -> std::optional<render::Image> {
		if (path.empty())
			return std::nullopt;
		const auto bytes = read(path);
		auto img = bytes ? render::loadDds(*bytes, inner) : std::nullopt;
		if (!img)
			return std::nullopt;
		return render::resample(*img, inner, inner, render::Edge::Wrap);
	};
	// Slot pixel (x, y) shows tile texel ((x - g) mod inner, (y - g) mod inner): the gutter repeats the far edge.
	auto blit = [&](render::Image& page, const render::Image& tile, bool opaque) {
		for (uint32_t y = 0; y < s.side; ++y) {
			const uint32_t ty = (y + inner - g) % inner;
			for (uint32_t x = 0; x < s.side; ++x) {
				uint8_t* d = page.at(s.x + x, s.y + y);
				std::memcpy(d, tile.at((x + inner - g) % inner, ty), 4);
				if (opaque)
					d[3] = 255;
			}
		}
	};
	const auto diffuse = load(s.key.diffuse);
	if (diffuse)
		blit(color, *diffuse, !s.key.alpha);
	else
		render::fillRect(color, s.x, s.y, s.side, kGrey);
	if (const auto n = load(s.key.normal))
		blit(normal, *n, false);
	else
		render::fillRect(normal, s.x, s.y, s.side, kFlatNormal);
	return diffuse.has_value();
}

void ObjectAtlas::write(render::Gpu* gpu, unsigned threads)
{
	std::error_code ec;
	for (uint32_t p = 0; p < pages_.size(); ++p) {
		Page& page = pages_[p];
		const fs::path d = pathBelow(out_, diffusePath(p)), n = pathBelow(out_, normalPath(p));
		if (page.slots.empty()) {
			const bool removed = fs::remove(d, ec);
			if (fs::remove(n, ec) || removed)
				++stats_.pagesRemoved;
			continue;
		}
		if (!page.dirty && fs::exists(d, ec) && fs::exists(n, ec))
			continue;
		render::Image color(cfg_.page, cfg_.page), normal(cfg_.page, cfg_.page);
		render::fillRect(color, 0, 0, cfg_.page, {128, 128, 128, static_cast<uint8_t>(page.alpha ? 0 : 255)});
		render::fillRect(normal, 0, 0, cfg_.page, kFlatNormal);
		std::atomic<size_t> failed{0};
		const unsigned paintThreads = std::min(threadCount(threads), 8u);
		parallelFor(page.slots.size(), paintThreads, [&](size_t k) {
			if (!paint(slots_.at(page.slots[k]), color, normal))
				++failed;
		});
		stats_.failedSources += failed;
		fs::create_directories(d.parent_path());
		render::saveDds(color, d, {render::DdsFormat::BC7, page.alpha ? 0.5f : 0.0f}, gpu);
		render::saveDds(normal, n, {render::DdsFormat::BC7}, gpu);
		page.dirty = false;
		++stats_.pagesWritten;
	}
	while (!pages_.empty() && pages_.back().slots.empty())
		pages_.pop_back();
	save();
}

void ObjectAtlas::save() const
{
	std::string text = configLine(cfg_) + "\n" + std::format("generation {:016x}\nnext {}\n", generation_, next_);
	for (size_t p = 0; p < pages_.size(); ++p)
		text += std::format("page {} {}\n", p, pages_[p].alpha ? 1 : 0);
	for (auto& [id, s] : slots_)
		std::format_to(std::back_inserter(text), "slot {} {} {} {} {} {} {} {:016x} {}\t{}\t{}\n", id, s.page, s.x, s.y, s.side, s.width, s.height, s.stamp, s.key.alpha ? 1 : 0,
			s.key.diffuse, s.key.normal);
	replaceFile(pathBelow(out_, objectAtlasStatePath(world_)), text);
}

bool ObjectAtlas::present(const fs::path& out, std::string_view world)
{
	const auto st = readState(pathBelow(out, objectAtlasStatePath(world)), {});
	if (!st)
		return true;
	std::set<uint32_t> pages;
	for (auto& s : st->slots)
		pages.insert(s.page);
	std::error_code ec;
	for (uint32_t p : pages)
		if (!fs::exists(pathBelow(out, pagePath(world, p, false)), ec) || !fs::exists(pathBelow(out, pagePath(world, p, true)), ec))
			return false;
	return true;
}

}
