#pragma once

// Core's side of material ports. Kind 0 is Core's Lighting, and each feature's port names its own. Per-object paths read the table as
// data and never call a port per object per frame.

#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

struct ID3D11ShaderResourceView;

namespace RE
{
	class BSShaderProperty;
}

namespace SceneRenderer
{
	struct LightingDescriptors;
	struct MaterialRecord;
	struct BindlessShading;
	struct LightingShadingInputs;
	struct EmissiveUnits;
	enum class Ineligible : std::uint8_t;
	namespace SceneCapture
	{
		struct PropertyRecord;
		struct LeafView;
	}
	namespace MaterialPort
	{
		struct MaterialSnapshot;
		struct MaterialFrame;
	}

	// Where each variable of a stage lives in a ConstantBlock, in floats. Matrices take 12, unread variables share scratch, the rest 4.
	struct StageLayout
	{
		std::uint32_t count;
		std::array<std::uint8_t, 64> offset;
		std::array<std::uint8_t, 64> size;
	};
	inline constexpr std::uint8_t kMaterialKindLighting = 0;

	// 4 floats per variable except a_sized, with a_scratch in the shared region.
	StageLayout MakeStageLayout(std::uint32_t a_count, std::span<const std::pair<std::uint32_t, std::uint32_t>> a_sized, std::span<const std::uint32_t> a_scratch);
}

namespace SceneRenderer::Api
{
	// material is the property's, held for the call, or null when there is none to read. Never read property.material, which another
	// thread may swap and free.
	// values is the record's projected UV block, which only Lighting records use otherwise. A port may keep its own floats there.
	class MaterialPortCapture
	{
	public:
		const RE::BSShaderProperty& property;
		const RE::BSShaderMaterial* material;
		const void*& emissive;
		std::uint32_t& feature;
		std::array<float, 8>& values;
		RE::BSFixedString& sourcePath;
	};

	// A derive writes out and reason, where None means drawn.
	class MaterialPortDerivation
	{
	public:
		const SceneCapture::PropertyRecord& property;
		const SceneCapture::LeafView& leaf;
		LightingDescriptors* out;
		Ineligible reason;
	};

	class MaterialPortEvaluation : public MaterialRecordWriter
	{
	public:
		MaterialPortEvaluation(const MaterialPort::MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const MaterialPort::MaterialFrame& a_frame, MaterialRecord& a_out) :
			MaterialRecordWriter(a_snapshot, &a_out), passDescriptor(a_passDescriptor), frame(a_frame) {}

		std::uint32_t passDescriptor;
		const MaterialPort::MaterialFrame& frame;

		std::uint8_t Port() const;
		bool FrameSampled() const;
		std::uint32_t TextureTransformBuffer() const;
		void ResetRecord(std::uint8_t a_kind);
		// The sampler of a register the draw reads a frame texture through, as the engine's SetupGeometry sets it.
		void SetSamplerModes(std::uint32_t a_slot, std::uint32_t a_addressMode, std::uint32_t a_filterMode);
	};

	class MaterialPortShading
	{
	public:
		const RE::BSShaderProperty& property;
		std::uint32_t pass;
		bool member;
		BindlessShading& out;
		const EmissiveUnits& units;                     // of the stored emissive colour
		const LightingShadingInputs* inputs = nullptr;  // ScenePublish::SceneTable::ShadingOf. Null for a live read.
	};
}

namespace SceneRenderer::Extensions
{
	// Lighting plus one per port. Grow it before registering more.
	inline constexpr std::uint8_t kMaterialKinds = 4;
	inline constexpr std::uint32_t kMaxStageVariables = 64;

	struct MaterialStageEntry
	{
		StageLayout layout{};
		std::uint64_t groups[3]{};
		std::uint32_t first[3]{};
		std::span<const std::string_view> names;
		std::span<const std::uint8_t> places;
	};
	struct MaterialSpace
	{
		MaterialStageEntry vs, ps;
		// The floats the frame owns, which record comparisons leave out: the texture transform's and the declared frame variables'.
		std::vector<std::uint32_t> frameVSFloats, framePSFloats;
	};
	// [first, end) in a material's bytes.
	using MaterialSpan = std::pair<std::uint16_t, std::uint16_t>;

	struct MaterialPortEntry
	{
		std::string_view name;
		std::uint8_t shaderType = 0xFF;
		const void* rtti = nullptr;
		const void* vtable = nullptr;
		std::uint32_t materialBytes = 0;
		std::span<const std::uint16_t> textureFields;
		MaterialSpace space;
		Api::MaterialPortRules rules;
		std::span<const Api::MaterialFrameVariable> frameVariables;
		// Material bytes the frame owns, sorted and disjoint: the texture transforms at +0xc..+0x2c and the declared frame variables' spans.
		std::vector<MaterialSpan> frameSpans;
		decltype(Api::MaterialPortContribution::capture) capture = nullptr;
		decltype(Api::MaterialPortContribution::derive) derive = nullptr;
		decltype(Api::MaterialPortContribution::evaluate) evaluate = nullptr;
		decltype(Api::MaterialPortContribution::shading) shading = nullptr;
		decltype(Api::MaterialPortContribution::emissiveOf) emissiveOf = nullptr;
		decltype(Api::MaterialPortContribution::colourOf) colourOf = nullptr;
	};
	using MaterialPortEntries = std::array<MaterialPortEntry, kMaterialKinds>;

	// Kind 0: its constant space and rules, with no callbacks.
	const Api::MaterialPortContribution& CoreLightingPort();
	void ResolveMaterialPorts(std::span<const Api::MaterialPortContribution> a_byKind);
	const MaterialPortEntries& MaterialPorts();

	// The port whose property has exactly a_rtti, or 0.
	inline std::uint8_t PortOfRtti(const void* a_rtti)
	{
		const auto& ports = MaterialPorts();
		for (std::uint8_t kind = 1; kind < kMaterialKinds; ++kind)
			if (a_rtti && ports[kind].rtti == a_rtti)
				return kind;
		return 0;
	}
	// The port whose material has a_vtable, or 0.
	inline std::uint8_t PortOfVtable(const void* a_vtable)
	{
		const auto& ports = MaterialPorts();
		for (std::uint8_t kind = 1; kind < kMaterialKinds; ++kind)
			if (a_vtable && ports[kind].vtable == a_vtable)
				return kind;
		return 0;
	}
	// Whether port a_kind snapshots its property in place of a material.
	inline bool PortSnapshotsProperty(std::uint8_t a_kind)
	{
		return a_kind && a_kind < kMaterialKinds && MaterialPorts()[a_kind].rules.propertySnapshot;
	}
	inline bool AnyPortSnapshotsProperty()
	{
		const auto& ports = MaterialPorts();
		for (std::uint8_t kind = 1; kind < kMaterialKinds; ++kind)
			if (ports[kind].rules.propertySnapshot)
				return true;
		return false;
	}
	// Whether port a_kind classifies a particle geometry's leaf.
	inline bool PortTakesParticles(std::uint8_t a_kind)
	{
		return a_kind != 0 && a_kind < kMaterialKinds && MaterialPorts()[a_kind].rules.particleGeometry;
	}
	inline const Api::MaterialPortRules& PortRules(std::uint8_t a_kind) { return MaterialPorts()[a_kind].rules; }
	inline const MaterialSpace& MaterialSpaceOf(std::uint8_t a_kind) { return MaterialPorts()[a_kind].space; }
	inline std::span<const Api::MaterialFrameVariable> FrameVariablesOf(std::uint8_t a_kind)
	{
		return a_kind < kMaterialKinds ? MaterialPorts()[a_kind].frameVariables : std::span<const Api::MaterialFrameVariable>{};
	}
	// Whether two copies of a material's bytes [a_first, a_end) differ outside the frame-owned spans.
	bool DifferOutsideFrameSpans(std::uint8_t a_kind, const std::byte* a_left, const std::byte* a_right, std::size_t a_first, std::size_t a_end);

	// A port material's alpha as its property's record holds it: 0 when below 1, else 1. The value itself moves every frame under a
	// controller and is the shading's. a_material is the material's bytes, or null.
	inline float PortMaterialAlpha(std::uint8_t a_kind, const std::byte* a_material)
	{
		const std::uint32_t offset = PortRules(a_kind).materialAlpha;
		if (offset == ~0u || !a_material)
			return 1.0f;
		float alpha;
		std::memcpy(&alpha, a_material + offset, sizeof(alpha));
		return alpha < 1.0f ? 0.0f : 1.0f;
	}
	// a_material is the property's, held by the caller, or null when it may not be read.
	void CapturePort(std::uint8_t a_kind, const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material, const void*& a_emissive, std::uint32_t& a_feature,
		std::array<float, 8>& a_values, RE::BSFixedString& a_sourcePath);
	// Returns why the object is not drawn, or None.
	Ineligible DerivePort(std::uint8_t a_kind, const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf, LightingDescriptors& a_out);
	// Returns false if not covered.
	bool EvaluatePort(std::uint8_t a_kind, const MaterialPort::MaterialSnapshot& a_snapshot, std::uint32_t a_passDescriptor, const MaterialPort::MaterialFrame& a_frame,
		MaterialRecord& a_out);
	void SamplePortShading(std::uint8_t a_kind, const RE::BSShaderProperty& a_property, std::uint32_t a_pass, bool a_member, BindlessShading& a_out,
		const EmissiveUnits& a_units, const LightingShadingInputs* a_inputs = nullptr);
}
