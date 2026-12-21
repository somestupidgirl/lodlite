#include "lod/DirectionalMaterial.h"

#include <cmath>

namespace lodlite::lod
{
	// TESObjectSTAT::Clone3D (sub_1402726A0 in skyrim euphoria's SkyrimSE.exe IDA database), single-pass branch:
	//   params = (falloffScale, falloffBias, 1 / noiseUVScale, cos(DNAM max angle in degrees))
	//   color  = (singlePassColor, 1)
	//   snow   = material flags != 0
	// then the projected UV setter (sub_1414AAD30) on the clone. A multipass material instead loads
	// "<model>.Ds/.Dm" or builds extra shapes from the placed rotation (sub_1414C7960), behind an INI
	// switch; no ring base uses one today but TundraMossMaterialObject (one base, 2026-11-19).
	DirectionalMaterial ApplyDirectionalMaterial(RE::NiAVObject& a_copy, const RE::TESBoundObject* a_base)
	{
		const auto* stat = a_base ? a_base->As<RE::TESObjectSTAT>() : nullptr;
		if (!stat)
			return DirectionalMaterial::kNone;

		// TESObjectREFR::Load3D (1.6.1170 sub_1402E3970): snow statics (DNAM kConsideredSnow) get
		// shader flag bit 30 (kSoftEffect / BaseObjectIsSnow) on every geometry's shader property.
		if (stat->IsSnowObject()) {
			RE::BSVisit::TraverseScenegraphGeometries(&a_copy, [](RE::BSGeometry* a_geometry) {
				if (auto* shader = a_geometry->GetGeometryRuntimeData().shaderProperty.get())
					shader->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kSoftEffect, true);
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}

		const auto* material = stat->data.materialObj;
		if (!material)
			return DirectionalMaterial::kNone;
		const auto& d = material->directionalData;
		if (!d.singlePass)
			return DirectionalMaterial::kMultipass;

		// The engine divides as is; a zero scale would give inf, so 1 like XPMF.
		const float noise = d.noiseUVScale > 0.0f ? d.noiseUVScale : 1.0f;
		const RE::NiColorA params{ d.falloffScale, d.falloffBias, 1.0f / noise,
			std::cos(stat->data.materialThresholdAngle * 0.017453292f) };
		const bool snow = d.flags.underlying() != 0;
		if (!a_copy.SetProjectedUVData(params, d.singlePassColor, snow))
			return DirectionalMaterial::kNoShape;

		// CommonLib's setter leaves the color's alpha at 0; the engine passes 1.
		RE::BSVisit::TraverseScenegraphGeometries(&a_copy, [](RE::BSGeometry* a_geometry) {
			auto* shader = netimmerse_cast<RE::BSLightingShaderProperty*>(a_geometry->GetGeometryRuntimeData().shaderProperty.get());
			if (shader && shader->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kProjectedUV))
				shader->projectedUVColor.alpha = 1.0f;
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		return DirectionalMaterial::kApplied;
	}
}
