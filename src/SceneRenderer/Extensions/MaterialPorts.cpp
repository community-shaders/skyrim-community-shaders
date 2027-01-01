#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Refuse.h"
#include "SceneRenderer/Shading/MaterialPort.h"

#include <algorithm>
#include <cstring>

namespace SceneRenderer
{
	StageLayout MakeStageLayout(std::uint32_t a_count, std::span<const std::pair<std::uint32_t, std::uint32_t>> a_sized, std::span<const std::uint32_t> a_scratch)
	{
		StageLayout layout{};
		layout.count = a_count;
		layout.size.fill(4);
		for (auto [variable, size] : a_sized)
			layout.size[variable] = static_cast<std::uint8_t>(size);
		// Variables nothing reads, like the per-geometry point lights under Light Limit Fix, share one region at the end.
		constexpr std::uint32_t kScratchRegion = 228;
		std::uint32_t next = 0;
		for (std::uint32_t i = 0; i < a_count; ++i) {
			if (std::find(a_scratch.begin(), a_scratch.end(), i) != a_scratch.end()) {
				layout.offset[i] = static_cast<std::uint8_t>(kScratchRegion);
				continue;
			}
			layout.offset[i] = static_cast<std::uint8_t>(next);
			next += layout.size[i];
		}
		if (next > kScratchRegion)
			Extensions::Refuse("a material stage's {} variables take {} floats, past the {} before the scratch region", a_count, next, kScratchRegion);
		return layout;
	}
}

namespace SceneRenderer::Extensions
{
	namespace
	{
		// BSShaderMaterial's texCoordOffset and texCoordScale, which every kind has.
		constexpr std::uint16_t kTransformsFirst = 0xc, kTransformsEnd = 0x2c;

		// Written only during InstallFeatures.
		MaterialPortEntries& PortTable()
		{
			static MaterialPortEntries table;
			return table;
		}

		MaterialStageEntry StageOf(const Api::MaterialStageSpace& a_space)
		{
			MaterialStageEntry stage;
			stage.layout = MakeStageLayout(a_space.variables, a_space.sized, a_space.scratch);
			std::copy(std::begin(a_space.groups), std::end(a_space.groups), std::begin(stage.groups));
			std::copy(std::begin(a_space.first), std::end(a_space.first), std::begin(stage.first));
			stage.names = a_space.names;
			stage.places = a_space.places;
			return stage;
		}
	}

	void ResolveMaterialPorts(std::span<const Api::MaterialPortContribution> a_byKind)
	{
		auto& table = PortTable();
		for (std::size_t kind = 0; kind < a_byKind.size() && kind < table.size(); ++kind) {
			const auto& port = a_byKind[kind];
			auto& entry = table[kind];
			entry.name = port.name;
			entry.shaderType = port.shaderType;
			const void* rtti = port.propertyRtti ? port.propertyRtti() : nullptr;
			const void* vtable = port.materialVtable ? port.materialVtable() : nullptr;
			if (const auto taken = std::max(PortOfRtti(rtti), PortOfVtable(vtable)))
				Refuse("material port {} has the property or material class of {}", port.name, table[taken].name);
			entry.rtti = rtti;
			entry.vtable = vtable;
			entry.materialBytes = port.materialBytes;
			entry.textureFields = port.textureFields;
			entry.space.vs = StageOf(port.vs);
			entry.space.ps = StageOf(port.ps);
			// The texture transform's floats, at most 4.
			const auto& vs = entry.space.vs.layout;
			if (const std::uint32_t variable = port.rules.frameVSVariable; variable < vs.count)
				for (std::uint32_t c = 0; c < vs.size[variable] && c < 4; ++c)
					entry.space.frameVSFloats.push_back(vs.offset[variable] + c);
			// The bytes the frame owns: the texture transforms and the declared spans, merged.
			entry.frameVariables = port.frameVariables;
			entry.frameSpans = { { kTransformsFirst, kTransformsEnd } };
			for (const auto& variable : port.frameVariables) {
				const auto& layout = variable.pixel ? entry.space.ps.layout : vs;
				auto& floats = variable.pixel ? entry.space.framePSFloats : entry.space.frameVSFloats;
				for (std::uint32_t c = 0; variable.variable < layout.count && c < layout.size[variable.variable] && c < 4; ++c)
					floats.push_back(layout.offset[variable.variable] + c);
				entry.frameSpans.push_back({ variable.first, variable.end });
			}
			std::sort(entry.frameSpans.begin(), entry.frameSpans.end());
			std::vector<MaterialSpan> merged;
			for (const auto& span : entry.frameSpans)
				if (!merged.empty() && span.first <= merged.back().second)
					merged.back().second = std::max(merged.back().second, span.second);
				else
					merged.push_back(span);
			entry.frameSpans = std::move(merged);
			entry.rules = port.rules;
			entry.capture = port.capture;
			entry.derive = port.derive;
			entry.evaluate = port.evaluate;
			entry.shading = port.shading;
			entry.emissiveOf = port.emissiveOf;
			entry.colourOf = port.colourOf;
		}
	}

	const MaterialPortEntries& MaterialPorts() { return PortTable(); }

	bool DifferOutsideFrameSpans(std::uint8_t a_kind, const std::byte* a_left, const std::byte* a_right, std::size_t a_first, std::size_t a_end)
	{
		const auto differ = [&](std::size_t a_begin, std::size_t a_stop) {
			return a_begin < a_stop && std::memcmp(a_left + (a_begin - a_first), a_right + (a_begin - a_first), a_stop - a_begin) != 0;
		};
		std::size_t at = a_first;
		if (a_kind < kMaterialKinds)
			for (const auto& [first, end] : PortTable()[a_kind].frameSpans) {
				if (first >= a_end)
					break;
				if (differ(at, first))
					return true;
				at = std::max<std::size_t>(at, end);
			}
		return differ(at, a_end);
	}

	void CapturePort(std::uint8_t a_kind, const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material, const void*& a_emissive, std::uint32_t& a_feature,
		std::array<float, 8>& a_values, RE::BSFixedString& a_sourcePath)
	{
		PortTable()[a_kind].capture({ a_property, a_material, a_emissive, a_feature, a_values, a_sourcePath });
	}

	Ineligible DerivePort(std::uint8_t a_kind, const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf, LightingDescriptors& a_out)
	{
		Api::MaterialPortDerivation derivation{ a_property, a_leaf, &a_out, Ineligible{} };
		PortTable()[a_kind].derive(derivation);
		return derivation.reason;
	}

	bool EvaluatePort(std::uint8_t a_kind, const MaterialPort::MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const MaterialPort::MaterialFrame& a_frame,
		MaterialRecord& a_out)
	{
		Api::MaterialPortEvaluation evaluation{ a_snapshot, a_passDescriptor, a_frame, a_out };
		return PortTable()[a_kind].evaluate(evaluation);
	}

	void SamplePortShading(std::uint8_t a_kind, const RE::BSShaderProperty& a_property, std::uint32_t a_pass, bool a_member, BindlessShading& a_out,
		const EmissiveUnits& a_units, const LightingShadingInputs* a_inputs)
	{
		Api::MaterialPortShading shading{ a_property, a_pass, a_member, a_out, a_units, a_inputs };
		PortTable()[a_kind].shading(shading);
	}
}

namespace SceneRenderer::Api
{
	std::uint8_t MaterialPortEvaluation::Port() const { return snapshot.port; }
	bool MaterialPortEvaluation::FrameSampled() const { return frame.vanilla.sampled; }
	std::uint32_t MaterialPortEvaluation::TextureTransformBuffer() const { return frame.vanilla.textureTransformBuffer; }

	void MaterialPortEvaluation::ResetRecord(std::uint8_t a_kind)
	{
		MaterialRecordWriter::ResetRecord();
		record->kind = a_kind;
	}

	void MaterialPortEvaluation::SetSamplerModes(std::uint32_t a_slot, std::uint32_t a_addressMode, std::uint32_t a_filterMode)
	{
		record->addressModes[a_slot] = a_addressMode;
		record->filterModes[a_slot] = a_filterMode;
	}
}
