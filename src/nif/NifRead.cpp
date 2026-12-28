#include "Nif.h"
#include "NifBuild.h"
#include "NiflyIo.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>

using namespace nifly;

namespace lodlite::nif {

namespace {

	// Model-space transform of obj. The root's own transform is left out: when a reference
	// loads, the engine sets the root's local transform to the reference's placement, so a
	// rotation or offset stored on the root is never seen in game (e.g. DockColStr01's root
	// is rotated 180 degrees; its LOD model is authored without it).
	MatTransform globalTransform(const NifFile& nif, NiAVObject* obj)
	{
		NiNode* parent = nif.GetParentNode(obj);
		if (!parent)
			return {};
		MatTransform t = obj->transform;
		for (NiNode* p = parent; nif.GetParentNode(p); p = nif.GetParentNode(p))
			t = p->transform.ComposeTransforms(t);
		return t;
	}

	// The child of a switch node the game draws close up. A NiSwitchNode draws its stored index; a
	// NiLODNode (a NiSwitchNode in nifly) picks by distance, so the child whose range starts
	// nearest (NiRangeLODData), else its first child that is there.
	uint32_t drawnChild(const NiHeader& hdr, const NiSwitchNode& sw)
	{
		const auto* lod = dynamic_cast<const NiLODNode*>(&sw);
		if (!lod)
			return sw.index;
		const auto& kids = sw.childRefs;
		const auto* ranges = hdr.GetBlock<NiRangeLODData>(lod->lodLevelData.index);
		std::vector<LODRange> near;
		if (ranges && ranges->lodLevels.size() == kids.GetSize())
			near.assign(ranges->lodLevels.cbegin(), ranges->lodLevels.cend());
		uint32_t best = kids.GetSize();
		float bestNear = 0.0f;
		for (uint32_t i = 0; i < kids.GetSize(); ++i) {
			const float nearExtent = near.empty() ? static_cast<float>(i) : near[i].nearExtent;
			if (kids.GetBlockRef(i) != NIF_NPOS && (best == kids.GetSize() || nearExtent < bestNear)) {
				best = i;
				bestNear = nearExtent;
			}
		}
		return best;
	}

	// Hidden flag, an EditorMarker node (editor-only geometry the game does not draw), or a
	// child of a NiSwitchNode other than its active one (trees: child 0 is the skinned tree
	// the game draws, child 1 a static copy in the unbent bind pose). See drawnChild.
	bool hiddenInTree(const NifFile& nif, NiAVObject* obj)
	{
		auto& hdr = nif.GetHeader();
		for (NiAVObject* o = obj; o; o = nif.GetParentNode(o)) {
			if (o->flags & 1)
				return true;
			if (auto* sw = dynamic_cast<NiSwitchNode*>(nif.GetParentNode(o))) {
				const auto& kids = sw->childRefs;
				const uint32_t active = drawnChild(hdr, *sw);
				if (active >= kids.GetSize() || kids.GetBlockRef(active) != hdr.GetBlockID(o))
					return true;
			}
			const std::string& n = o->name.get();
			if (n.size() >= 12 && std::equal(n.begin(), n.begin() + 12, "editormarker", [](char a, char b) { return tolower(static_cast<unsigned char>(a)) == b; }))
				return true;
		}
		return false;
	}

	// A skinned shape as it stands in its file's bind pose: each vertex moved by its bones'
	// model transforms times their skin-to-bone transforms, weighted (Gamebryo skinning with
	// the skeleton root at the model origin). Trees bend their branches out this way
	// (treeaspen01: the unskinned vertices stand 2405 units tall, the drawn tree 1550).
	// False when the shape has no usable bones or weights.
	bool skinnedPose(NifFile& nif, NiShape* shape, const std::vector<Vector3>& verts, const std::vector<Vector3>* norms,
		std::vector<Vector3>& outPos, std::vector<Vector3>& outNrm)
	{
		auto& hdr = nif.GetHeader();
		std::vector<int> boneIds;
		if (!nif.GetShapeBoneIDList(shape, boneIds) || boneIds.empty())
			return false;
		std::vector<Vector3> pos(verts.size()), nrm(norms ? verts.size() : 0);
		std::vector<float> total(verts.size(), 0.0f);
		for (uint32_t b = 0; b < boneIds.size(); ++b) {
			auto* bone = hdr.GetBlock<NiNode>(static_cast<uint32_t>(boneIds[b]));
			MatTransform skinToBone;
			if (!bone || !nif.GetShapeTransformSkinToBone(shape, b, skinToBone))
				return false;
			const MatTransform t = globalTransform(nif, bone).ComposeTransforms(skinToBone);
			std::unordered_map<uint16_t, float> weights;
			nif.GetShapeBoneWeights(shape, b, weights);
			for (const auto& [vi, w] : weights) {
				if (vi >= verts.size() || w <= 0.0f)
					continue;
				pos[vi] += t.ApplyTransform(verts[vi]) * w;
				if (norms)
					nrm[vi] += (t.rotation * (*norms)[vi]) * w;
				total[vi] += w;
			}
		}
		const MatTransform rest = globalTransform(nif, shape);
		for (size_t i = 0; i < verts.size(); ++i) {
			if (total[i] > 0.0f) {
				pos[i] /= total[i];
			} else {  // no weights: where the shape's own node puts it
				pos[i] = rest.ApplyTransform(verts[i]);
				if (norms)
					nrm[i] = rest.rotation * (*norms)[i];
			}
		}
		outPos = std::move(pos);
		outNrm = std::move(nrm);
		return true;
	}

	Material readMaterial(NifFile& nif, NiShape* shape)
	{
		Material m;
		auto& hdr = nif.GetHeader();
		for (uint32_t i = 0; i < m.textures.size(); ++i)
			nif.GetTextureSlot(shape, m.textures[i], i);
		NiShader* shader = nif.GetShader(shape);
		using Sh = Material::Shader;
		m.shader = !shader ? Sh::None
			: dynamic_cast<BSLightingShaderProperty*>(shader) ? Sh::Lighting
			: dynamic_cast<BSEffectShaderProperty*>(shader)   ? Sh::Effect
			: dynamic_cast<BSWaterShaderProperty*>(shader)    ? Sh::Water
			: dynamic_cast<BSSkyShaderProperty*>(shader)      ? Sh::Sky
			                                                  : Sh::Other;
		if (auto* ls = dynamic_cast<BSLightingShaderProperty*>(shader)) {
			m.shaderType = ls->bslspShaderType;
			m.flags1 = ls->shaderFlags1;
			m.flags2 = ls->shaderFlags2;
			m.uvOffset = {ls->uvOffset.u, ls->uvOffset.v};
			m.uvScale = {ls->uvScale.u, ls->uvScale.v};
			m.emissive = {ls->emissiveColor.x, ls->emissiveColor.y, ls->emissiveColor.z};
			m.emissiveMult = ls->emissiveMultiple;
			m.glossiness = ls->glossiness;
			m.specular = {ls->specularColor.x, ls->specularColor.y, ls->specularColor.z};
			m.specularStrength = ls->specularStrength;
			m.alpha = ls->alpha;
			m.softLighting = ls->softlighting;
			m.rimPower = ls->rimlightPower;
			if (isPbrTexture(m.textures[0]))
				m.pbr = {m.specularStrength, m.glossiness, (m.flags2 & 0x04000000) && !(m.flags2 & 0x08000000), m.specular, m.softLighting};  // Rim_ without Back_Lighting
		}
		if (auto* ap = hdr.GetBlock<NiAlphaProperty>(shape->AlphaPropertyRef())) {
			m.hasAlpha = true;
			m.alphaFlags = ap->flags;
			m.alphaThreshold = ap->threshold;
		}
		return m;
	}

}

std::string Material::key() const
{
	std::string k;
	for (auto& t : textures) {
		std::string lower = t;
		for (auto& c : lower) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
		k += lower + '|';
	}
	char buf[256];
	snprintf(buf, sizeof buf, "%u|%08X|%08X|%d|%04X|%u|%g,%g,%g,%g|%g,%g,%g*%g|%g|%g,%g,%g*%g|%g",
		shaderType, flags1, flags2, hasAlpha, alphaFlags, alphaThreshold, uvOffset[0], uvOffset[1], uvScale[0], uvScale[1],
		emissive[0], emissive[1], emissive[2], emissiveMult, glossiness, specular[0], specular[1], specular[2], specularStrength, alpha);
	return k + buf;
}

std::optional<std::vector<uint8_t>> withSphereNormals(const std::vector<uint8_t>& bytes, const std::array<float, 3>& centre)
{
	try {
		NifFile nif;
		if (!load(bytes, nif))
			return std::nullopt;
		size_t changed = 0;
		for (NiShape* shape : nif.GetShapes()) {
			std::string name = shape->name.get();
			std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
			if (name.find("spherenormals") == std::string::npos || hiddenInTree(nif, shape) || shape->IsSkinned())
				continue;
			auto* tri = dynamic_cast<BSTriShape*>(shape);
			std::vector<Vector3> verts;
			const auto* norms = nif.GetNormalsForShape(shape);
			if (!tri || !nif.GetVertsForShape(shape, verts) || !norms || norms->size() != verts.size())
				continue;
			const MatTransform t = globalTransform(nif, shape);
			// A model-space direction back in shape space: component i is its dot product with the
			// shape's axis i in model space (the rotation is orthonormal; scale goes with the normalize).
			const Vector3 ax[3] = {t.rotation * Vector3(1.0f, 0.0f, 0.0f), t.rotation * Vector3(0.0f, 1.0f, 0.0f), t.rotation * Vector3(0.0f, 0.0f, 1.0f)};
			std::vector<Vector3> out(*norms);
			for (size_t i = 0; i < verts.size(); ++i) {
				const Vector3 p = t.ApplyTransform(verts[i]);
				const float dx = p.x - centre[0], dy = p.y - centre[1], dz = p.z - centre[2];
				const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
				if (len <= 1e-4f)
					continue;
				out[i] = Vector3((ax[0].x * dx + ax[0].y * dy + ax[0].z * dz) / len, (ax[1].x * dx + ax[1].y * dy + ax[1].z * dz) / len,
					(ax[2].x * dx + ax[2].y * dy + ax[2].z * dz) / len);
			}
			tri->SetNormals(out);
			tri->CalcTangentSpace();
			++changed;
		}
		if (!changed)
			return std::nullopt;
		return save(nif);
	}
	catch (...) {
		return std::nullopt;
	}
}

std::optional<std::vector<Mesh>> readMeshes(const std::vector<uint8_t>& bytes)
{
	try {
	NifFile nif;
	if (!load(bytes, nif))
		return std::nullopt;
	std::vector<Mesh> out;
	for (NiShape* shape : nif.GetShapes()) {
		if (hiddenInTree(nif, shape))
			continue;
		std::vector<Vector3> verts;
		std::vector<Triangle> tris;
		if (!nif.GetVertsForShape(shape, verts) || !shape->GetTriangles(tris) || verts.empty() || tris.empty())
			continue;
		const auto* norms = nif.GetNormalsForShape(shape);
		if (norms && norms->size() != verts.size())
			norms = nullptr;
		Mesh m;
		m.name = shape->name.get();
		m.material = readMaterial(nif, shape);
		std::vector<Vector3> pos, nrm;
		if (!(shape->IsSkinned() && skinnedPose(nif, shape, verts, norms, pos, nrm))) {
			const MatTransform t = globalTransform(nif, shape);
			for (auto& v : verts)
				pos.push_back(t.ApplyTransform(v));
			if (norms)
				for (auto& n : *norms)
					nrm.push_back(t.rotation * n);
		}
		m.positions.reserve(pos.size());
		for (auto& w : pos)
			m.positions.push_back({w.x, w.y, w.z});
		for (auto w : nrm) {
			w.Normalize();
			m.normals.push_back({w.x, w.y, w.z});
		}
		std::vector<Vector2> uvs;
		if (nif.GetUvsForShape(shape, uvs) && uvs.size() == verts.size())
			for (auto& uv : uvs)
				m.uvs.push_back({uv.u, uv.v});
		std::vector<Color4> colors;
		if (shape->HasVertexColors() && nif.GetColorsForShape(shape, colors) && colors.size() == verts.size())
			for (auto& c : colors)
				m.colors.push_back({c.r, c.g, c.b, c.a});
		m.triangles.reserve(tris.size());
		for (auto& tr : tris)
			m.triangles.push_back({tr.p1, tr.p2, tr.p3});
		out.push_back(std::move(m));
	}
	return out;
	} catch (...) {
		return std::nullopt;
	}
}

std::vector<uint8_t> writeObjectLod(const std::vector<LodShape>& shapes, const std::array<float, 3>& corner, float kScale, uint32_t segmentCount)
{
	NiVersion ver = NiVersion::getSSE();
	NifFile nif;
	nif.Create(ver);
	auto& hdr = nif.GetHeader();
	NiNode* root = nif.GetRootNode();
	root->name.get() = "obj";
	root->flags = 0xE;
	const uint32_t rootId = hdr.GetBlockID(root);

	for (auto& s : shapes) {
		if (s.diffuse.empty())
			continue;  // invariant: never emit a BSShaderTextureSet with an empty diffuse slot
		checkShapeSize("LOD shape '" + s.name + "'", s.positions.size(), s.triangles.size());
		std::vector<Vector3> verts, norms;
		std::vector<Vector2> uvs;
		std::vector<Triangle> tris;
		Bounds box;
		for (size_t i = 0; i < s.positions.size(); ++i) {
			auto& p = s.positions[i];
			verts.emplace_back((p[0] - corner[0]) / kScale, (p[1] - corner[1]) / kScale, (p[2] - corner[2]) / kScale);
			box.add(p[0], p[1], p[2]);
			auto& n = s.normals[i];
			norms.emplace_back(n[0], n[1], n[2]);
			uvs.emplace_back(s.uvs[i][0], s.uvs[i][1]);
		}
		// Triangles ordered by segment; each segment is a contiguous index range.
		segmentCount = std::max(segmentCount, 1u);
		std::vector<uint32_t> segmentOf(s.triangles.size());
		for (uint32_t t = 0; t < segmentOf.size(); ++t)
			segmentOf[t] = t < s.segments.size() ? std::min<uint32_t>(s.segments[t], segmentCount - 1) : 0;
		std::vector<BSGeometrySegmentData> segs(segmentCount);
		for (uint32_t t : segmentOrder(segmentOf, segs)) {
			auto& v = s.triangles[t];
			tris.emplace_back(static_cast<uint16_t>(v[0]), static_cast<uint16_t>(v[1]), static_cast<uint16_t>(v[2]));
		}

		auto shape = std::make_unique<BSSubIndexTriShape>();
		populateTriShape(*shape, verts, tris, &uvs, &norms);
		shape->SetFullPrecision(false);
		shape->SetVertexColors(true);
		for (size_t i = 0; i < s.colors.size() && i < shape->vertData.size(); ++i)
			for (int c = 0; c < 4; ++c)
				shape->vertData[i].colorData[c] = static_cast<uint8_t>(std::clamp(s.colors[i][c], 0.0f, 1.0f) * 255.0f + 0.5f);
		shape->name.get() = s.largeRef ? s.name + "-LargeRef" : s.name;
		shape->flags = 0xE;
		shape->transform.scale = kScale;
		shape->transform.translation = Vector3(corner[0], corner[1], corner[2]);
		if (s.boundsPad > 0) {
			auto sphere = shape->GetBounds();
			sphere.radius += s.boundsPad / kScale;  // shape space
			shape->SetBounds(sphere);
			box.add(box.lo.x - s.boundsPad, box.lo.y - s.boundsPad, box.lo.z - s.boundsPad);
			box.add(box.hi.x + s.boundsPad, box.hi.y + s.boundsPad, box.hi.z + s.boundsPad);
		}
		shape->SetSegments(segs);

		auto texset = std::make_unique<BSShaderTextureSet>(ver);
		texset->textures[0].get() = s.diffuse;
		texset->textures[1].get() = s.normal;
		texset->textures[2].get() = s.glow;
		const uint32_t texsetId = hdr.AddBlock(std::move(texset));

		auto shader = std::make_unique<BSLightingShaderProperty>();
		shader->bslspShaderType = 0;
		shader->shaderFlags1 = s.flags1;
		shader->shaderFlags2 = s.flags2;
		shader->softlighting = s.softLighting;
		shader->rimlightPower = s.rimPower;
		shader->textureClampMode = s.clampMode;
		if (s.noSpecular) {
			shader->emissiveMultiple = 0.0f;
			shader->specularColor = Vector3(0.0f, 0.0f, 0.0f);
			shader->specularStrength = 0.0f;
			shader->glossiness = 80.0f;
		}
		shader->textureSetRef.index = texsetId;
		const uint32_t shaderId = hdr.AddBlock(std::move(shader));
		shape->ShaderPropertyRef()->index = shaderId;

		if (s.largeRef) {
			// The engine finds it by name (SkyrimSE.exe: GetExtraData("DOLRED")); unnamed, the shape is not
			// treated as large-ref LOD and is never hidden when the full models load.
			auto extra = std::make_unique<BSDistantObjectLargeRefExtraData>();
			extra->name.get() = "DOLRED";
			extra->largeRef = true;
			shape->extraDataRefs.AddBlockRef(hdr.AddBlock(std::move(extra)));
		}
		const uint32_t shapeId = hdr.AddBlock(std::move(shape));

		auto mbn = multiBoundNode(hdr, BSCP_CULL_ALLPASS, box);
		mbn->childRefs.AddBlockRef(shapeId);
		const uint32_t mbnId = hdr.AddBlock(std::move(mbn));
		hdr.GetBlock<NiNode>(rootId)->childRefs.AddBlockRef(mbnId);
	}
	return save(nif);
}

std::vector<uint8_t> writeStaticModel(const std::vector<LodShape>& shapes, const std::array<float, 3>& origin, const std::string& rootName)
{
	constexpr uint32_t kLodShaderFlags2 = 0x2 | 0x4 | 0x4000000;  // LOD_Landscape, LOD_Objects, HD_LOD_Objects
	NiVersion ver = NiVersion::getSSE();
	NifFile nif;
	nif.Create(ver);
	auto& hdr = nif.GetHeader();
	// The root must be a BSFadeNode: the engine loads a reference whose model has a plain NiNode root
	// but never attaches it to the cell's scene graph (seen with LOD Probe: no parent, nothing drawn).
	const uint32_t rootId = hdr.ReplaceBlock(hdr.GetBlockID(nif.GetRootNode()), std::make_unique<BSFadeNode>());
	NiNode* root = hdr.GetBlock<NiNode>(rootId);
	root->name.get() = rootName;
	root->flags = 0xE;

	for (auto& s : shapes) {
		if (s.diffuse.empty())
			continue;  // invariant: never emit a BSShaderTextureSet with an empty diffuse slot
		checkShapeSize("static shape '" + s.name + "'", s.positions.size(), s.triangles.size());
		std::vector<Vector3> verts, norms;
		std::vector<Vector2> uvs;
		std::vector<Triangle> tris;
		for (size_t i = 0; i < s.positions.size(); ++i) {
			auto& p = s.positions[i];
			verts.emplace_back(p[0] - origin[0], p[1] - origin[1], p[2] - origin[2]);
			auto& n = s.normals[i];
			norms.emplace_back(n[0], n[1], n[2]);
			uvs.emplace_back(s.uvs[i][0], s.uvs[i][1]);
		}
		for (auto& t : s.triangles)
			tris.emplace_back(static_cast<uint16_t>(t[0]), static_cast<uint16_t>(t[1]), static_cast<uint16_t>(t[2]));

		auto shape = std::make_unique<BSTriShape>();
		populateTriShape(*shape, verts, tris, &uvs, &norms);
		shape->SetFullPrecision(true);
		shape->SetVertexColors(true);
		for (size_t i = 0; i < s.colors.size() && i < shape->vertData.size(); ++i)
			for (int c = 0; c < 4; ++c)
				shape->vertData[i].colorData[c] = static_cast<uint8_t>(std::clamp(s.colors[i][c], 0.0f, 1.0f) * 255.0f + 0.5f);
		shape->name.get() = s.name;
		shape->flags = 0xE;

		auto texset = std::make_unique<BSShaderTextureSet>(ver);
		texset->textures[0].get() = s.diffuse;
		texset->textures[1].get() = s.normal;
		texset->textures[2].get() = s.glow;
		const uint32_t texsetId = hdr.AddBlock(std::move(texset));
		auto shader = std::make_unique<BSLightingShaderProperty>();
		shader->bslspShaderType = 0;
		shader->shaderFlags1 = s.flags1;
		shader->shaderFlags2 = s.flags2 & ~kLodShaderFlags2;
		shader->softlighting = s.softLighting;
		shader->rimlightPower = s.rimPower;
		shader->textureClampMode = s.clampMode;
		if (s.noSpecular) {
			shader->emissiveMultiple = 0.0f;
			shader->specularColor = Vector3(0.0f, 0.0f, 0.0f);
			shader->specularStrength = 0.0f;
			shader->glossiness = 80.0f;
		}
		shader->textureSetRef.index = texsetId;
		shape->ShaderPropertyRef()->index = hdr.AddBlock(std::move(shader));
		if (s.name.find("passthru") != std::string::npos) {
			auto alpha = std::make_unique<NiAlphaProperty>();
			alpha->flags = 0x12EC;  // test (greater), no blending
			alpha->threshold = 128;
			shape->AlphaPropertyRef()->index = hdr.AddBlock(std::move(alpha));
		}
		hdr.GetBlock<NiNode>(rootId)->childRefs.AddBlockRef(hdr.AddBlock(std::move(shape)));
	}
	return save(nif);
}

std::optional<ObjectLodInfo> inspectObjectLod(const std::vector<uint8_t>& bytes)
{
	try {
	NifFile nif;
	if (!load(bytes, nif))
		return std::nullopt;
	ObjectLodInfo info;
	if (NiNode* root = nif.GetRootNode()) {
		info.rootType = root->GetBlockName();
		info.rootName = root->name.get();
	}
	auto& hdr = nif.GetHeader();
	for (NiShape* shape : nif.GetShapes()) {
		ObjectLodShapeInfo s;
		s.name = shape->name.get();
		s.type = shape->GetBlockName();
		if (NiNode* parent = nif.GetParentNode(shape))
			s.parentType = parent->GetBlockName();
		s.vertices = shape->GetNumVertices();
		s.triangles = shape->GetNumTriangles();
		nif.GetTextureSlot(shape, s.diffuse, 0);
		for (auto& ref : shape->extraDataRefs)
			if (auto* e = hdr.GetBlock<BSDistantObjectLargeRefExtraData>(ref); e && e->name.get() == "DOLRED")
				s.largeRefData = true;
		if (auto* sits = dynamic_cast<BSSubIndexTriShape*>(shape)) {
			uint32_t next = 0;
			for (auto& seg : sits->GetSegments()) {
				++s.segments;
				s.segmentTriangles += seg.numTris;
				if (seg.numTris) {
					s.segmentsInOrder = s.segmentsInOrder && seg.index == next * 3;
					next += seg.numTris;
				}
			}
		}
		s.scale = shape->transform.scale;
		s.translation = {shape->transform.translation.x, shape->transform.translation.y, shape->transform.translation.z};
		info.shapes.push_back(std::move(s));
	}
	return info;
	} catch (...) {
		return std::nullopt;
	}
}

NifAnimationInfo inspectAnimation(const std::vector<uint8_t>& bytes)
{
	NifAnimationInfo info;
	try {
	NifFile nif;
	if (!load(bytes, nif))
		return info;
	info.readable = true;
	auto& hdr = nif.GetHeader();
	const uint32_t n = hdr.GetNumBlocks();
	for (uint32_t i = 0; i < n; ++i) {
		auto* obj = hdr.GetBlock<NiObject>(i);
		if (!obj)
			continue;
		if (dynamic_cast<NiTimeController*>(obj)) {
			const char* name = obj->GetBlockName();
			if (!name || strncmp(name, "bhk", 3) != 0)
				info.animated = true;
		} else if (const char* name = obj->GetBlockName(); name && strstr(name, "ParticleSystem")) {
			info.animated = true;
			info.hasEffect = true;
		}
	}
	Bounds box;
	for (NiShape* shape : nif.GetShapes()) {
		if (hiddenInTree(nif, shape))
			continue;
		NiShader* shader = nif.GetShader(shape);
		if (dynamic_cast<BSEffectShaderProperty*>(shader))
			info.hasEffect = true;
		else if (dynamic_cast<BSWaterShaderProperty*>(shader))
			info.hasWater = true;
		else if (auto* ls = dynamic_cast<BSLightingShaderProperty*>(shader)) {
			std::string glowTex;
			nif.GetTextureSlot(shape, glowTex, 2);
			const bool hasGlowMap = !glowTex.empty() && ((ls->shaderFlags1 & 0x00000004u) || ls->bslspShaderType == 2);
			const bool brightEmis = ls->emissiveMultiple > 0.1f &&
				std::max({ls->emissiveColor.x, ls->emissiveColor.y, ls->emissiveColor.z}) > 0.1f;
			if (hasGlowMap || brightEmis)
				info.hasGlow = true;
		}
		std::vector<Vector3> verts;
		if (nif.GetVertsForShape(shape, verts) && !verts.empty()) {
			const MatTransform t = globalTransform(nif, shape);
			for (auto& v : verts) {
				const Vector3 p = t.ApplyTransform(v);
				box.add(p.x, p.y, p.z);
			}
		}
	}
	if (box.lo.x <= box.hi.x) {
		const float dx = box.hi.x - box.lo.x, dy = box.hi.y - box.lo.y, dz = box.hi.z - box.lo.z;
		info.diagonal = std::sqrt(dx * dx + dy * dy + dz * dz);
	}
	return info;
	} catch (...) {
		return NifAnimationInfo{};
	}
}

std::string dump(const std::vector<uint8_t>& bytes, size_t maxBlocks)
{
	NifFile nif;
	if (!load(bytes, nif))
		return "cannot parse NIF\n";
	std::ostringstream o;
	char b[1024];
	auto& hdr = nif.GetHeader();
	o << "version " << hdr.GetVersion().GetVersionInfo() << " blocks " << hdr.GetNumBlocks() << "\n";
	for (uint32_t i = 0; i < hdr.GetNumBlocks() && i < maxBlocks; ++i) {
		auto* obj = hdr.GetBlock<NiObject>(i);
		o << "[" << i << "] " << hdr.GetBlockTypeStringById(i);
		if (auto* net = dynamic_cast<NiObjectNET*>(obj)) {
			o << " '" << net->name.get() << "'";
			if (net->extraDataRefs.GetSize())
				o << " extra=" << net->extraDataRefs.GetSize();
		}
		if (auto* av = dynamic_cast<NiAVObject*>(obj)) {
			auto& t = av->transform;
			snprintf(b, sizeof b, " flags=0x%X t=(%.2f,%.2f,%.2f) s=%.3f", av->flags, t.translation.x, t.translation.y, t.translation.z, t.scale);
			o << b;
			if (!t.rotation.IsIdentity()) {
				const auto& r = t.rotation;
				snprintf(b, sizeof b, " R=[%.2f %.2f %.2f; %.2f %.2f %.2f; %.2f %.2f %.2f]", r[0][0], r[0][1], r[0][2], r[1][0], r[1][1], r[1][2], r[2][0], r[2][1], r[2][2]);
				o << b;
			}
		}
		if (auto* node = dynamic_cast<NiNode*>(obj))
			o << " children=" << node->childRefs.GetSize();
		if (auto* sw = dynamic_cast<NiSwitchNode*>(obj))
			o << " active=" << drawnChild(nif.GetHeader(), *sw) << (dynamic_cast<NiLODNode*>(sw) ? " (lod: nearest)" : "");
		if (auto* mbn = dynamic_cast<BSMultiBoundNode*>(obj))
			o << " multibound=" << mbn->multiBoundRef.index << " cull=" << static_cast<int>(mbn->cullingMode);
		if (auto* mb = dynamic_cast<BSMultiBound*>(obj))
			o << " data=" << mb->dataRef.index;
		if (auto* aabb = dynamic_cast<BSMultiBoundAABB*>(obj)) {
			snprintf(b, sizeof b, " center=(%.1f,%.1f,%.1f) half=(%.1f,%.1f,%.1f)", aabb->center.x, aabb->center.y, aabb->center.z, aabb->halfExtent.x, aabb->halfExtent.y, aabb->halfExtent.z);
			o << b;
		}
		if (auto* ts = dynamic_cast<BSTriShape*>(obj)) {
			auto bs = ts->GetBounds();
			snprintf(b, sizeof b, " verts=%u tris=%u desc=0x%llX fullprec=%d vc=%d bounds=(%.1f,%.1f,%.1f r%.1f) shader=%u alpha=%u",
				ts->GetNumVertices(), ts->GetNumTriangles(), static_cast<unsigned long long>(ts->vertexDesc.GetFlags()), ts->IsFullPrecision(), ts->HasVertexColors(),
				bs.center.x, bs.center.y, bs.center.z, bs.radius, ts->ShaderPropertyRef()->index, ts->AlphaPropertyRef()->index);
			o << b;
			snprintf(b, sizeof b, " dataSize=%u", ts->dataSize);
			o << b;
			if (auto* sits = dynamic_cast<BSSubIndexTriShape*>(obj)) {
				const auto segs = sits->GetSegments();
				o << " segments=" << segs.size();
				std::vector<Vector3> sv;
				std::vector<Triangle> st;
				nif.GetVertsForShape(sits, sv);
				sits->GetTriangles(st);
				const auto& tr = sits->transform;
				for (size_t k = 0; k < segs.size(); ++k) {
					snprintf(b, sizeof b, " [i%u n%u", segs[k].index, segs[k].numTris);
					o << b;
					if (segs[k].numTris && segs[k].index / 3 < st.size()) {
						// mean world position of the segment's triangles -> cell
						double x = 0, y = 0;
						const uint32_t t0 = segs[k].index / 3;
						for (uint32_t t = t0; t < t0 + segs[k].numTris && t < st.size(); ++t) {
							x += sv[st[t].p1].x * tr.scale + tr.translation.x;
							y += sv[st[t].p1].y * tr.scale + tr.translation.y;
						}
						snprintf(b, sizeof b, " cell %.2f,%.2f", x / segs[k].numTris / 4096.0, y / segs[k].numTris / 4096.0);
						o << b;
					}
					o << "]";
				}
			}
		}
		if (auto* ls = dynamic_cast<BSLightingShaderProperty*>(obj)) {
			snprintf(b, sizeof b, " type=%u f1=0x%08X f2=0x%08X uv=(%.2f,%.2f)/(%.2f,%.2f) emis=(%.2f,%.2f,%.2f)x%.2f gloss=%.1f spec=(%.2f,%.2f,%.2f)x%.2f soft=%.2f rim=%.2f alpha=%.2f clamp=%u texset=%u",
				ls->bslspShaderType, ls->shaderFlags1, ls->shaderFlags2, ls->uvOffset.u, ls->uvOffset.v, ls->uvScale.u, ls->uvScale.v,
				ls->emissiveColor.x, ls->emissiveColor.y, ls->emissiveColor.z, ls->emissiveMultiple, ls->glossiness,
				ls->specularColor.x, ls->specularColor.y, ls->specularColor.z, ls->specularStrength, ls->softlighting, ls->rimlightPower, ls->alpha, ls->textureClampMode, ls->textureSetRef.index);
			o << b;
		}
		if (auto* tset = dynamic_cast<BSShaderTextureSet*>(obj))
			for (size_t k = 0; k < tset->textures.size(); ++k)
				if (!tset->textures[k].get().empty())
					o << " [" << k << "]" << tset->textures[k].get();
		if (auto* ap = dynamic_cast<NiAlphaProperty*>(obj))
			o << " flags=0x" << std::hex << ap->flags << std::dec << " threshold=" << int(ap->threshold);
		if (auto* lr = dynamic_cast<BSDistantObjectLargeRefExtraData*>(obj))
			o << " name='" << lr->name.get() << "' largeRef=" << lr->largeRef;
		o << "\n";
	}
	return o.str();
}

}
