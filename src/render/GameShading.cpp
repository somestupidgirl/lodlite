// ViewBaker::shade: the game's lighting for a full model and for the object LOD that replaces it.
// The formulas follow Community Shaders (Lighting.hlsl, LightingEval.hlsli, PBR.hlsli) with its default
// colour handling (Linear Lighting off), which for plain materials is the stock game's shader too.
#include "ViewBakerState.h"

#include <algorithm>
#include <cmath>

namespace lodlite::render {

namespace {
	constexpr size_t kLightsPerPass = 4;

	constexpr char kGamePixelShader[] = R"hlsl(
cbuffer GameMatCB : register(b2) {
	uint surface; uint terms; float softLighting; float rimPower;
	float3 specularColor; float shininess;
	float3 subsurfaceColor; float subsurfaceOpacity;
	float roughnessScale; float specularLevel; float vertexOcclusion; float gamePad;
};
cbuffer LightCB : register(b3) {
	float4 sun[4];  // camera space, toward the sun; w = its light
	float4 ambient;
};
Texture2D glowTex : register(t2);   // soft / rim light colour
Texture2D rmaosTex : register(t3);  // roughness, metallic, occlusion, specular level
Texture2D backTex : register(t4);   // back light colour, or PBR subsurface colour + thickness

static const uint kLod = 1, kPbr = 2, kTreeAnim = 4, kSpecular = 8, kSoft = 16, kRim = 32, kBack = 64, kSubsurface = 128;
static const float PI = 3.14159265;

struct GameOut { float4 lit[4] : SV_Target0; };

float soft01(float x) { x = saturate(x); return x * x * (3 - 2 * x); }

float2 envBrdf(float roughness, float NdotV) {
	float4 r = roughness * float4(-1, -0.0275, -0.572, 0.022) + float4(1, 0.0425, 1.04, -0.04);
	float a004 = min(r.x * r.x, exp2(-9.28 * NdotV)) * r.x + r.y;
	return float2(-1.04, 1.04) * a004 + r.zw;
}

float3 multiBounceAo(float3 base, float ao) {
	float3 a = 2.0404 * base - 0.3324, b = -4.7951 * base + 0.6417, c = 2.7552 * base + 0.6903;
	return max(ao, ((ao * a + b) * ao + c) * ao);
}

GameOut game(PSIn i, bool clockwise : SV_IsFrontFace) {
	float4 d = diffuseTex.Sample(samp, i.uv);
	float a = d.a;
	if (flags & kVertexAlpha) a *= i.col.a;
	if (flags & kAlphaTest) clip(a - alphaRef);
	float3 vertexColor = (flags & kVertexColor) ? i.col.rgb : 1;

	float3 dpx = ddx(i.cam), dpy = ddy(i.cam);
	float3 geo = normalize(-cross(dpx, dpy));
	float3 n = (flags & kHasNormals) ? normalize(i.nrm) : geo;
	if ((terms & kLod) && clockwise) discard;  // single-sided, as in game: a card is two quads back to back
	float gloss = 1;
	if (flags & kNormalMap) {
		float4 map = normalTex.Sample(samp, i.uv);
		float3 t = map.xyz * 2 - 1;
		gloss = map.a;
		if (flags & kModelSpace)
			n = normalize(toCam(t));
		else {
			float2 duvx = ddx(i.uv), duvy = ddy(i.uv);
			float det = duvx.x * duvy.y - duvx.y * duvy.x;
			if (abs(det) > 1e-12) {
				float3 T = (dpx * duvy.y - dpy * duvx.y) / det, B = (dpy * duvx.x - dpx * duvy.x) / det;
				T -= n * dot(T, n), B -= n * dot(B, n);
				if (dot(T, T) > 1e-12 && dot(B, B) > 1e-12) {
					if (!(terms & kLod)) t.z = max(t.z, sqrt(saturate(1.0 - dot(t.xy, t.xy))));
					n = normalize(normalize(T) * t.x + normalize(B) * (t.y * greenSign) + n * t.z);
				}
			}
		}
	}
	if (terms & kTreeAnim) n.z = abs(n.z);
	const float3 V = float3(0, 0, 1);
	const float NdotV = saturate(n.z);

	GameOut o;
	if (terms & kPbr) {
		float3 vc = pow(max(vertexColor, 0), 2.2);
		float darkest = max(max(vc.r, vc.g), vc.b);
		vc *= lerp(1 / max(darkest, 0.001), 1, vertexOcclusion);
		float3 base = pow(max(d.rgb, 0) * vc, 1 / 2.2);
		float4 rmaos = rmaosTex.Sample(samp, i.uv) * float4(roughnessScale, 1, 1, specularLevel);
		float roughness = clamp(rmaos.x, 0.04, 1), metallic = saturate(rmaos.y);
		float3 F0 = lerp(rmaos.www, pow(base, 2.2), metallic);
		base *= 1 - metallic;
		float3 through = 0;
		if (terms & kSubsurface) {
			float4 s = backTex.Sample(samp, i.uv);
			through = pow(max(pow(subsurfaceColor * pow(max(s.rgb, 0), 1 / 2.2), 2.2) * vc, 0), 1 / 2.2) * (1 - saturate(subsurfaceOpacity * s.a));
		}
		float2 env = envBrdf(roughness, NdotV);
		float3 envWeight = F0 * env.x + env.y;
		float3 diffuseWeight = (base + through / PI) * (1 - envWeight) * multiBounceAo(base, rmaos.z);
		[unroll] for (int k = 0; k < 4; ++k) {
			float3 L = sun[k].xyz, H = normalize(V + L);
			float NdotL = dot(n, L), NL = clamp(NdotL, 1e-5, 1), NV = saturate(abs(n.z) + 1e-5), NH = saturate(dot(n, H)), VH = saturate(dot(V, H));
			float al = roughness * roughness, a2 = al * al, dd = NH * NH * (a2 - 1) + 1;
			float D = a2 / (PI * dd * dd);
			float vis = 0.5 / max(NL * (NV * (1 + al) + al) + NV * (NL * (1 + al) + al), 1e-6);
			float Fc = pow(1 - VH, 5);
			float3 F = Fc + (1 - Fc) * F0, kD = 1 - F;
			float passes = (terms & kTreeAnim) ? saturate(-NdotL) : lerp(saturate(NL), 1, exp2(saturate(-dot(V, L)) * 12.234 - 12.234)) * 0.5;
			float3 color = sun[k].w * kD * (base * NL + through * passes) + ambient.x * diffuseWeight;
			float3 specular = D * vis * F * NL * PI * sun[k].w;
			o.lit[k] = float4(pow(max(color * 0.65, 0), 1.6) + specular * 0.65 + pow(ambient.x * 0.65, 1.6) * envWeight, surface);
		}
	} else {
		float3 softMask = glowTex.Sample(samp, i.uv).rgb, backMask = backTex.Sample(samp, i.uv).rgb;
		[unroll] for (int k = 0; k < 4; ++k) {
			float3 L = sun[k].xyz;
			float NdotL = dot(n, L);
			float3 light = saturate(NdotL);
			if (terms & kSoft) light += saturate(soft01((softLighting + NdotL) / (1 + softLighting)) - soft01(NdotL)) * softMask;
			if (terms & kRim) light += pow(max(1 - NdotV, 1e-5), rimPower) * saturate(-L.z) * softMask;
			if (terms & kBack) light += saturate(-NdotL) * backMask;
			float3 color = d.rgb * vertexColor * (sun[k].w * light + ambient.x);
			float3 specular = 0;
			if (terms & kSpecular) specular = pow(max(saturate(dot(normalize(V + L), n)), 1e-5), shininess) * specularColor * gloss * sun[k].w;
			o.lit[k] = float4(pow(max(color, 0), 1.6) + specular, surface);
		}
	}
	return o;
}
)hlsl";

	enum Terms : uint32_t { kLod = 1, kPbr = 2, kTreeAnim = 4, kSpecular = 8, kSoft = 16, kRim = 32, kBack = 64, kSubsurface = 128 };

	struct GameMatCB {
		uint32_t surface, terms;
		float softLighting, rimPower;
		float specularColor[3], shininess;
		float subsurfaceColor[3], subsurfaceOpacity;
		float roughnessScale, specularLevel, vertexOcclusion, pad;
	};
	struct LightCB {
		float sun[kLightsPerPass][4];
		float ambient[4];
	};

	GameMatCB gameMaterial(const nif::Material& m, ShadedAs as, float vertexOcclusion)
	{
		GameMatCB cb{};
		cb.vertexOcclusion = vertexOcclusion;
		cb.surface = isLeafMesh(m) ? LitImage::Leaf : LitImage::Wood;
		if (as == ShadedAs::ObjectLod) {
			cb.terms = kLod;
			return cb;
		}
		cb.terms = m.flags2 & kSlsf2TreeAnim ? kTreeAnim : 0u;
		if (nif::isPbrTexture(m.textures[0])) {
			cb.terms |= kPbr | (m.pbr.subsurface && !m.textures[7].empty() ? kSubsurface : 0u);
			std::copy_n(m.pbr.subsurfaceColor.data(), 3, cb.subsurfaceColor);
			cb.subsurfaceOpacity = m.pbr.subsurfaceOpacity;
			cb.roughnessScale = m.pbr.roughnessScale;
			cb.specularLevel = m.pbr.specularLevel;
			return cb;
		}
		cb.terms |= (m.flags1 & 0x1 ? kSpecular : 0u) | (m.flags2 & 0x02000000 ? kSoft : 0u) | (m.flags2 & 0x04000000 ? kRim : 0u) |
			(m.flags2 & 0x08000000 && !m.textures[7].empty() ? kBack : 0u);
		if (m.textures[2].empty())
			cb.terms &= ~(kSoft | kRim);
		cb.softLighting = m.softLighting;
		cb.rimPower = m.rimPower;
		for (int c = 0; c < 3; ++c)
			cb.specularColor[c] = m.specular[c] * m.specularStrength;
		cb.shininess = m.glossiness;
		return cb;
	}
}

Vec3 GameLight::towardSun(const View& view) const
{
	const float level = std::max(std::hypot(view.dir[0], view.dir[1]), 1e-6f);
	const float ax = view.dir[0] / level, ay = view.dir[1] / level;  // away from the viewer; right is (ay, -ax)
	const float back = -std::cos(bearing), right = std::sin(bearing), flat = std::cos(elevation);
	return {flat * (back * ax + right * ay), flat * (back * ay - right * ax), std::sin(elevation)};
}

std::vector<std::vector<LitImage>> ViewBaker::shade(const std::vector<nif::Mesh>& meshes, const std::vector<View>& views, const std::vector<GameLight>& lights,
	const ShadeSettings& cfg)
{
	auto& g = s_->g;
	auto* ctx = g.context.Get();
	if (!s_->gamePs) {
		auto code = compileShader(std::string(kModelVertexShader) + kGamePixelShader, "game", "ps_5_0");
		check(g.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &s_->gamePs), "CreatePixelShader");
		s_->gameMatCb = s_->constants(sizeof(GameMatCB));
		s_->gameLightCb = s_->constants(sizeof(LightCB));
	}

	std::array<Vec3, 2> box{Vec3{1e30f, 1e30f, 1e30f}, Vec3{-1e30f, -1e30f, -1e30f}};
	if (cfg.bounds)
		box = *cfg.bounds;
	else
		for (auto& m : meshes)
			for (auto& t : m.triangles)
				for (uint32_t i : t)
					for (int c = 0; c < 3; ++c)
						box[0][c] = std::min(box[0][c], m.positions[i][c]), box[1][c] = std::max(box[1][c], m.positions[i][c]);
	if (box[0][0] > box[1][0])
		return {};

	std::vector<ViewRect> rects;
	float extent = 0;
	for (auto& v : views) {
		const Vec3 r = v.right();
		ViewRect rc{1e30f, -1e30f, 1e30f, -1e30f, 1e30f, -1e30f};
		for (int c = 0; c < 8; ++c) {
			const Vec3 p{box[c & 1][0], box[(c >> 1) & 1][1], box[(c >> 2) & 1][2]};
			const float x = dot(p, r), y = dot(p, v.up), z = dot(p, v.dir);
			rc = {std::min(rc.left, x), std::max(rc.right, x), std::min(rc.bottom, y), std::max(rc.top, y), std::min(rc.zNear, z - 1), std::max(rc.zFar, z + 1)};
		}
		extent = std::max({extent, rc.right - rc.left, rc.top - rc.bottom});
		rects.push_back(rc);
	}
	const float density = cfg.size / std::max(extent, 1.0f);

	const CrownInfo crown;
	const auto draws = s_->upload(meshes, {}, crown, true);
	const size_t passes = (lights.size() + kLightsPerPass - 1) / kLightsPerPass;
	std::vector<std::vector<LitImage>> out(views.size(), std::vector<LitImage>(lights.size()));
	for (size_t vi = 0; vi < views.size(); ++vi) {
		const View& v = views[vi];
		ViewRect rc = rects[vi];
		const UINT w = std::max(1u, static_cast<UINT>(std::ceil((rc.right - rc.left) * density))), h = std::max(1u, static_cast<UINT>(std::ceil((rc.top - rc.bottom) * density)));
		rc.right = rc.left + w / density, rc.top = rc.bottom + h / density;
		std::array<Target, kLightsPerPass> targets;
		for (auto& t : targets)
			t = s_->target(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT);
		D3D11_TEXTURE2D_DESC zd{};
		zd.Width = w;
		zd.Height = h;
		zd.MipLevels = zd.ArraySize = 1;
		zd.Format = DXGI_FORMAT_D32_FLOAT;
		zd.SampleDesc.Count = 1;
		zd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
		ComPtr<ID3D11Texture2D> zt;
		ComPtr<ID3D11DepthStencilView> dsv;
		check(g.device->CreateTexture2D(&zd, nullptr, &zt), "CreateTexture2D (depth)");
		check(g.device->CreateDepthStencilView(zt.Get(), nullptr, &dsv), "CreateDepthStencilView");

		const Vec3 r = v.right();
		const ViewCB vc{{r[0], r[1], r[2], 0}, {v.up[0], v.up[1], v.up[2], 0}, {v.dir[0], v.dir[1], v.dir[2], 0}, {rc.left, rc.right, rc.bottom, rc.top},
			{rc.zNear, rc.zFar, 0, 0}};
		ctx->UpdateSubresource(s_->viewCb.Get(), 0, nullptr, &vc, 0, 0);

		for (size_t pass = 0; pass < passes; ++pass) {
			LightCB lc{};
			const size_t first = pass * kLightsPerPass, count = std::min(kLightsPerPass, lights.size() - first);
			lc.ambient[0] = lights[first].ambient;  // one per pass: shade() callers group lights by it
			for (size_t k = 0; k < count; ++k) {
				const GameLight& l = lights[first + k];
				const Vec3 sun = l.towardSun(v);
				const float cam[4] = {dot(sun, r), dot(sun, v.up), -dot(sun, v.dir), l.sun};
				std::copy_n(cam, 4, lc.sun[k]);
			}
			ctx->UpdateSubresource(s_->gameLightCb.Get(), 0, nullptr, &lc, 0, 0);

			const float zero[4]{};
			ID3D11RenderTargetView* rtvs[kLightsPerPass];
			for (size_t k = 0; k < kLightsPerPass; ++k) {
				rtvs[k] = targets[k].rtv.Get();
				ctx->ClearRenderTargetView(rtvs[k], zero);
			}
			ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
			ctx->OMSetRenderTargets(kLightsPerPass, rtvs, dsv.Get());
			ctx->OMSetDepthStencilState(s_->depthState.Get(), 0);
			const D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
			ctx->RSSetViewports(1, &vp);
			ctx->RSSetState(s_->raster.Get());
			ctx->IASetInputLayout(s_->layout.Get());
			ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx->VSSetShader(s_->vs.Get(), nullptr, 0);
			ctx->PSSetShader(s_->gamePs.Get(), nullptr, 0);
			ID3D11Buffer* cbs[] = {s_->viewCb.Get(), s_->matCb.Get(), s_->gameMatCb.Get(), s_->gameLightCb.Get()};
			ctx->VSSetConstantBuffers(0, 2, cbs);
			ctx->PSSetConstantBuffers(0, 4, cbs);
			ctx->PSSetSamplers(0, 1, s_->sampler.GetAddressOf());
			for (auto& d : draws) {
				const auto& mt = meshes[d.mesh].material;
				const GameMatCB gm = gameMaterial(mt, cfg.as, cfg.pbrVertexOcclusion);
				ctx->UpdateSubresource(s_->matCb.Get(), 0, nullptr, &d.mat, 0, 0);
				ctx->UpdateSubresource(s_->gameMatCb.Get(), 0, nullptr, &gm, 0, 0);
				auto slot = [&](uint32_t terms, int i, const ComPtr<ID3D11ShaderResourceView>& none) {
					auto* t = gm.terms & terms ? s_->texture(mt.textures[i]) : nullptr;
					return t ? t : none.Get();
				};
				ID3D11ShaderResourceView* srvs[] = {d.diffuse ? d.diffuse : s_->white.Get(), d.normal ? d.normal : s_->flat.Get(), slot(kSoft | kRim, 2, s_->black),
					slot(kPbr, 5, s_->rough), slot(kBack | kSubsurface, 7, s_->black)};
				ctx->PSSetShaderResources(0, 5, srvs);
				const UINT stride = sizeof(Vertex), offset = 0;
				ctx->IASetVertexBuffers(0, 1, d.vb.GetAddressOf(), &stride, &offset);
				ctx->IASetIndexBuffer(d.ib.Get(), DXGI_FORMAT_R32_UINT, 0);
				ctx->DrawIndexed(d.indices, 0, 0);
			}
			ctx->OMSetRenderTargets(0, nullptr, nullptr);

			for (size_t k = 0; k < count; ++k) {
				const auto px = s_->readback<float>(targets[k], w, h, 4);
				LitImage& img = out[vi][first + k];
				img.width = w, img.height = h;
				img.rgb.resize(size_t(w) * h);
				img.surface.resize(size_t(w) * h);
				for (size_t i = 0; i < img.rgb.size(); ++i) {
					img.rgb[i] = {px[i * 4], px[i * 4 + 1], px[i * 4 + 2]};
					img.surface[i] = static_cast<uint8_t>(px[i * 4 + 3] + 0.5f);
				}
			}
		}
	}
	return out;
}

}
