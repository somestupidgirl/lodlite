#pragma once
// Private to the render module: the D3D objects and shared HLSL behind ViewBaker's bakes
// (ViewBaker.cpp) and its renders with the game's lighting (GameShading.cpp).
#include "ViewBaker.h"
#include "CrownShade.h"
#include "GpuImpl.h"

#include <DirectXTex.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>

namespace lodlite::render {

// Constants, vertex layout and vertex shader of every model draw.
inline constexpr char kModelVertexShader[] = R"hlsl(
cbuffer ViewCB : register(b0) {
	float4 vRight, vUp, vDir;
	float4 rect;   // left, right, bottom, top
	float4 range;  // near, far
	float4 crownLo, crownHi;          // leaf crown AABB in model space
	float4 crownCentre, crownRadius;  // leaf crown centre & half-extents in model space
	float4 crownReach[4];             // CrownInfo::reach
};
cbuffer MatCB : register(b1) {
	float alphaRef; uint flags; float2 uvScale;
	float2 uvOffset; float greenSign; float pbrGamma;
	float lightAmbient; float lightDirect; float crownNormalBlend; float crownLift;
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
)hlsl";

enum : uint32_t { kAlphaTest = 1, kVertexColor = 2, kVertexAlpha = 4, kNormalMap = 8, kModelSpace = 16, kHasNormals = 32 };
// Shader flags as stored in BSLightingShaderProperty.
inline constexpr uint32_t kSlsf1VertexAlpha = 0x8, kSlsf1ModelSpaceNormals = 0x1000;
inline constexpr uint32_t kSlsf2VertexColors = 0x20;
// Tree_Anim: vertex alpha holds the wind sway weight (BSLeafAnimNode trees), not opacity.
inline constexpr uint32_t kSlsf2TreeAnim = 0x20000000;

struct Vertex {
	float pos[3], nrm[3], uv[2], col[4], shade;
};
struct ViewCB {
	float right[4], up[4], dir[4], rect[4], range[4];
	float crownLo[4], crownHi[4], crownCentre[4], crownRadius[4];
	float crownReach[CrownInfo::kLevels];
};
struct MatCB {
	float alphaRef;
	uint32_t flags;
	float uvScale[2], uvOffset[2];
	float greenSign, pbrGamma;
	float lightAmbient, lightDirect, crownNormalBlend, crownLift;
};

inline float dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

inline std::string texturePath(std::string p)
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

inline ComPtr<ID3DBlob> compileShader(const std::string& source, const char* entry, const char* target)
{
	ComPtr<ID3DBlob> code, errors;
	const HRESULT hr = D3DCompile(source.data(), source.size(), "ViewBaker.hlsl", nullptr, nullptr, entry, target,
		D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
	if (FAILED(hr))
		throw std::runtime_error(std::format("shader {}: {}", entry,
			errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : "D3DCompile failed"));
	return code;
}

struct Target {
	ComPtr<ID3D11Texture2D> tex, staging;
	ComPtr<ID3D11RenderTargetView> rtv;
};

struct ViewBaker::State {
	Gpu::Impl& g;
	TextureReader read;
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11PixelShader> bakePs, gamePs;  // made on first use
	ComPtr<ID3D11Buffer> gameMatCb, gameLightCb;
	ComPtr<ID3D11InputLayout> layout;
	ComPtr<ID3D11Buffer> viewCb, matCb;
	ComPtr<ID3D11SamplerState> sampler;
	ComPtr<ID3D11RasterizerState> raster;
	ComPtr<ID3D11DepthStencilState> depthState;
	ComPtr<ID3D11ShaderResourceView> white, flat, black, rough;
	std::unordered_map<std::string, ComPtr<ID3D11ShaderResourceView>> textures;
	std::vector<std::string> missing;

	struct Draw {
		size_t mesh;
		ComPtr<ID3D11Buffer> vb, ib;  // ib: every triangle; null when each part brings its own
		UINT indices;
		MatCB mat;
		ID3D11ShaderResourceView* diffuse;
		ID3D11ShaderResourceView* normal;
	};

	State(Gpu::Impl& gpu, TextureReader r) : g(gpu), read(std::move(r))
	{
		auto& dev = *g.device.Get();
		auto vsCode = compileShader(kModelVertexShader, "vs", "vs_5_0");
		check(dev.CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs), "CreateVertexShader");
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
		black = solid(0x00000000);
		rough = solid(0xFFFF00FF);  // PBR surface with no map: rough, not metal, not occluded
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

	ComPtr<ID3D11Buffer> indexBuffer(const std::array<uint32_t, 3>* triangles, size_t count)
	{
		D3D11_BUFFER_DESC bd{};
		bd.Usage = D3D11_USAGE_IMMUTABLE;
		bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		bd.ByteWidth = static_cast<UINT>(count * 12);
		D3D11_SUBRESOURCE_DATA init{triangles};
		ComPtr<ID3D11Buffer> ib;
		check(g.device->CreateBuffer(&bd, &init, &ib), "CreateBuffer (indices)");
		return ib;
	}

	// Vertices, material and textures of each shape. wholeModel: with its triangles too, else each
	// draw brings its own.
	std::vector<Draw> upload(const std::vector<nif::Mesh>& meshes, const BakeSettings& cfg, const CrownInfo& crown, bool wholeModel)
	{
		std::vector<Draw> draws;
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
			d.mat.crownLift = cfg.crownLift;
			d.diffuse = texture(mt.textures[0]);
			d.normal = texture(mt.textures[1]);
			if (d.normal)
				d.mat.flags |= kNormalMap;
			draws.push_back(std::move(d));
		}
		return draws;
	}
};

}
