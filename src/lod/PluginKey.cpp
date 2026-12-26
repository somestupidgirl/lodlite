#include "PluginKey.h"

#include "esp/Format.h"
#include "esp/Plugin.h"
#include "util/Files.h"
#include "util/Hash.h"
#include "util/MappedFile.h"
#include "util/Parallel.h"
#include "util/Text.h"
#include "world/Builder.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace lodlite::lod {

namespace fs = std::filesystem;

namespace {
	constexpr std::string_view kPluginCacheHeader = "plugins 1";
	constexpr uint64_t kPluginKeyVersion = 1;

	fs::path pluginHashesPath(const fs::path& out)
	{
		return pathBelow(out, "lodlite\\plugins.hashes");
	}

	bool isDirectLodGroup(esp::Sig label)
	{
		using esp::sig;
		switch (label) {
		case sig("WRLD"):
		case sig("STAT"):
		case sig("MSTT"):
		case sig("TREE"):
		case sig("ACTI"):
		case sig("FURN"):
		case sig("DOOR"):
		case sig("CONT"):
		case sig("FLOR"):
		case sig("LIGH"):
		case sig("MATO"):
		case sig("LTEX"):
		case sig("LCTN"):
			return true;
		default:
			return false;
		}
	}

	// Same QUST VMAD object-ref extraction as world::Builder (returns raw local FormIDs).
	void extractQustVmadObjectRefs(std::span<const uint8_t> f, std::vector<uint32_t>& out)
	{
		using esp::rd;
		size_t o = 0;
		auto need = [&](size_t n) { return o + n <= f.size(); };
		auto readU8 = [&]() -> uint8_t { return f[o++]; };
		auto readU16 = [&]() -> uint16_t { uint16_t v = rd<uint16_t>(f, o); o += 2; return v; };
		auto readU32 = [&]() -> uint32_t { uint32_t v = rd<uint32_t>(f, o); o += 4; return v; };
		auto skipWStr = [&]() -> bool {
			if (!need(2)) return false;
			const uint16_t len = readU16();
			if (!need(len)) return false;
			o += len;
			return true;
		};
		auto readObjForm = [&](uint16_t objFormat) -> bool {
			if (!need(8)) return false;
			uint32_t formId = 0;
			if (objFormat == 2) {
				o += 4;
				formId = readU32();
			} else {
				formId = readU32();
				o += 4;
			}
			if (formId)
				out.push_back(formId);
			return true;
		};

		if (!need(6))
			return;
		const uint16_t version = readU16();
		const uint16_t objFormat = readU16();
		const uint16_t scriptCount = readU16();
		if (version < 4 || version > 6 || (objFormat != 1 && objFormat != 2))
			return;

		for (uint16_t s = 0; s < scriptCount; ++s) {
			if (!skipWStr())
				return;
			if (version >= 4) {
				if (!need(1)) return;
				++o;
			}
			if (!need(2))
				return;
			const uint16_t propCount = readU16();
			for (uint16_t p = 0; p < propCount; ++p) {
				if (!skipWStr() || !need(2))
					return;
				const uint8_t type = readU8();
				++o;
				switch (type) {
				case 1:
					if (!readObjForm(objFormat)) return;
					break;
				case 2:
					if (!skipWStr()) return;
					break;
				case 3:
				case 4:
					if (!need(4)) return;
					o += 4;
					break;
				case 5:
					if (!need(1)) return;
					o += 1;
					break;
				case 11: {
					if (!need(4)) return;
					const uint32_t n = readU32();
					for (uint32_t i = 0; i < n; ++i)
						if (!readObjForm(objFormat)) return;
					break;
				}
				case 12: {
					if (!need(4)) return;
					const uint32_t n = readU32();
					for (uint32_t i = 0; i < n; ++i)
						if (!skipWStr()) return;
					break;
				}
				case 13:
				case 14: {
					if (!need(4)) return;
					const uint32_t n = readU32();
					if (!need(size_t(n) * 4)) return;
					o += size_t(n) * 4;
					break;
				}
				case 15: {
					if (!need(4)) return;
					const uint32_t n = readU32();
					if (!need(n)) return;
					o += n;
					break;
				}
				default:
					return;
				}
			}
		}
	}

	template <class Fn>
	void walkRawGroupRecords(std::span<const uint8_t> b, size_t begin, size_t end, Fn&& fn)
	{
		using namespace esp;
		size_t off = begin;
		while (off + kHeaderSize <= end) {
			const Sig t = rd<Sig>(b, off);
			const uint32_t size = rd<uint32_t>(b, off + 4);
			if (t == sig("GRUP")) {
				if (size < kHeaderSize || off + size > end)
					return;
				walkRawGroupRecords(b, off + kHeaderSize, off + size, fn);
				off += size;
			} else {
				if (off + kHeaderSize + size > end)
					return;
				fn(RecordView{t, rd<uint32_t>(b, off + 8), rd<uint32_t>(b, off + 12), b.subspan(off + kHeaderSize, size)});
				off += kHeaderSize + size;
			}
		}
	}

	PluginFileHash scanPlugin(const std::string& name, const fs::path& path, uint64_t stamp)
	{
		using namespace esp;
		PluginFileHash out{name, stamp};
		MappedFile file(path);
		if (!file.ok()) {
			// Unreadable plugin: fall back to stamp so changes are never silently ignored.
			out.directHash = Fnv{}.add(kPluginKeyVersion).str(lower(name)).add(stamp).h | 1;
			return out;
		}
		const auto b = file.bytes();
		if (b.size() < kHeaderSize || rd<Sig>(b, 0) != sig("TES4")) {
			out.directHash = Fnv{}.add(kPluginKeyVersion).str(lower(name)).add(stamp).h | 1;
			return out;
		}
		const uint32_t hdrSize = rd<uint32_t>(b, 4);
		const uint32_t hdrFlags = rd<uint32_t>(b, 8);
		if (kHeaderSize + hdrSize > b.size()) {
			out.directHash = Fnv{}.add(kPluginKeyVersion).str(lower(name)).add(stamp).h | 1;
			return out;
		}

		bool isMaster = (hdrFlags & RecFlag::Master) != 0;
		bool isLight = (hdrFlags & RecFlag::Light) != 0;
		const std::string ext = lower(pathU8(path.extension()));
		if (ext == ".esl") {
			isLight = true;
			isMaster = true;
		} else if (ext == ".esm") {
			isMaster = true;
		}
		forEachField(b.subspan(kHeaderSize, hdrSize), [&](Sig t, std::span<const uint8_t> f) {
			if (t == sig("MAST"))
				out.masters.emplace_back(zstr(f));
		});

		Fnv directH, allTxstH;
		bool hasDirect = false, hasTxst = false;
		const size_t masterCount = out.masters.size();

		size_t off = kHeaderSize + hdrSize;
		while (off + kHeaderSize <= b.size()) {
			const Sig t = rd<Sig>(b, off);
			const uint32_t size = rd<uint32_t>(b, off + 4);
			if (t != sig("GRUP")) {
				off += kHeaderSize + size;
				continue;
			}
			if (size < kHeaderSize || off + size > b.size())
				break;
			const Sig label = rd<Sig>(b, off + 8);
			if (isDirectLodGroup(label)) {
				hasDirect = true;
				directH.add(label).add(size).bytes(b.data() + off, size);
			} else if (label == sig("QUST")) {
				std::vector<uint32_t> refs;
				walkRawGroupRecords(b, off + kHeaderSize, off + size, [&](const RecordView& r) {
					if (r.type != sig("QUST") || (r.flags & RecFlag::Deleted))
						return;
					refs.clear();
					forEachField(r.data(), [&](Sig ft, std::span<const uint8_t> f) {
						if (ft == sig("ALFR") && f.size() >= 4) {
							if (const uint32_t ref = rd<uint32_t>(f, 0))
								refs.push_back(ref);
						} else if (ft == sig("VMAD") && !f.empty()) {
							extractQustVmadObjectRefs(f, refs);
						}
					});
					if (!refs.empty()) {
						hasDirect = true;
						directH.add(sig("QUST")).add(r.formId).add(refs.size());
						for (uint32_t ref : refs)
							directH.add(ref);
					}
				});
			} else if (label == sig("TXST")) {
				hasTxst = true;
				allTxstH.add(size).bytes(b.data() + off, size);
				walkRawGroupRecords(b, off + kHeaderSize, off + size, [&](const RecordView& r) {
					if (r.type != sig("TXST"))
						return;
					if ((r.formId >> 24) < masterCount) {
						hasDirect = true;
						directH.add(sig("TXST")).add(r.formId).add(r.flags).add(r.raw.size()).bytes(r.raw.data(), r.raw.size());
					}
				});
			}
			off += size;
		}

		Fnv hdrH;
		hdrH.add(kPluginKeyVersion).add(isMaster).add(isLight).add(out.masters.size());
		for (const auto& m : out.masters)
			hdrH.str(lower(m));

		if (hasDirect) {
			out.directHash = Fnv{hdrH.h}.add(directH.h).add(hasTxst ? allTxstH.h : uint64_t{0}).h | 1;
		} else if (hasTxst) {
			out.txstOnlyHash = Fnv{hdrH.h}.add(allTxstH.h).h | 1;
		}
		return out;
	}

	uint64_t effectiveHash(const PluginFileHash& f, const std::unordered_set<std::string>& referencedMasters)
	{
		if (f.directHash)
			return f.directHash;
		if (f.txstOnlyHash && referencedMasters.contains(lower(f.plugin)))
			return f.txstOnlyHash;
		return 0;
	}

	std::string joinMasters(const std::vector<std::string>& masters)
	{
		std::string s;
		for (const auto& m : masters)
			s += (s.empty() ? "" : "|") + m;
		return s;
	}

	std::vector<std::string> splitMasters(std::string_view s)
	{
		std::vector<std::string> out;
		if (s.empty())
			return out;
		for (size_t a = 0;;) {
			const size_t b = s.find('|', a);
			out.emplace_back(s.substr(a, b - a));
			if (b == std::string_view::npos)
				break;
			a = b + 1;
		}
		return out;
	}
}

PluginKeyResult pluginLodKeyWithCache(const vfs::AssetSource& assets,
	const std::vector<std::pair<std::string, fs::path>>& files,
	const fs::path& out)
{
	PluginKeyResult res;

	// Load cached plugin entries (in previous load order so added/removed/modified/reordered are detectable).
	std::vector<PluginFileHash> prevFiles;
	std::unordered_map<std::string, size_t> prevByName;  // lower(name) -> index in prevFiles
	bool hadCache = false;
	if (!out.empty()) {
		std::ifstream in(pluginHashesPath(out));
		if (std::string hdr; std::getline(in, hdr) && hdr == kPluginCacheHeader) {
			hadCache = true;
			std::string line;
			while (std::getline(in, line)) {
				// Format: <stampHex> <directHex> <txstOnlyHex>\t<pluginName>\t<master1|master2|...>
				const size_t t1 = line.find('\t');
				if (t1 == std::string::npos)
					continue;
				const size_t t2 = line.find('\t', t1 + 1);
				std::istringstream hs(line.substr(0, t1));
				PluginFileHash e;
				if (!(hs >> std::hex >> e.stamp >> e.directHash >> e.txstOnlyHash))
					continue;
				e.plugin = t2 == std::string::npos ? line.substr(t1 + 1) : line.substr(t1 + 1, t2 - t1 - 1);
				if (t2 != std::string::npos)
					e.masters = splitMasters(std::string_view(line).substr(t2 + 1));
				if (!e.plugin.empty()) {
					prevByName[lower(e.plugin)] = prevFiles.size();
					prevFiles.push_back(std::move(e));
				}
			}
		}
	}

	// Collect active non-generated plugins in load order.
	struct Active {
		std::string name;
		fs::path path;
		uint64_t stamp = 0;
		size_t cachedIdx = SIZE_MAX;
	};
	std::vector<Active> active;
	active.reserve(files.size());
	for (const auto& [name, path] : files) {
		if (world::isGeneratedLodPlugin(name))
			continue;
		const uint64_t st = assets.stamp(name);
		size_t cachedIdx = SIZE_MAX;
		if (const auto it = prevByName.find(lower(name)); it != prevByName.end() && prevFiles[it->second].stamp == st)
			cachedIdx = it->second;
		active.push_back({name, path, st, cachedIdx});
	}

	std::vector<size_t> toScan;
	for (size_t i = 0; i < active.size(); ++i)
		if (active[i].cachedIdx == SIZE_MAX)
			toScan.push_back(i);

	res.files.resize(active.size());
	for (size_t i = 0; i < active.size(); ++i)
		if (active[i].cachedIdx != SIZE_MAX)
			res.files[i] = prevFiles[active[i].cachedIdx];

	if (!toScan.empty()) {
		res.cacheStale = true;
		parallelFor(toScan.size(), 0, [&](size_t k) {
			const size_t i = toScan[k];
			res.files[i] = scanPlugin(active[i].name, active[i].path, active[i].stamp);
		});
	}
	if (!hadCache && !out.empty())
		res.cacheStale = true;
	else if (hadCache && prevFiles.size() != res.files.size())
		res.cacheStale = true;
	else if (hadCache) {
		for (size_t i = 0; i < res.files.size(); ++i)
			if (!iequals(prevFiles[i].plugin, res.files[i].plugin)) {
				res.cacheStale = true;
				break;
			}
	}

	// Determine which plugins are listed as a master by any active plugin.
	std::unordered_set<std::string> currMasters;
	for (const auto& f : res.files)
		for (const auto& m : f.masters)
			currMasters.insert(lower(m));

	Fnv h;
	h.add(kPluginKeyVersion);
	std::vector<std::pair<std::string, uint64_t>> currLod;
	std::unordered_map<std::string, uint64_t> currLodMap;
	for (const auto& f : res.files) {
		if (const uint64_t eh = effectiveHash(f, currMasters)) {
			const std::string low = lower(f.plugin);
			h.str(low).add(eh);
			currLod.emplace_back(f.plugin, eh);
			currLodMap.emplace(low, eh);
		}
	}
	res.key = h.h;

	if (hadCache) {
		std::unordered_set<std::string> prevMasters;
		for (const auto& f : prevFiles)
			for (const auto& m : f.masters)
				prevMasters.insert(lower(m));
		std::vector<std::pair<std::string, uint64_t>> prevLod;
		std::unordered_map<std::string, uint64_t> prevLodMap;
		for (const auto& f : prevFiles) {
			if (const uint64_t eh = effectiveHash(f, prevMasters)) {
				const std::string low = lower(f.plugin);
				prevLod.emplace_back(f.plugin, eh);
				prevLodMap.emplace(low, eh);
			}
		}
		for (const auto& [name, eh] : currLod) {
			const auto it = prevLodMap.find(lower(name));
			if (it == prevLodMap.end())
				res.changedPlugins.push_back(name + " (added)");
			else if (it->second != eh)
				res.changedPlugins.push_back(name + " (modified)");
		}
		for (const auto& [name, eh] : prevLod)
			if (!currLodMap.contains(lower(name)))
				res.changedPlugins.push_back(name + " (removed)");
		if (res.changedPlugins.empty() && prevLod.size() == currLod.size()) {
			for (size_t i = 0; i < currLod.size(); ++i)
				if (!iequals(prevLod[i].first, currLod[i].first)) {
					res.changedPlugins.push_back(currLod[i].first + " (reordered)");
					break;
				}
		}
	}

	return res;
}

void savePluginHashes(const fs::path& out, const std::vector<PluginFileHash>& files)
{
	if (out.empty())
		return;
	std::string text = std::format("{}\n", kPluginCacheHeader);
	for (const auto& f : files)
		std::format_to(std::back_inserter(text), "{:016x} {:016x} {:016x}\t{}\t{}\n",
			f.stamp, f.directHash, f.txstOnlyHash, f.plugin, joinMasters(f.masters));
	replaceFile(pluginHashesPath(out), text);
}

}
