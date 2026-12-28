#include "ViewBaker.h"
#include "ViewBakerState.h"
#include "ImageOps.h"

#include <DirectXPackedVector.h>

#include <algorithm>
#include <cmath>

namespace lodlite::render {

namespace {
	constexpr char kBakePixelShader[] = R"hlsl(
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
		// The crown as one round volume: its normal points out from the centre line and leans up. It
		// depends on where the leaf is and not on the view, so cards that cross are lit alike where
		// they meet. The leaf's own normal stays as detail, on the side the crown's is on.
		float level = saturate((i.wpos.z - crownLo.z) / max(crownHi.z - crownLo.z, 1.0)) * 15;
		uint below = (uint)level, above = min(below + 1, 15);
		float reach = lerp(crownReach[below / 4][below % 4], crownReach[above / 4][above % 4], level - below);
		float2 outward = (i.wpos.xy - crownCentre.xy) / reach;
		outward /= max(length(outward), 1);
		float3 crown = toCam(normalize(float3(outward, crownLift * (0.85 + 0.3 * level / 15))));
		if (dot(n, crown) < 0) n = -n;
		n = normalize(lerp(n, crown, crownNormalBlend));
	} else if (n.z < 0.20) {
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
}

Vec3 View::right() const
{
	return {dir[1] * up[2] - dir[2] * up[1], dir[2] * up[0] - dir[0] * up[2], dir[0] * up[1] - dir[1] * up[0]};
}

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

	const bool wholeModel = std::ranges::any_of(parts, [](const PartView& p) { return p.triangles.empty(); });
	const CrownInfo crown = crownBounds(meshes);
	const auto draws = s_->upload(meshes, cfg, crown, wholeModel);  // once for all views
	if (!s_->bakePs) {
		auto code = compileShader(std::string(kModelVertexShader) + kBakePixelShader, "ps", "ps_5_0");
		check(g.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &s_->bakePs), "CreatePixelShader");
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
		ctx->PSSetShader(s_->bakePs.Get(), nullptr, 0);
		ID3D11Buffer* cbs[] = {s_->viewCb.Get(), s_->matCb.Get()};
		ctx->VSSetConstantBuffers(0, 2, cbs);
		ctx->PSSetConstantBuffers(0, 2, cbs);
		ctx->PSSetSamplers(0, 1, s_->sampler.GetAddressOf());

		const Vec3 r = v.right();
		ViewCB vc{{r[0], r[1], r[2], 0}, {v.up[0], v.up[1], v.up[2], 0}, {v.dir[0], v.dir[1], v.dir[2], 0},
			{rc.left, rc.right, rc.bottom, rc.top}, {rc.zNear, rc.zFar, 0, 0},
			{crown.lo[0], crown.lo[1], crown.lo[2], 0}, {crown.hi[0], crown.hi[1], crown.hi[2], 0},
			{crown.centre[0], crown.centre[1], crown.centre[2], 0}, {crown.radius[0], crown.radius[1], crown.radius[2], 0}};
		std::ranges::copy(crown.reach, vc.crownReach);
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
				partIb = s_->indexBuffer(tris.data(), tris.size());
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

void ViewBaker::clearTextures()
{
	std::lock_guard lock(s_->g.contextMutex);
	s_->textures.clear();
	s_->g.context->ClearState();
	s_->g.context->Flush();
}

}
