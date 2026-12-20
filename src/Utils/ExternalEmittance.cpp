#include "ExternalEmittance.h"

#include "Globals.h"
#include "State.h"
#include "Util.h"

namespace ExternalEmittance
{
	using ShaderPropertyFlag = RE::BSShaderProperty::EShaderPropertyFlag;
	static constexpr auto ExternalEmittanceFlag = ShaderPropertyFlag::kExternalEmittance;
	static constexpr auto SuppressionDescriptor = static_cast<std::uint32_t>(State::ExtraShaderDescriptors::SuppressExternalEmittance);
	// Placement can clear Own Emit when it binds an external color, so the authored flag is kept as extra data.
	static const RE::BSFixedString AuthoredOwnEmitTag{ "CommunityShadersExternalOwnEmit" };

	void RecordOwnEmit(const RE::BSShaderProperty& a_property, RE::BSGeometry* a_geometry)
	{
		if (!a_property.flags.all(ExternalEmittanceFlag, ShaderPropertyFlag::kOwnEmit) ||
			!a_geometry || !a_geometry->AsTriShape() || a_geometry->HasExtraData(AuthoredOwnEmitTag))
			return;

		RE::NiPointer tag{ RE::NiBooleanExtraData::Create(AuthoredOwnEmitTag, true) };
		if (tag)
			a_geometry->AddExtraData(tag.get());
	}

	bool UsesOwnEmit(const RE::BSRenderPass& a_pass)
	{
		const auto* property = a_pass.shaderProperty;
		return property && property->flags.any(ExternalEmittanceFlag) && a_pass.geometry && a_pass.geometry->AsTriShape() &&
		       (property->flags.any(ShaderPropertyFlag::kOwnEmit) || a_pass.geometry->HasExtraData(AuthoredOwnEmitTag));
	}

	static RE::TESObjectREFR* GetReference(const RE::BSGeometry* a_geometry)
	{
		return a_geometry ? a_geometry->GetUserData() : nullptr;
	}

	static const RE::ExtraEmittanceSource* GetEmittanceSource(const RE::TESObjectREFR* a_ref)
	{
		return a_ref ? a_ref->extraList.GetByType<RE::ExtraEmittanceSource>() : nullptr;
	}

	static bool HasEmittanceSource(const RE::BSGeometry* a_geometry)
	{
		const auto* source = GetEmittanceSource(GetReference(a_geometry));
		return source && source->source;
	}

	static bool HasExternalEmittance(const RE::BSShaderProperty* a_shaderProperty)
	{
		return a_shaderProperty && a_shaderProperty->flags.any(ExternalEmittanceFlag);
	}

	bool ShouldSuppress(bool a_interior, const RE::BSShaderProperty* a_shaderProperty, const RE::BSGeometry* a_geometry)
	{
		return a_interior && HasExternalEmittance(a_shaderProperty) && !HasEmittanceSource(a_geometry);
	}

	bool ShouldSuppress(const RE::BSShaderProperty* a_shaderProperty, const RE::BSGeometry* a_geometry)
	{
		return ShouldSuppress(Util::IsInterior(), a_shaderProperty, a_geometry);
	}

	bool ShouldSuppress(const RE::BSRenderPass* a_pass)
	{
		return a_pass && ShouldSuppress(a_pass->shaderProperty, a_pass->geometry);
	}

	void UpdatePermutation(const RE::BSRenderPass* a_pass)
	{
		assert(globals::state);
		if (!globals::state) {
			return;
		}

		auto& descriptor = globals::state->permutationData.ExtraShaderDescriptor;
		descriptor &= ~SuppressionDescriptor;
		if (ShouldSuppress(a_pass)) {
			descriptor |= SuppressionDescriptor;
		}
	}
}
