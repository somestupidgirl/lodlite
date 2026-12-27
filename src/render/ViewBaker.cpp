#include "ViewBaker.h"
#include "GpuImpl.h"
#include "CrownShade.h"
#include "ImageOps.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace lodlite::render {

namespace {
	constexpr char kShader[] = R"hlsl(
cbuffer ViewCB : register(b0) {
	float4 vRight, vUp, vDir;
	float4 rect;   // left, right, bottom, top
	float4 range;  // near, far
	float4 crownLo, crownHi;          // leaf crown AABB in model space
	float4 crownCentre, crownRadius;  // leaf crown centre & half-extents in model space
};
cbuffer MatCB : register(b1) {
	float alphaRef; uint flags; float2 uvScale;
	float2 uvOffset; float greenSign; float pbrGamma;
	float lightAmbient; float lightDirect; float crownNormalBlend; float matPad;
};
Texture2D diffuseTex : register(t0);
Texture2D normalTex : register(t1);
SamplerState samp : register(s0);

static const uint kAlphaTest = 1, kVertexColor = 2, kVertexAlpha = 4, kNormalMap = 8, kModelSpace = 16, kHasNormals = 32;

struct VSIn { float3 pos : POSITION; float3 nrm : NORMAL; float2 uv : TEXCOORD0; float4 col : COLOR0; float shade : TEXCOORD1; };
struct PSIn { float4 sv : SV_Position; float3 cam : TEXCOORD1; float3 wpos : TEXCOORD3; float3 nrm : NORMAL; float2 uv : TEXCOORD0; float4 col : COLOR0; float shade : TEXCOORD2; };

// Camera space: x right, y up, z toward the camera.
float3 toCam(float3 v) { return float3(dot(v, vRight.xyz), dot(v, vUp.xyz), -dot(v, vDir.xyz)); }

PSIn vs(VSIn i) {
	PSIn o;
	float3 c = toCam(i.pos);
	o.sv = float4((c.x - rect.x) / (rect.y - rect.x) * 2 - 1, (c.y - rect.z) / (rect.w - rect.z) * 2 - 1,
		(-c.z - range.x) / (range.y - range.x), 1);
	o.cam = c;
	o.wpos = i.pos;
	o.nrm = toCam(i.nrm);
	o.uv = i.uv * uvScale + uvOffset;
	o.col = i.col;
	o.shade = i.shade;
	return o;
}

struct PSOut { float4 color : SV_Target0; float4 normal : SV_Target1; float depth : SV_Target2; };

PSOut ps(PSIn i) {
	float4 d = diffuseTex.Sample(samp, i.uv);
	float a = d.a;
	if (flags & kVertexAlpha) a *= i.col.a;
	if (flags & kAlphaTest) clip(a - alphaRef);
	float3 rgb = d.rgb;
	if (pbrGamma > 0) rgb = pow(max(rgb, 0), 1 / pbrGamma);
	if (flags & kVertexColor) rgb *= i.col.rgb;
	// Crown occlusion and directional light are linear-light factors; rgb is gamma-encoded
	// (sRGB for vanilla textures, 1/pbrGamma for PBR), so convert factors to gamma space.
	const float invGamma = pbrGamma > 0 ? (1.0 / pbrGamma) : (1.0 / 2.2);
	if (i.shade < 1.0) rgb *= pow(max(i.shade, 0), invGamma);

	float3 dpx = ddx(i.cam), dpy = ddy(i.cam);
	float3 geo = normalize(-cross(dpx, dpy));  // faces the camera (pixel y runs down)
	float3 n = (flags & kHasNormals) ? normalize(i.nrm) : geo;
	// Face the camera without flipping upward-biased foliage normals into the ground (matching
	// Skyrim's TREE_ANIM shader, which mirrors only view-space Z).
	if (n.z < 0) n.z = -n.z;
	if (flags & kNormalMap) {
		float3 t = normalTex.Sample(samp, i.uv).xyz * 2 - 1;
		if (flags & kModelSpace) {
			n = normalize(toCam(t));
		} else {
			// Exact screen-space tangent frame: dP/dU, dP/dV from UV derivatives,
			// orthonormalized to n (sign-correct for D3D y-down screen derivatives).
			float2 duvx = ddx(i.uv), duvy = ddy(i.uv);
			float det = duvx.x * duvy.y - duvx.y * duvy.x;
			if (abs(det) > 1e-12) {
				float inv = 1.0 / det;
				float3 T = (dpx * duvy.y - dpy * duvx.y) * inv;
				float3 B = (dpy * duvx.x - dpx * duvy.x) * inv;
				T -= n * dot(T, n);
				B -= n * dot(B, n);
				float tl = dot(T, T), bl = dot(B, B);
				if (tl > 1e-12 && bl > 1e-12) {
					T *= rsqrt(tl);
					B *= rsqrt(bl);
					// Reconstruct unit Z when a normal map's blue channel is low/crushed.
					t.z = max(t.z, sqrt(saturate(1.0 - dot(t.xy, t.xy))));
					n = normalize(T * t.x + B * (t.y * greenSign) + n * t.z);
				}
			}
		}
	}
	if (crownNormalBlend > 0) {
		// Smooth 3D crown-envelope normal: radially outward from the trunk axis with a gentle
		// upward tilt that rises toward the top of the crown, preventing inverted spire cards
		// or overly sky-facing lower umbrella cards from causing two-tone lighting.
		float2 h = i.wpos.xy - crownCentre.xy;
		float rCore = 0.15 * max(crownRadius.x, crownRadius.y);
		float2 hUnit = h * rsqrt(dot(h, h) + rCore * rCore);
		float tH = saturate((i.wpos.z - crownLo.z) / max(crownHi.z - crownLo.z, 1.0));
		float3 macroWorld = normalize(float3(hUnit * 0.90, 0.20 + 0.28 * tH));
		float3 macroCam = toCam(macroWorld);
		if (macroCam.z < 0) macroCam.z = -macroCam.z;
		n = normalize(lerp(n, macroCam, crownNormalBlend));
	}
	if (n.z < 0.20) {
		n.z = 0.20;
		n = normalize(n);
	}
	float light = lightAmbient + lightDirect * saturate(dot(n, float3(vRight.z, vUp.z, -vDir.z)));  // world up in camera space
	if (light != 1.0) rgb *= pow(max(light, 0), invGamma);
	PSOut o;
	o.color = float4(rgb, 1);
	o.normal = float4(n * 0.5 + 0.5, 1);
	o.depth = -i.cam.z;
	return o;
}
)hlsl";

	enum : uint32_t { kAlphaTest = 1, kVertexColor = 2, kVertexAlpha = 4, kNormalMap = 8, kModelSpace = 16, kHasNormals = 32 };
	// Shader flags as stored in BSLightingShaderProperty.
	constexpr uint32_t kSlsf1VertexAlpha = 0x8, kSlsf1ModelSpaceNormals = 0x1000;
	constexpr uint32_t kSlsf2VertexColors = 0x20;
	// Tree_Anim: vertex alpha holds the wind sway weight (BSLeafAnimNode trees), not opacity.
	constexpr uint32_t kSlsf2TreeAnim = 0x20000000;

	struct Vertex {
		float pos[3], nrm[3], uv[2], col[4], shade;
	};
	struct ViewCB {
		float right[4], up[4], dir[4], rect[4], range[4];
		float crownLo[4], crownHi[4], crownCentre[4], crownRadius[4];
	};
	struct MatCB {
		float alphaRef;
		uint32_t flags;
		float uvScale[2], uvOffset[2];
		float greenSign, pbrGamma;
		float lightAmbient, lightDirect, crownNormalBlend, pad;
	};

	float dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

	std::string texturePath(std::string p)
	{
		for (auto& c : p)
			c = c == '/' ? '\\' : static_cast<char>(tolower(static_cast<unsigned char>(c)));
		while (!p.empty() && p.front() == '\\')
			p.erase(0, 1);
		if (p.starts_with("data\\"))
			p.erase(0, 5);
		if (!p.empty() && !p.starts_with("textures\\"))
			p = "textures\\" + p;
		return p;
	}

	ComPtr<ID3DBlob> compile(const char* entry, const char* target)
	{
		ComPtr<ID3DBlob> code, errors;
		const HRESULT hr = D3DCompile(kShader, sizeof(kShader) - 1, "ViewBaker.hlsl", nullptr, nullptr, entry, target,
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
		if (FAILED(hr))
			throw std::runtime_error(std::format("shader {}: {}", entry,
				errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : "D3DCompile failed"));
		return code;
	}

	// Covered samples a pixel needs so that the covered pixels add up to the exact coverage of a
	// supersampled w x h image times 'gain'.
	uint32_t coverageCut(const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h, uint32_t ss, float gain)
	{
		std::vector<size_t> pixels(size_t(ss) * ss + 1);  // by covered samples
		for (uint32_t y = 0; y < h; ++y)
			for (uint32_t x = 0; x < w; ++x) {
				uint32_t n = 0;
				for (uint32_t sy = 0; sy < ss; ++sy)
					for (uint32_t sx = 0; sx < ss; ++sx)
						n += rgba[(size_t(y * ss + sy) * w * ss + x * ss + sx) * 4 + 3] != 0;
				++pixels[n];
			}
		double target = 0;
		for (size_t n = 1; n < pixels.size(); ++n)
			target += double(n) * pixels[n] / (ss * ss);
		target *= gain;
		size_t covered = 0;
		uint32_t best = ss * ss;
		double bestError = 1e300;
		for (uint32_t n = ss * ss; n > 0; --n) {
			covered += pixels[n];
			if (const double error = std::abs(double(covered) - target); error < bestError)
				bestError = error, best = n;
		}
		return best;
	}

	struct Target {
		ComPtr<ID3D11Texture2D> tex, staging;
		ComPtr<ID3D11RenderTargetView> rtv;
	};
}

Vec3 View::right() const
{
	return {dir[1] * up[2] - dir[2] * up[1], dir[2] * up[0] - dir[0] * up[2], dir[0] * up[1] - dir[1] * up[0]};
}

struct ViewBaker::State {
	Gpu::Impl& g;
	TextureReader read;
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11PixelShader> ps;
	ComPtr<ID3D11InputLayout> layout;
	ComPtr<ID3D11Buffer> viewCb, matCb;
	ComPtr<ID3D11SamplerState> sampler;
	ComPtr<ID3D11RasterizerState> raster;
	ComPtr<ID3D11DepthStencilState> depthState;
	ComPtr<ID3D11ShaderResourceView> white, flat;
	std::unordered_map<std::string, ComPtr<ID3D11ShaderResourceView>> textures;
	std::vector<std::string> missing;

	State(Gpu::Impl& gpu, TextureReader r) : g(gpu), read(std::move(r))
	{
		auto& dev = *g.device.Get();
		auto vsCode = compile("vs", "vs_5_0");
		auto psCode = compile("ps", "ps_5_0");
		check(dev.CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs), "CreateVertexShader");
		check(dev.CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps), "CreatePixelShader");
		const D3D11_INPUT_ELEMENT_DESC elems[] = {
			{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, pos), D3D11_INPUT_PER_VERTEX_DATA, 0},
			{"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, nrm), D3D11_INPUT_PER_VERTEX_DATA, 0},
			{"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vertex, uv), D3D11_INPUT_PER_VERTEX_DATA, 0},
			{"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, col), D3D11_INPUT_PER_VERTEX_DATA, 0},
			{"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, offsetof(Vertex, shade), D3D11_INPUT_PER_VERTEX_DATA, 0},
		};
		check(dev.CreateInputLayout(elems, 5, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout), "CreateInputLayout");
		viewCb = constants(sizeof(ViewCB));
		matCb = constants(sizeof(MatCB));

		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.MaxAnisotropy = 8;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		check(dev.CreateSamplerState(&sd, &sampler), "CreateSamplerState");
		D3D11_RASTERIZER_DESC rd{};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;  // cards are often two-sided; closed meshes are resolved by depth
		rd.DepthClipEnable = TRUE;
		check(dev.CreateRasterizerState(&rd, &raster), "CreateRasterizerState");
		D3D11_DEPTH_STENCIL_DESC dd{};
		dd.DepthEnable = TRUE;
		dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		dd.DepthFunc = D3D11_COMPARISON_LESS;
		check(dev.CreateDepthStencilState(&dd, &depthState), "CreateDepthStencilState");
		white = solid(0xFFFFFFFF);
		flat = solid(0xFFFF8080);  // (0.5, 0.5, 1) in RGBA8 little-endian: R=0x80 G=0x80 B=0xFF
	}

	ComPtr<ID3D11Buffer> constants(UINT size)
	{
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = (size + 15) & ~15u;
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		ComPtr<ID3D11Buffer> b;
		check(g.device->CreateBuffer(&bd, nullptr, &b), "CreateBuffer (constants)");
		return b;
	}

	ComPtr<ID3D11ShaderResourceView> solid(uint32_t rgba)
	{
		D3D11_TEXTURE2D_DESC td{};
		td.Width = td.Height = 1;
		td.MipLevels = td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA init{&rgba, 4, 4};
		ComPtr<ID3D11Texture2D> t;
		ComPtr<ID3D11ShaderResourceView> v;
		check(g.device->CreateTexture2D(&td, &init, &t), "CreateTexture2D (solid)");
		check(g.device->CreateShaderResourceView(t.Get(), nullptr, &v), "CreateShaderResourceView (solid)");
		return v;
	}

	// nullptr when the texture is missing or unreadable.
	ID3D11ShaderResourceView* texture(const std::string& raw)
	{
		if (raw.empty())
			return nullptr;
		const std::string path = texturePath(raw);
		auto it = textures.find(path);
		if (it == textures.end()) {
			ComPtr<ID3D11ShaderResourceView> srv;
			if (auto bytes = read(path)) {
				DirectX::TexMetadata meta;
				DirectX::ScratchImage img;
				if (SUCCEEDED(DirectX::LoadFromDDSMemory(bytes->data(), bytes->size(), DirectX::DDS_FLAGS_NONE, &meta, img)))
					DirectX::CreateShaderResourceView(g.device.Get(), img.GetImages(), img.GetImageCount(), meta, &srv);
			}
			if (!srv)
				missing.push_back(path);
			it = textures.emplace(path, srv).first;
		}
		return it->second.Get();
	}

	Target target(UINT w, UINT h, DXGI_FORMAT f)
	{
		Target t;
		D3D11_TEXTURE2D_DESC td{};
		td.Width = w;
		td.Height = h;
		td.MipLevels = td.ArraySize = 1;
		td.Format = f;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET;
		check(g.device->CreateTexture2D(&td, nullptr, &t.tex), "CreateTexture2D (target)");
		check(g.device->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv), "CreateRenderTargetView");
		td.Usage = D3D11_USAGE_STAGING;
		td.BindFlags = 0;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		check(g.device->CreateTexture2D(&td, nullptr, &t.staging), "CreateTexture2D (staging)");
		return t;
	}

	// Copies a target to CPU memory, rows packed.
	template <class T>
	std::vector<T> readback(const Target& t, UINT w, UINT h, UINT perPixel)
	{
		g.context->CopyResource(t.staging.Get(), t.tex.Get());
		D3D11_MAPPED_SUBRESOURCE m{};
		check(g.context->Map(t.staging.Get(), 0, D3D11_MAP_READ, 0, &m), "Map");
		std::vector<T> out(size_t(w) * h * perPixel);
		for (UINT y = 0; y < h; ++y)
			std::memcpy(&out[size_t(y) * w * perPixel], static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, size_t(w) * perPixel * sizeof(T));
		g.context->Unmap(t.staging.Get(), 0);
		return out;
	}
};

ViewBaker::ViewBaker(Gpu& gpu, TextureReader read) : s_(std::make_unique<State>(gpu.impl(), std::move(read))) {}
ViewBaker::~ViewBaker() = default;

const std::vector<std::string>& ViewBaker::missingTextures() const { return s_->missing; }

std::vector<BakedView> ViewBaker::bake(const std::vector<nif::Mesh>& meshes, const std::vector<View>& views, const BakeSettings& cfg)
{
	std::vector<PartView> parts;
	for (auto& v : views)
		parts.push_back({v, {}, 0});
	return bakeParts(meshes, parts, cfg);
}

std::vector<BakedView> ViewBaker::bakeParts(const std::vector<nif::Mesh>& meshes, const std::vector<PartView>& parts, const BakeSettings& cfg)
{
	auto& g = s_->g;
	auto* ctx = g.context.Get();

	// Geometry, uploaded once for all views.
	struct Draw {
		size_t mesh;
		ComPtr<ID3D11Buffer> vb, ib;  // ib: every triangle; null when each part brings its own
		UINT indices;
		MatCB mat;
		ID3D11ShaderResourceView* diffuse;
		ID3D11ShaderResourceView* normal;
	};
	auto indexBuffer = [&](const std::array<uint32_t, 3>* triangles, size_t count) {
		D3D11_BUFFER_DESC bd{};
		bd.Usage = D3D11_USAGE_IMMUTABLE;
		bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		bd.ByteWidth = static_cast<UINT>(count * 12);
		D3D11_SUBRESOURCE_DATA init{triangles};
		ComPtr<ID3D11Buffer> ib;
		check(g.device->CreateBuffer(&bd, &init, &ib), "CreateBuffer (indices)");
		return ib;
	};
	const bool wholeModel = std::ranges::any_of(parts, [](const PartView& p) { return p.triangles.empty(); });
	std::vector<Draw> draws;
	const CrownInfo crown = crownBounds(meshes);
	const auto shades = crownShade(meshes, cfg.crownOcclusion);
	for (size_t mi = 0; mi < meshes.size(); ++mi) {
		const auto& m = meshes[mi];
		if (m.positions.empty() || m.triangles.empty())
			continue;
		const auto& mt = m.material;
		std::vector<Vertex> verts(m.positions.size());
		for (size_t i = 0; i < verts.size(); ++i) {
			auto& v = verts[i];
			std::copy_n(m.positions[i].data(), 3, v.pos);
			if (!m.normals.empty())
				std::copy_n(m.normals[i].data(), 3, v.nrm);
			if (!m.uvs.empty())
				std::copy_n(m.uvs[i].data(), 2, v.uv);
			if (!m.colors.empty())
				std::copy_n(m.colors[i].data(), 4, v.col);
			else
				std::fill_n(v.col, 4, 1.0f);
			v.shade = shades[mi][i];
		}
		Draw d{};
		d.mesh = mi;
		D3D11_BUFFER_DESC bd{};
		bd.Usage = D3D11_USAGE_IMMUTABLE;
		bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
		bd.ByteWidth = static_cast<UINT>(verts.size() * sizeof(Vertex));
		D3D11_SUBRESOURCE_DATA init{verts.data()};
		check(g.device->CreateBuffer(&bd, &init, &d.vb), "CreateBuffer (vertices)");
		if (wholeModel)
			d.ib = indexBuffer(m.triangles.data(), m.triangles.size());
		d.indices = static_cast<UINT>(m.triangles.size() * 3);

		const bool alphaTest = mt.hasAlpha && (mt.alphaFlags & 0x200);
		const bool alphaBlend = mt.hasAlpha && (mt.alphaFlags & 0x1);
		d.mat.alphaRef = alphaTest ? mt.alphaThreshold / 255.0f : alphaBlend ? 0.5f : -1.0f;
		d.mat.flags = (alphaTest || alphaBlend ? kAlphaTest : 0) | (!m.colors.empty() && (mt.flags2 & kSlsf2VertexColors) ? kVertexColor : 0) |
			(!m.colors.empty() && (mt.flags1 & kSlsf1VertexAlpha) && !(mt.flags2 & kSlsf2TreeAnim) ? kVertexAlpha : 0) | (mt.flags1 & kSlsf1ModelSpaceNormals ? kModelSpace : 0) |
			(m.normals.empty() ? 0 : kHasNormals);
		std::copy_n(mt.uvScale.data(), 2, d.mat.uvScale);
		std::copy_n(mt.uvOffset.data(), 2, d.mat.uvOffset);
		d.mat.greenSign = cfg.greenUp ? -1.0f : 1.0f;
		d.mat.pbrGamma = nif::isPbrTexture(mt.textures[0]) ? cfg.pbrAlbedoGamma : 0.0f;
		d.mat.lightAmbient = cfg.lightAmbient;
		d.mat.lightDirect = cfg.lightDirect;
		d.mat.crownNormalBlend = (crown.valid && isLeafMesh(mt)) ? cfg.crownNormalBlend : 0.0f;
		d.diffuse = s_->texture(mt.textures[0]);
		d.normal = s_->texture(mt.textures[1]);
		if (d.normal)
			d.mat.flags |= kNormalMap;
		draws.push_back(std::move(d));
	}

	// View rectangles: tight bounds, one pixel density for all views, padding, sizes in
	// multiples of 4 (block compression).
	std::vector<ViewRect> rects;
	float maxExtent = 0;
	for (auto& part : parts) {
		const View& v = part.view;
		const Vec3 r = v.right();
		ViewRect rc{1e30f, -1e30f, 1e30f, -1e30f, 1e30f, -1e30f};
		auto add = [&](const Vec3& p) {
			const float x = dot(p, r), y = dot(p, v.up), z = dot(p, v.dir);
			rc.left = std::min(rc.left, x), rc.right = std::max(rc.right, x);
			rc.bottom = std::min(rc.bottom, y), rc.top = std::max(rc.top, y);
			rc.zNear = std::min(rc.zNear, z), rc.zFar = std::max(rc.zFar, z);
		};
		if (cfg.sphere) {
			const auto& s = *cfg.sphere;
			const Vec3 c{s[0], s[1], s[2]};
			const float x = dot(c, r), y = dot(c, v.up), z = dot(c, v.dir);
			rc = {x - s[3], x + s[3], y - s[3], y + s[3], z - s[3], z + s[3]};
		} else if (cfg.bounds) {
			const auto& b = *cfg.bounds;
			for (int c = 0; c < 8; ++c)
				add({b[c & 1][0], b[(c >> 1) & 1][1], b[(c >> 2) & 1][2]});
		} else if (!part.triangles.empty()) {
			for (size_t mi = 0; mi < part.triangles.size(); ++mi)
				for (uint32_t t : part.triangles[mi])
					for (uint32_t i : meshes[mi].triangles[t])
						add(meshes[mi].positions[i]);
			if (rc.left > rc.right)
				rc = {};
		} else
			for (auto& m : meshes)
				for (auto& p : m.positions)
					add(p);
		maxExtent = std::max({maxExtent, rc.right - rc.left, rc.top - rc.bottom});
		rects.push_back(rc);
	}
	if (maxExtent <= 0)
		return {};
	const float density = cfg.pixelsPerUnit > 0 ? cfg.pixelsPerUnit : (cfg.maxSize - 2.0f * cfg.padding) / maxExtent;

	std::vector<BakedView> out;
	for (size_t vi = 0; vi < parts.size(); ++vi) {
		const PartView& part = parts[vi];
		const View& v = part.view;
		ViewRect rc = rects[vi];
		auto fit = [&](float& lo, float& hi) {
			const uint32_t px = (static_cast<uint32_t>(std::ceil((hi - lo) * density)) + 2 * cfg.padding + 3) & ~3u;
			const float extra = (px / density - (hi - lo)) / 2;
			lo -= extra, hi += extra;
			return std::max(px, 4u);
		};
		const uint32_t w = fit(rc.left, rc.right), h = fit(rc.bottom, rc.top);
		const float dz = std::max(rc.zFar - rc.zNear, 1.0f) * 0.01f;
		rc.zNear -= dz, rc.zFar += dz;
		const UINT W = w * cfg.supersample, H = h * cfg.supersample;

		Target color = s_->target(W, H, DXGI_FORMAT_R8G8B8A8_UNORM);
		Target normal = s_->target(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT);
		Target depth = s_->target(W, H, DXGI_FORMAT_R32_FLOAT);
		D3D11_TEXTURE2D_DESC zd{};
		zd.Width = W;
		zd.Height = H;
		zd.MipLevels = zd.ArraySize = 1;
		zd.Format = DXGI_FORMAT_D32_FLOAT;
		zd.SampleDesc.Count = 1;
		zd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
		ComPtr<ID3D11Texture2D> zt;
		ComPtr<ID3D11DepthStencilView> dsv;
		check(g.device->CreateTexture2D(&zd, nullptr, &zt), "CreateTexture2D (depth)");
		check(g.device->CreateDepthStencilView(zt.Get(), nullptr, &dsv), "CreateDepthStencilView");

		const float zero[4]{}, far4[4]{rc.zFar, 0, 0, 0};
		ctx->ClearRenderTargetView(color.rtv.Get(), zero);
		ctx->ClearRenderTargetView(normal.rtv.Get(), zero);
		ctx->ClearRenderTargetView(depth.rtv.Get(), far4);
		ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
		ID3D11RenderTargetView* rtvs[] = {color.rtv.Get(), normal.rtv.Get(), depth.rtv.Get()};
		ctx->OMSetRenderTargets(3, rtvs, dsv.Get());
		ctx->OMSetDepthStencilState(s_->depthState.Get(), 0);
		const D3D11_VIEWPORT vp{0, 0, float(W), float(H), 0, 1};
		ctx->RSSetViewports(1, &vp);
		ctx->RSSetState(s_->raster.Get());
		ctx->IASetInputLayout(s_->layout.Get());
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->VSSetShader(s_->vs.Get(), nullptr, 0);
		ctx->PSSetShader(s_->ps.Get(), nullptr, 0);
		ID3D11Buffer* cbs[] = {s_->viewCb.Get(), s_->matCb.Get()};
		ctx->VSSetConstantBuffers(0, 2, cbs);
		ctx->PSSetConstantBuffers(0, 2, cbs);
		ctx->PSSetSamplers(0, 1, s_->sampler.GetAddressOf());

		const Vec3 r = v.right();
		ViewCB vc{{r[0], r[1], r[2], 0}, {v.up[0], v.up[1], v.up[2], 0}, {v.dir[0], v.dir[1], v.dir[2], 0},
			{rc.left, rc.right, rc.bottom, rc.top}, {rc.zNear, rc.zFar, 0, 0},
			{crown.lo[0], crown.lo[1], crown.lo[2], 0}, {crown.hi[0], crown.hi[1], crown.hi[2], 0},
			{crown.centre[0], crown.centre[1], crown.centre[2], 0}, {crown.radius[0], crown.radius[1], crown.radius[2], 0}};
		ctx->UpdateSubresource(s_->viewCb.Get(), 0, nullptr, &vc, 0, 0);
		for (auto& d : draws) {
			ID3D11Buffer* ib = d.ib.Get();
			UINT indices = d.indices;
			ComPtr<ID3D11Buffer> partIb;
			if (!part.triangles.empty()) {
				if (d.mesh >= part.triangles.size() || part.triangles[d.mesh].empty())
					continue;
				std::vector<std::array<uint32_t, 3>> tris;
				tris.reserve(part.triangles[d.mesh].size());
				for (uint32_t t : part.triangles[d.mesh])
					tris.push_back(meshes[d.mesh].triangles[t]);
				partIb = indexBuffer(tris.data(), tris.size());
				ib = partIb.Get();
				indices = static_cast<UINT>(tris.size() * 3);
			}
			ctx->UpdateSubresource(s_->matCb.Get(), 0, nullptr, &d.mat, 0, 0);
			ID3D11ShaderResourceView* srvs[] = {d.diffuse ? d.diffuse : s_->white.Get(), d.normal ? d.normal : s_->flat.Get()};
			ctx->PSSetShaderResources(0, 2, srvs);
			const UINT stride = sizeof(Vertex), offset = 0;
			ctx->IASetVertexBuffers(0, 1, d.vb.GetAddressOf(), &stride, &offset);
			ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R32_UINT, 0);
			ctx->DrawIndexed(indices, 0, 0);
		}
		ctx->OMSetRenderTargets(0, nullptr, nullptr);

		const auto c8 = s_->readback<uint8_t>(color, W, H, 4);
		const auto n16 = s_->readback<uint16_t>(normal, W, H, 4);
		const auto z32 = s_->readback<float>(depth, W, H, 1);

		// Resolve: coverage = share of covered samples (or all or nothing past
		// coverageThreshold); colour and normal averaged over covered samples only, depth = nearest.
		BakedView bv{v, rc, Image(w, h), Image(w, h), FloatImage{w, h, std::vector<float>(size_t(w) * h, rc.zFar)}};
		const uint32_t ss = cfg.supersample;
		const bool hardCut = part.coverageGain > 0 || cfg.coverageThreshold > 0;
		const float minSamples = part.coverageGain > 0 ? static_cast<float>(coverageCut(c8, w, h, ss, part.coverageGain)) : cfg.coverageThreshold * (ss * ss);
		for (uint32_t y = 0; y < h; ++y)
			for (uint32_t x = 0; x < w; ++x) {
				float col[3]{}, nrm[3]{}, zmin = rc.zFar;
				uint32_t n = 0;
				for (uint32_t sy = 0; sy < ss; ++sy)
					for (uint32_t sx = 0; sx < ss; ++sx) {
						const size_t i = (size_t(y * ss + sy) * W + x * ss + sx);
						if (!c8[i * 4 + 3])
							continue;
						++n;
						for (int c = 0; c < 3; ++c) {
							col[c] += c8[i * 4 + c];
							nrm[c] += DirectX::PackedVector::XMConvertHalfToFloat(n16[i * 4 + c]) * 2 - 1;
						}
						zmin = std::min(zmin, z32[i]);
					}
				if (!n || (hardCut && n < minSamples))
					continue;
				uint8_t* pc = bv.color.at(x, y);
				uint8_t* pn = bv.normal.at(x, y);
				const float len = std::max(std::sqrt(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]), 1e-6f);
				const uint8_t a = hardCut ? 255 : static_cast<uint8_t>((n * 255 + ss * ss / 2) / (ss * ss));
				for (int c = 0; c < 3; ++c) {
					pc[c] = static_cast<uint8_t>(col[c] / n + 0.5f);
					pn[c] = static_cast<uint8_t>(std::clamp((nrm[c] / len) * 0.5f + 0.5f, 0.0f, 1.0f) * 255 + 0.5f);
				}
				pc[3] = pn[3] = a;
				bv.depth.data[size_t(y) * w + x] = zmin;
			}
		dilate({&bv.color, &bv.normal}, cfg.dilatePasses);
		out.push_back(std::move(bv));
	}
	return out;
}

}
