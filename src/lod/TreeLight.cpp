#include "TreeLight.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <numbers>

namespace lodlite::lod {

namespace {
	constexpr float kSun = 1.0f, kAmbient = 0.35f;  // about a clear day's share of sky light
	constexpr float kPi = std::numbers::pi_v<float>;
	constexpr float kGamma = 1.6f;          // the shaders' step from lit colour to radiance
	constexpr double kOvercastWeight = 3, kFrontWeight = 3;  // against 1 for the sun beside or behind, where a mismatch shows least
	constexpr double kMinGain = 0.4, kMaxGain = 3;
	constexpr int kScreen = 128;            // pixels along the tree when its cards are looked at

	// What object LOD makes of a set of cards: as TreeLight::Surface::light, for the leaf cards and the
	// wood cards. Only what is seen counts, each view through a depth buffer.
	struct CardLight {
		std::vector<Rgb> leaf, wood;
	};
	CardLight cardLight(const TreeImpostor& tree, size_t first, size_t last)
	{
		const auto& lights = treeLights();
		CardLight out{std::vector<Rgb>(lights.size()), std::vector<Rgb>(lights.size())};
		auto dot = [](const render::Vec3& a, const render::Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };

		render::Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
		float density = 0;
		for (size_t i = first; i < last; ++i) {
			const auto& card = tree.cards[i].image;
			const auto& r = card.rect;
			if (!card.color.width || !card.color.height || r.top <= r.bottom || r.right <= r.left)
				continue;
			const auto right = card.view.right();
			const auto& [dir, up] = card.view;
			const float offset = tree.cards[i].offset;
			for (float px : {r.left, r.right})
				for (float py : {r.bottom, r.top})
					for (int c = 0; c < 3; ++c) {
						const float v = right[c] * px + up[c] * py + dir[c] * offset;
						lo[c] = std::min(lo[c], v), hi[c] = std::max(hi[c], v);
					}
			density = std::max(density, card.color.height / (r.top - r.bottom));
		}
		if (lo[0] > hi[0])
			return out;
		const render::Vec3 mid{(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f};
		const float extent = std::max(std::hypot(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]), 1.0f);
		const float scale = kScreen / extent;
		constexpr int half = kScreen / 2 + 2, side = 2 * half;
		const uint32_t step = static_cast<uint32_t>(std::clamp(density / scale / 1.3f, 1.0f, 1024.0f));

		struct Seen {
			float depth = 1e30f;
			uint32_t card = 0, x = 0, y = 0;
		};
		std::array<double, 2> pixels{};
		std::vector<Seen> screen;
		for (auto& v : treeLightViews()) {
			const auto across = v.right();
			screen.assign(size_t(side) * side, {});
			for (size_t i = first; i < last; ++i) {
				const auto& image = tree.cards[i].image;
				if (!image.color.width || !image.color.height || image.rect.top <= image.rect.bottom)
					continue;
				const float offset = tree.cards[i].offset;
				const auto right = image.view.right();
				const auto& [dir, up] = image.view;
				const float unit = (image.rect.top - image.rect.bottom) / image.color.height;
				for (uint32_t y = 0; y < image.color.height; y += step)
					for (uint32_t x = 0; x < image.color.width; x += step) {
						if (image.color.at(x, y)[3] < 128)
							continue;
						const float px = image.rect.left + (x + 0.5f) * unit, py = image.rect.top - (y + 0.5f) * unit;
						const render::Vec3 p{right[0] * px + up[0] * py + dir[0] * offset - mid[0],
							right[1] * px + up[1] * py + dir[1] * offset - mid[1],
							right[2] * px + up[2] * py + dir[2] * offset - mid[2]};
						const int sx = half + static_cast<int>(std::floor(dot(p, across) * scale)), sy = half + static_cast<int>(std::floor(dot(p, v.up) * scale));
						if (sx < 0 || sy < 0 || sx >= side || sy >= side)
							continue;
						if (auto& s = screen[size_t(sy) * side + sx]; dot(p, v.dir) < s.depth)
							s = {dot(p, v.dir), static_cast<uint32_t>(i), x, y};
					}
			}
			for (auto& s : screen) {
				if (s.depth == 1e30f)
					continue;
				const TreeCard& card = tree.cards[s.card];
				const auto right = card.image.view.right();
				const auto& [dir, up] = card.image.view;
				const uint8_t* c = card.image.color.at(s.x, s.y);
				const uint8_t* m = card.image.normal.at(s.x, s.y);
				const float unit = (card.image.rect.top - card.image.rect.bottom) / card.image.color.height;
				const float vertex = kCardBrightness * cardShade((card.image.rect.top - (s.y + 0.5f) * unit) * up[2] + card.offset * dir[2], tree);
				// The tangent frame the game gets: the card's axes, squared up to the vertex normal.
				const render::Vec3 facing = card.vertexNormal(dot(v.dir, dir) < 0);
				const float along = dot(up, facing), unitUp = 1 / std::sqrt(std::max(1 - along * along, 1e-6f));
				const float nx = m[0] / 127.5f - 1, ny = (m[1] / 127.5f - 1) * unitUp, nz = m[2] / 127.5f - 1 - ny * along;
				const render::Vec3 n{right[0] * nx + up[0] * ny + facing[0] * nz, right[1] * nx + up[1] * ny + facing[1] * nz, right[2] * nx + up[2] * ny + facing[2] * nz};
				auto& sum = card.wood ? out.wood : out.leaf;
				for (size_t l = 0; l < lights.size(); ++l) {
					const double lit = std::max(0.0f, dot(n, lights[l].towardSun(v))) * lights[l].sun + lights[l].ambient;
					for (int k = 0; k < 3; ++k)
						sum[l][k] += c[k] / 255.0 * vertex * lit;
				}
				++pixels[card.wood];
			}
		}
		for (auto [sum, count] : {std::pair{&out.leaf, pixels[0]}, {&out.wood, pixels[1]}})
			if (count > 0)
				for (auto& l : *sum)
					for (double& c : l)
						c /= count;
		return out;
	}
}

const std::vector<render::GameLight>& treeLights()
{
	static const std::vector<render::GameLight> lights = [] {
		std::vector<render::GameLight> l{{0, 0, 0, kAmbient}};
		for (float elevation : {20.0f, 50.0f})
			for (int k = 0; k < 4; ++k)
				l.push_back({k * kPi / 2, elevation * kPi / 180, kSun, kAmbient});
		return l;
	}();
	return lights;
}

const std::vector<render::View>& treeLightViews()
{
	static const std::vector<render::View> views = [] {
		std::vector<render::View> v;
		for (int k = 0; k < 4; ++k) {
			const float a = (k + 0.3f) * kPi / 2;
			v.push_back({{std::sin(a), std::cos(a), 0}, {0, 0, 1}});
		}
		return v;
	}();
	return views;
}

float leafLean(const TreeLight& model, float crownLift)
{
	const auto& s = model.leaf.pixels > 0 ? model.leaf : model.all;
	const double overcast = luminance(s.light[0]);
	double front = 0, back = 0;
	for (size_t l = 1; l < s.light.size(); ++l)
		if (const float b = treeLights()[l].bearing; b == 0 || b == kPi)
			(b == 0 ? front : back) += std::max(0.0, luminance(s.light[l]) - overcast);
	const double through = front > 0 ? std::clamp(back / front, 0.0, 1.0) : 0.0;

	// An upright normal takes the same light from all sides; tipped toward the viewer, more with the
	// sun behind them and less with it behind the tree.
	auto backToFront = [](float tip) {
		double f = 0, b = 0;
		for (auto& l : treeLights())
			if (l.sun > 0 && l.bearing == 0)
				f += std::max(0.0f, std::sin(l.elevation + tip)), b += std::max(0.0f, std::sin(l.elevation - tip));
		return b / f;
	};
	constexpr float kMostTip = 0.8f;
	float tip = 0;
	while (tip < kMostTip && backToFront(tip) > through)
		tip += 0.01f;
	// The leaves seen are on the near half of the crown, whose normals point at the viewer a little already.
	constexpr float kToward = 0.3f;
	return std::max(0.0f, tip - std::atan2(kToward, std::max(crownLift, 1e-4f)));
}

void matchLight(TreeImpostor& tree, size_t first, size_t last, const TreeLight& model)
{
	const CardLight cards = cardLight(tree, first, last);
	for (bool wood : {false, true}) {
		const auto& now = wood ? cards.wood : cards.leaf;
		// A trunk drawn in a leaf shape (or the reverse) has nothing of its own to be measured against.
		const auto* target = wood ? &model.wood : &model.leaf;
		if (target->pixels <= 0)
			target = &model.all;
		if (target->pixels <= 0 || luminance(now[0]) <= 0)
			continue;
		// The factor on the cards' colours that brings some lights right on average.
		auto fit = [&](auto&& value, auto&& counts) {
			double sum = 0, weights = 0;
			for (size_t l = 0; l < now.size(); ++l)
				if (counts(l)) {
					const double w = l == 0 ? kOvercastWeight : treeLights()[l].bearing == 0 ? kFrontWeight : 1;
					sum += w * std::log(std::max(value(target->light[l]), 1e-6) / std::max(value(now[l]), 1e-6));
					weights += w;
				}
			return std::exp(sum / weights);
		};
		// Brightness from all lights; tint without the sun beside or behind the tree, whose white
		// highlights would wash the leaves out in every other light.
		auto facing = [](size_t l) { return l == 0 || treeLights()[l].bearing == 0; };
		const double bright = fit(luminance, [](size_t) { return true; }) / fit(luminance, facing);
		Rgb gain;
		for (int c = 0; c < 3; ++c)
			gain[c] = std::clamp(bright * fit([c](const Rgb& v) { return v[c]; }, facing), kMinGain, kMaxGain);
		for (size_t i = first; i < last; ++i) {
			if (tree.cards[i].wood != wood)
				continue;
			auto& rgba = tree.cards[i].image.color.rgba;
			for (size_t p = 0; p < rgba.size(); ++p)
				if (p % 4 != 3)
					rgba[p] = static_cast<uint8_t>(std::min(rgba[p] * gain[p % 4] + 0.5, 255.0));
		}
	}
}

float pbrVertexOcclusion(const vfs::AssetSource& assets)
{
	constexpr float kDefault = 1;
	const auto bytes = assets.read("skse\\plugins\\communityshaders\\settingsuser.json");
	if (!bytes)
		return kDefault;
	const auto j = nlohmann::json::parse(bytes->begin(), bytes->end(), nullptr, false);
	if (!j.is_object() || !j.contains("True PBR") || !j["True PBR"].is_object())
		return kDefault;
	const auto& v = j["True PBR"].value("VertexAOStrength", nlohmann::json());
	return v.is_number() ? std::clamp(v.get<float>(), 0.0f, 1.0f) : kDefault;
}

double luminance(const Rgb& c) { return 0.2125 * c[0] + 0.7154 * c[1] + 0.0721 * c[2]; }

TreeLight measureLight(render::ViewBaker& baker, const std::vector<nif::Mesh>& meshes, const render::ShadeSettings& settings)
{
	const size_t lights = treeLights().size();
	TreeLight out;
	for (auto* s : {&out.leaf, &out.wood, &out.all})
		s->light.assign(lights, {});
	auto add = [](TreeLight::Surface& s, size_t light, const std::array<float, 3>& rgb) {
		for (int c = 0; c < 3; ++c)
			s.light[light][c] += std::pow(std::max(rgb[c], 0.0f), 1 / kGamma);
		s.pixels += light == 0;
	};
	for (auto& view : baker.shade(meshes, treeLightViews(), treeLights(), settings))
		for (size_t l = 0; l < lights; ++l)
			for (size_t i = 0; i < view[l].rgb.size(); ++i)
				if (const auto surface = view[l].surface[i]; surface != render::LitImage::None) {
					add(surface == render::LitImage::Leaf ? out.leaf : out.wood, l, view[l].rgb[i]);
					add(out.all, l, view[l].rgb[i]);
				}
	for (auto* s : {&out.leaf, &out.wood, &out.all})
		if (s->pixels > 0)
			for (auto& l : s->light)
				for (double& c : l)
					c /= s->pixels;
	return out;
}

}
