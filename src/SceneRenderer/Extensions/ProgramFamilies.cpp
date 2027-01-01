#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Refuse.h"

namespace SceneRenderer::Extensions
{
	namespace
	{
		struct ResolvedFamilies
		{
			ProgramFamilySet families;
			ProgramFamilyRulesTable rules;
			std::array<std::size_t, kMaterialKinds> kindRules{};  // per material kind, its rules' index
		};

		ResolvedFamilies MakeInitial()
		{
			ResolvedFamilies initial;
			initial.kindRules.fill(kProgramFamilies);
			return initial;
		}

		// Written only during InstallFeatures. At namespace scope, so per-object reads skip a function static's guard.
		ResolvedFamilies familyTable = MakeInitial();

		ResolvedFamilies& FamilyTable() { return familyTable; }
	}

	void ResolveProgramFamilies(const ProgramFamilySet& a_registered)
	{
		auto& table = FamilyTable();
		const auto& ports = MaterialPorts();
		table.families = a_registered;
		table.rules[kProgramFamilies].projectedPassBit = ports[0].rules.projectedPassBit;
		for (std::size_t f = 0; f < kProgramFamilies; ++f) {
			const auto& registered = a_registered[f];
			if (registered.family == Api::ProgramFamily::Count)
				Refuse("no feature registered program family {}", f);
			std::uint8_t kind = 0;
			for (std::uint8_t k = 1; k < kMaterialKinds; ++k)
				if (ports[k].shaderType == registered.shaderType)
					kind = k;
			if (!kind)
				Refuse("program family {} takes shader type {}, which no material port has", registered.name, registered.shaderType);
			const auto& slot = kProgramFamilySlots[f];
			auto& rules = table.rules[f];
			rules.keyBit = slot.keyBit;
			rules.spareShift = slot.spareShift;
			rules.kind = kind;
			rules.deferredRanges = registered.build == Api::ProgramBuild::DeferredRanges;
			rules.depthSegment = registered.build != Api::ProgramBuild::ForwardOrDecal && !rules.deferredRanges;
			rules.rootViewsForwardOnly = registered.rootViewsForwardOnly;
			rules.projectedPassBit = ports[kind].rules.projectedPassBit;
			rules.projectedNoiseSlot = ports[kind].rules.projectedNoiseSlot;
			rules.records = registered.records;
			table.kindRules[kind] = f;
		}
	}

	const ProgramFamilySet& ProgramFamilies() { return FamilyTable().families; }

	Api::ProgramFamily FamilyOfShader(std::uint8_t a_shaderType)
	{
		const auto& families = FamilyTable().families;
		for (std::size_t f = 0; f < kProgramFamilies; ++f)
			if (families[f].shaderType == a_shaderType)
				return static_cast<Api::ProgramFamily>(f);
		return Api::ProgramFamily::Count;
	}

	const ProgramFamilyRulesTable& FamilyRulesTable() { return FamilyTable().rules; }

	const ProgramFamilyRules& FamilyRulesOfKind(std::uint8_t a_kind)
	{
		const auto& table = FamilyTable();
		return table.rules[a_kind < kMaterialKinds ? table.kindRules[a_kind] : kProgramFamilies];
	}
}
