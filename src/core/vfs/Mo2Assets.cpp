#include "vfs/Mo2Assets.h"
#include "util/Files.h"
#include "util/Parallel.h"
#include "util/Text.h"

#include "util/Hash.h"

#include <algorithm>
#include <execution>
#include <format>
#include <unordered_set>

namespace lodlite::vfs {

namespace fs = std::filesystem;

namespace {
	void lowerFrom(std::string& s, size_t from)
	{
		for (size_t i = from; i < s.size(); ++i)
			s[i] = lowerChar(s[i]);
	}

	int64_t writeTime(const fs::file_time_type& t) { return static_cast<int64_t>(t.time_since_epoch().count()); }


	// Stamps leave out where a file lives (the instance path as typed, the mod folder), so the
	// same file seen through another path, or through MO2's virtual Data folder from the game,
	// keeps its stamp. Two different copies of one Data path with the same size and the same
	// write time to 100 ns do not happen in practice.
	uint64_t archiveStamp(const fs::path& p)
	{
		std::error_code ec;
		std::string name = fromU8(p.filename().u8string());
		lowerFrom(name, 0);
		return Fnv{}.str(name).add(static_cast<uint64_t>(fs::file_size(p, ec))).add(writeTime(fs::last_write_time(p, ec))).h;
	}

	struct Found {
		std::string path;
		uint64_t size;
		int64_t time;
	};

	// Every file below dir; rel: dir's normalized path in the search folder, with a trailing separator.
	void walk(const fs::path& dir, const std::string& rel, std::vector<Found>& out)
	{
		std::error_code ec;
		for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
			std::string path = rel + fromU8(it->path().filename().u8string());
			lowerFrom(path, rel.size());
			std::error_code e2;
			if (it->is_directory(e2))
				walk(it->path(), path + '\\', out);
			else if (it->is_regular_file(e2))
				out.push_back({std::move(path), static_cast<uint64_t>(it->file_size(e2)), writeTime(it->last_write_time(e2))});
		}
	}

	std::string folderPrefix(std::string_view folder)
	{
		std::string p = normalizePath(folder);
		if (!p.empty() && !p.ends_with('\\'))
			p += '\\';
		return p;
	}
}

std::string normalizePath(std::string_view path)
{
	std::string r = lowerPath(path);
	while (r.starts_with('\\'))
		r.erase(0, 1);
	if (r.starts_with("data\\"))
		r.erase(0, 5);
	return r;
}

Mo2Assets::Mo2Assets(const Mo2Instance& mo2, const std::vector<std::string>& pluginsInOrder, std::vector<std::string>* problems) : mo2_(mo2)
{
	const auto& roots = mo2.searchOrder();
	std::vector<std::vector<Found>> found(roots.size());
	parallelFor(roots.size(), 0, [&](size_t i) { walk(roots[i], {}, found[i]); });
	size_t total = 0;
	for (auto& f : found)
		total += f.size();
	loose_.reserve(total);
	for (size_t i = 0; i < found.size(); ++i)
		for (auto& f : found[i])
			if (f.path != "meta.ini")  // MO2's own file in each mod folder, not part of Data
				loose_.push_back({std::move(f.path), static_cast<uint32_t>(i), f.size, f.time});
	std::sort(std::execution::par, loose_.begin(), loose_.end(),
		[](const Loose& a, const Loose& b) { return std::tie(a.path, a.folder) < std::tie(b.path, b.folder); });

	std::vector<std::string> names = mo2.iniArchives();
	for (auto& p : pluginsInOrder) {
		const std::string stem = pathU8(u8path(p).stem());
		names.push_back(stem + ".bsa");
		names.push_back(stem + " - Textures.bsa");
	}
	std::unordered_set<std::string> seen;
	for (auto& n : names) {
		if (!seen.insert(normalizePath(n)).second)
			continue;
		auto path = mo2.resolve(n);
		if (!path)
			continue;
		if (auto bsa = Bsa::open(*path)) {
			archives_.push_back(std::move(*bsa));
			archiveStamps_.push_back(archiveStamp(*path));
			const auto& folders = mo2.searchOrder();
			archiveFolders_.push_back(static_cast<size_t>(std::ranges::find(folders, path->parent_path()) - folders.begin()));
		}
		else if (problems)
			problems->push_back(std::format("cannot read archive {}", n));
	}
}

std::vector<Mo2Assets::Loose>::const_iterator Mo2Assets::looseBelow(const std::string& prefix) const
{
	return std::ranges::lower_bound(loose_, prefix, {}, &Loose::path);
}

std::span<const Mo2Assets::Loose> Mo2Assets::looseCopies(const std::string& normalized) const
{
	auto lo = looseBelow(normalized), hi = lo;
	while (hi != loose_.end() && hi->path == normalized)
		++hi;
	return {lo, hi};
}

fs::path Mo2Assets::fullPath(const Loose& l) const
{
	return pathBelow(mo2_.searchOrder()[l.folder], l.path);
}

const Bsa* Mo2Assets::archiveOwner(const std::string& normalized) const
{
	for (auto it = archives_.rbegin(); it != archives_.rend(); ++it)
		if (it->contains(normalized))
			return &*it;
	return nullptr;
}

std::optional<std::vector<uint8_t>> Mo2Assets::read(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	if (const auto c = looseCopies(n); !c.empty()) {
		return readFile(fullPath(c.front()));
	}
	if (auto* a = archiveOwner(n))
		return a->read(n);
	return std::nullopt;
}

void Mo2Assets::listFiles(std::string_view folder, const std::function<void(const std::string&)>& fn) const
{
	const std::string prefix = folderPrefix(folder);
	const std::string* last = nullptr;
	for (auto it = looseBelow(prefix); it != loose_.end() && it->path.starts_with(prefix); ++it)
		if (!last || *last != it->path) {
			last = &it->path;
			fn(it->path);
		}
	std::unordered_set<std::string> seen;
	for (auto& a : archives_)
		a.forEachName([&](const std::string& n) {
			if (n.starts_with(prefix) && looseCopies(n).empty() && seen.insert(n).second)
				fn(n);
		});
}

std::string Mo2Assets::origin(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	if (const auto c = looseCopies(n); !c.empty())
		return fromU8(mo2_.searchOrder()[c.front().folder].filename().u8string());
	if (auto* a = archiveOwner(n))
		return a->name();
	return {};
}

std::string Mo2Assets::fileName(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	const std::string name = AssetSource::fileName(n);
	if (const auto c = looseCopies(n); !c.empty()) {  // (an archive keeps lower-case names only)
		std::error_code ec;
		for (fs::directory_iterator it(fullPath(c.front()).parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
			std::string onDisk = fromU8(it->path().filename().u8string()), low = onDisk;
			lowerFrom(low, 0);
			if (low == name)
				return onDisk;
		}
	}
	return name;
}

uint64_t Mo2Assets::stamp(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	if (const auto c = looseCopies(n); !c.empty())
		return Fnv{}.str(n).add(c.front().size).add(c.front().time).h;
	if (auto* a = archiveOwner(n))
		return Fnv{}.add(archiveStamps_[static_cast<size_t>(a - archives_.data())]).str(n).h;
	return 0;
}

uint32_t Mo2Assets::priority(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	if (const auto c = looseCopies(n); !c.empty())
		return c.front().folder;
	if (auto* a = archiveOwner(n))  // below every loose folder; later archives win
		return static_cast<uint32_t>(mo2_.searchOrder().size() + (archives_.size() - 1 - static_cast<size_t>(a - archives_.data())));
	return UINT32_MAX;
}

std::optional<AssetSource::Mod> Mo2Assets::mod(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	size_t folder = SIZE_MAX;
	if (const auto c = looseCopies(n); !c.empty())
		folder = c.front().folder;
	else if (auto* a = archiveOwner(n))
		folder = archiveFolders_[static_cast<size_t>(a - archives_.data())];
	const auto& order = mo2_.searchOrder();
	if (folder == 0 || folder + 1 >= order.size())  // overwrite, Data, nowhere
		return std::nullopt;
	return Mod{fromU8(order[folder].filename().u8string()), static_cast<uint32_t>(folder - 1)};
}

uint64_t Mo2Assets::copiesStamp(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	Fnv h;
	h.str(n);
	bool any = false;
	for (const auto& l : looseCopies(n)) {
		h.add(l.folder).add(l.size).add(l.time);
		any = true;
	}
	for (size_t i = 0; i < archives_.size(); ++i)
		if (archives_[i].contains(n)) {
			h.add(archiveStamps_[i]);
			any = true;
		}
	return any ? h.h : 0;
}

void Mo2Assets::forEachCopy(std::string_view dataPath, const std::function<void(const std::vector<uint8_t>&)>& fn) const
{
	const std::string n = normalizePath(dataPath);
	for (const auto& l : looseCopies(n)) {
		fn(readFile(fullPath(l)));
	}
	for (auto it = archives_.rbegin(); it != archives_.rend(); ++it)
		if (it->contains(n))
			if (auto b = it->read(n))
				fn(*b);
}

uint64_t Mo2Assets::fingerprint(const std::vector<std::string>& folders, const std::vector<std::string>& except) const
{
	std::vector<std::string> skip;
	for (auto& e : except)
		skip.push_back(folderPrefix(e));
	Fnv h;
	for (auto& f : folders) {
		const std::string prefix = folderPrefix(f);
		h.str(prefix);
		const std::string* last = nullptr;
		uint64_t rank = 0;  // 0: the winner, then the copies it overrides
		for (auto it = looseBelow(prefix); it != loose_.end() && it->path.starts_with(prefix); ++it) {
			if (std::ranges::any_of(skip, [&](const std::string& s) { return it->path.starts_with(s); }))
				continue;
			rank = last && *last == it->path ? rank + 1 : 0;
			last = &it->path;
			h.str(it->path).add(rank).add(it->size).add(it->time);
		}
	}
	for (uint64_t s : archiveStamps_)
		h.add(s);
	return h.h;
}

uint64_t Mo2Assets::lodDiscoveryFingerprint() const
{
	Fnv h;
	h.add(uint64_t{1});  // discovery filter version
	auto hashRange = [&](std::string_view prefix, auto&& keep) {
		const std::string p = folderPrefix(prefix);
		h.str(p);
		const std::string* last = nullptr;
		uint64_t rank = 0;
		for (auto it = looseBelow(p); it != loose_.end() && it->path.starts_with(p); ++it) {
			if (!keep(it->path))
				continue;
			rank = last && *last == it->path ? rank + 1 : 0;
			last = &it->path;
			h.str(it->path).add(rank).add(it->size).add(it->time);
		}
	};
	hashRange("dyndolod", [](const std::string&) { return true; });
	hashRange("lodsettings", [](const std::string&) { return true; });
	hashRange("meshes", [](const std::string& p) {
		if (p.starts_with("meshes\\terrain\\") || p.starts_with("meshes\\lodlite\\"))
			return false;
		if (!p.ends_with(".nif"))
			return false;
		if (p.starts_with("meshes\\dyndolod\\"))
			return true;
		const size_t slash = p.find_last_of('\\');
		const std::string_view name = slash == std::string::npos ? std::string_view(p) : std::string_view(p).substr(slash + 1);
		return name.find("_lod") != std::string_view::npos;
	});
	hashRange("textures", [](const std::string& p) {
		if (p.starts_with("textures\\lodlite\\") || p.starts_with("textures\\terrain\\"))
			return false;
		return p.ends_with(".dds") && (p.starts_with("textures\\lod\\") || p.ends_with("noalpha.dds"));
	});
	for (uint64_t s : archiveStamps_)
		h.add(s);
	return h.h;
}

}
