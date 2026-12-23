// The step groups' shared machinery (Steps.h).

#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/StepSource.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "State.h"
#include "Utils/Logging.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		/** @brief The format of an engine depth-stencil target's view, or Unknown before the engine made it. */
		rhi::Format DepthViewFormatOf(std::uint32_t a_index)
		{
			auto* view = REX::W32::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[a_index].views[0]);
			if (!view)
				return rhi::Format::Unknown;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			view->GetDesc(&desc);
			return rhi::helpers::ToRHI(desc.Format);
		}
	}

	std::int32_t EffectIndexOf(Effects::ImageSpaceEffectEnum a_effect)
	{
		for (std::size_t i = 0; i < kEffects.size(); ++i)
			if (kEffects[i].id == a_effect)
				return static_cast<std::int32_t>(i);
		return -1;
	}

	Engine::Targets::Shape RevisionShapeOf(const Frame::Inputs& a_in, std::uint32_t a_index)
	{
		const auto table = a_in.Get(Frame::Vars::EngineTargetShapes());
		if (a_index >= table.colours.size() || !table.colours[a_index].width)
			RenderGraph::Fatal("ImageSpace", fmt::format("the revision a step group is built for has no shape for {}", NameForLog(static_cast<std::int32_t>(a_index))));
		return table.colours[a_index];
	}

	std::pair<std::uint32_t, std::uint32_t> StepOutputExtent(const StepTexture& a_output, const FrameAnchors::Texture& a_import)
	{
		if (a_output.owned)
			return { a_output.owned->width, a_output.owned->height };
		if (const auto* in = ProgramInputs(); in && a_output.engine >= 0) {
			if (a_output.engine & (kHdrSceneOutput | kHdrUiOutput | kDisplayTarget)) {
				const auto display = in->Get(Frame::Vars::DisplaySize());
				return { display.width, display.height };
			}
			if (!(a_output.engine & kKindBits)) {
				const auto shape = RevisionShapeOf(*in, IndexOfName(a_output.engine));
				return { shape.width, shape.height };
			}
		}
		return { a_import.Width(), a_import.Height() };
	}

	namespace
	{
		/** @brief a_texture's adopted size at the mip a_name views. */
		Extent ExtentAt(const FrameAnchors::Texture& a_texture, std::int32_t a_name)
		{
			if (!a_texture)
				return { 1.0f, 1.0f };
			const auto mip = MipOfName(a_name);
			const auto shift = mip == AnchorPasses::kAllMips ? 0u : mip;
			return { static_cast<float>((std::max)(a_texture.Width() >> shift, 1u)), static_cast<float>((std::max)(a_texture.Height() >> shift, 1u)) };
		}
	}

	Extent InputExtentOf(const Spec& a_spec, std::uint32_t a_slot)
	{
		return ExtentAt(a_spec.inputs[a_slot], a_spec.key.inputs[a_slot]);
	}

	Extent OutputExtentOf(const Spec& a_spec)
	{
		return ExtentAt(a_spec.output, a_spec.key.output);
	}

#if !defined(CS_RELEASE_PROFILE)
	namespace
	{
		/** @brief Which of a step's textures a row of sizes describes. */
		enum class SizeOf : std::uint8_t
		{
			Input,   // t0
			Output,
			Either,  // t0 or the output, by the draw
		};

		/** @brief Where an effect's constants hold a size: two floats at the start of a row, one over the size or the size itself. */
		struct SizeRow
		{
			Effects::ImageSpaceEffectEnum effect;
			std::uint8_t row;
			SizeOf of;
			bool inverse = true;
		};

		constexpr auto kSizeRows = std::to_array<SizeRow>({
			// The full-screen blur's upsample takes its target's texel, every other draw its source's.
			{ Effects::ISHDRDownSample4, 1, SizeOf::Either },
			{ Effects::ISHDRDownSample4RGB2Lum, 1, SizeOf::Input },
			{ Effects::ISHDRDownSample16Lum, 1, SizeOf::Input },
			{ Effects::ISHDRDownSample16LightAdapt, 3, SizeOf::Input },
			{ Effects::ISFXAA, 0, SizeOf::Input },
			{ Effects::ISTemporalAA, 0, SizeOf::Output },
			{ Effects::ISTemporalAA_Water, 0, SizeOf::Output },
			{ Effects::ISDepthOfField, 0, SizeOf::Output },
			{ Effects::ISDepthOfFieldFogged, 0, SizeOf::Output },
			{ Effects::ISDepthOfFieldMaskedFogged, 0, SizeOf::Output },
			{ Effects::ISDistantBlur, 0, SizeOf::Output },
			{ Effects::ISDistantBlurFogged, 0, SizeOf::Output },
			{ Effects::ISDistantBlurMaskedFogged, 0, SizeOf::Output },
			{ Effects::ISDepthOfFieldBlurHCS, 0, SizeOf::Output },
			{ Effects::ISDepthOfFieldBlurVCS, 0, SizeOf::Output },
			{ Effects::ISReflectionBlurHCS, 0, SizeOf::Output },
			{ Effects::ISReflectionBlurVCS, 0, SizeOf::Output },
			{ Effects::ISDownsampleIgnoreBrightest, 0, SizeOf::Input },
			{ Effects::ISDownsampleIgnoreBrightestCS, 0, SizeOf::Input },
			{ Effects::ISSAOCameraZ, 1, SizeOf::Output, false },
			{ Effects::ISMinify, 0, SizeOf::Input, false },
			{ Effects::ISMinifyContrast, 0, SizeOf::Input, false },
		});

		/** @brief Development builds: an error, once per effect, when a step's rows hold another size than the texture it binds. */
		void CheckSizeRows(const Spec& a_spec, std::size_t a_effect, bool a_compute)
		{
			const auto& native = NativeSteps::Get();
			// The rows of a dispatch whose constants are the engine's buffer are not here.
			if (a_compute && !native.computeRows)
				return;
			const auto found = std::ranges::find(kSizeRows, kEffects[a_effect].id, &SizeRow::effect);
			if (found == kSizeRows.end() || found->row >= native.rows.count)
				return;
			std::array<float, 2> held{};
			std::memcpy(held.data(), native.rows.bytes.data() + native.rows.offsets[found->row] * 4u, sizeof(held));
			const auto matches = [&](const Extent& a_extent) {
				const auto one = [&](float a_held, float a_size) {
					const float texels = found->inverse ? a_held * a_size : a_held / a_size;
					return std::abs(texels - 1.0f) < 1.0e-3f;
				};
				return one(held[0], a_extent.first) && one(held[1], a_extent.second);
			};
			const auto input = InputExtentOf(a_spec, 0), output = OutputExtentOf(a_spec);
			if ((found->of != SizeOf::Output && matches(input)) || (found->of != SizeOf::Input && matches(output)))
				return;
			static Util::ReasonLog s_mismatches("[ORG] ImageSpace: a step's constants hold another size than the texture it binds", spdlog::level::err);
			s_mismatches.Report(kEffects[a_effect].effectName,
				fmt::format("{}: row {} is ({}, {}), t0 is {}x{}, the output {}x{}", a_spec.name, found->row, held[0], held[1], input.first, input.second, output.first,
					output.second));
		}
	}
#endif

	std::shared_ptr<const Spec> MakeStepSpec(const StepDesc& a_desc, std::uint32_t a_entry, std::string& a_error)
	{
		const auto effect = EffectIndexOf(a_desc.effect);
		if (effect < 0) {
			a_error = "its effect is not covered";
			return nullptr;
		}
		const auto& info = kEffects[static_cast<std::size_t>(effect)];
		const auto name = [](const StepTexture& a_texture) {
			if (a_texture.engine >= 0)
				return a_texture.engine;
			return a_texture.mip == AnchorPasses::kAllMips ? 0 : WithMip(0, a_texture.mip);
		};
		const auto texture = [](const StepTexture& a_texture) -> FrameAnchors::Texture {
			if (a_texture.owned)
				return AnchorPasses::TextureOf(*a_texture.owned->texture);
			return a_texture.engine >= 0 ? ImportOf(ImportOfName(a_texture.engine)) : FrameAnchors::Texture{};
		};
		const auto format = [&](const StepTexture& a_texture, const FrameAnchors::Texture& a_import) {
			return a_texture.owned ? a_texture.owned->format : RtvFormatOf(a_texture.engine, a_import);
		};
		auto spec = std::make_shared<Spec>();
		spec->entry = a_entry;
		spec->name = a_desc.name;
		spec->permutation = a_desc.permutation;
		auto& key = spec->key;
		key.effect = static_cast<std::uint32_t>(effect);
		key.compute = info.compute;
		key.output = name(a_desc.output);
		key.output1 = a_desc.output1 ? name(a_desc.output1) : -1;
		key.output2 = a_desc.output2 ? name(a_desc.output2) : -1;
		spec->output = texture(a_desc.output);
		if (!spec->output) {
			a_error = "its output could not be resolved";
			return nullptr;
		}
		// The output may still have its last version's extent. The registration is for the extent the revision adopts with it.
		std::tie(spec->width, spec->height) = StepOutputExtent(a_desc.output, spec->output);
		if (a_desc.output1) {
			spec->output1 = texture(a_desc.output1);
			if (!spec->output1) {
				a_error = "its second output could not be resolved";
				return nullptr;
			}
		}
		if (a_desc.output2) {
			spec->output2 = texture(a_desc.output2);
			if (!spec->output2) {
				a_error = "its third output could not be resolved";
				return nullptr;
			}
		}
		if (a_desc.depth) {
			key.depth = a_desc.depth.engine;
			key.depthMode = a_desc.depthMode;
			key.stencilMode = a_desc.stencilMode;
			key.stencilRef = a_desc.stencilRef;
			spec->depth = texture(a_desc.depth);
			spec->depthFormat = DepthViewFormatOf(IndexOfName(a_desc.depth.engine));
			if (!spec->depth || spec->depthFormat == rhi::Format::Unknown) {
				a_error = "its depth-stencil target could not be resolved";
				return nullptr;
			}
		}
		for (std::uint32_t slot = 0; slot < kMaxSlots; ++slot) {
			if (a_desc.latched & (1u << slot)) {
				key.inputs[slot] = kLatchSourceInput;
				key.address[slot] = a_desc.samplers[slot].address;
				key.filter[slot] = a_desc.samplers[slot].filter;
				continue;
			}
			if (!a_desc.inputs[slot])
				continue;
			key.inputs[slot] = name(a_desc.inputs[slot]);
			key.address[slot] = a_desc.samplers[slot].address;
			key.filter[slot] = a_desc.samplers[slot].filter;
			spec->inputs[slot] = texture(a_desc.inputs[slot]);
			if (!spec->inputs[slot]) {
				a_error = fmt::format("its input t{} could not be resolved", slot);
				return nullptr;
			}
		}
		if (!info.compute) {
			key.blend = a_desc.blend;
			spec->format = format(a_desc.output, spec->output);
			if (spec->output1)
				spec->format1 = format(a_desc.output1, spec->output1);
			if (spec->output2)
				spec->format2 = format(a_desc.output2, spec->output2);
			const auto shift = a_desc.output.mip == AnchorPasses::kAllMips ? 0u : a_desc.output.mip;
			const float width = static_cast<float>((std::max)(spec->width >> shift, 1u));
			const float height = static_cast<float>((std::max)(spec->height >> shift, 1u));
			// A render-size step records the whole output. Its quad is drawn in the viewport the hook latches at each draw, so a new
			// ratio needs no registration.
			spec->latchViewport = a_desc.area != StepArea::Full && !info.geometry && !info.vertexStage;
			spec->followsLock = a_desc.area == StepArea::Dynamic;
			key.viewport = OriginViewport(width, height);
		}
		WantSpecProgram(*spec);
		return spec;
	}

	bool RowOn(Frame::SegmentId a_segment, std::uint32_t a_row)
	{
		if (a_segment >= Frame::SegmentId::Count || a_row >= 256)
			return false;
		const auto& rows = Frame::Driver::Current().Segment(a_segment).rows;
		return (rows[a_row / 64] >> (a_row % 64) & 1u) != 0;
	}

	Frame::SegmentId StageOf(std::string_view a_id, Frame::SegmentId a_fallback)
	{
		const auto place = FrameAnchors::Place(a_id);
		return place.stage < static_cast<std::uint32_t>(Frame::SegmentId::Count) ? static_cast<Frame::SegmentId>(place.stage) : a_fallback;
	}

	FrameAnchors::ClientDesc PartClientDesc(std::size_t a_part, std::vector<FrameAnchors::PassDesc> a_passes)
	{
		const auto& client = IS().post[a_part];
		FrameAnchors::ClientDesc desc{};
		desc.id = client.id;
		desc.passes = std::move(a_passes);
		desc.sharedConstants = true;
		desc.gates = { client.gate };
		desc.active = [a_part] { return !IS().post[a_part].batch.empty(); };
		desc.commit = [a_part](const FrameAnchors::Point&) {
			auto& current = IS().post[a_part];
			CommitBatch(current.batch, *current.latch, *current.gate);
		};
		desc.executed = [](const FrameAnchors::Point&) { IS().executed = true; };
		return desc;
	}

	bool StageStep(PostClient& a_client, std::uint32_t a_entry, const Spec* a_spec, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups)
	{
		auto& state = IS();
#if !defined(CS_RELEASE_PROFILE)
		if (a_spec)
			CheckSizeRows(*a_spec, a_effect, a_compute);
#endif
		Pending pending{ .entry = a_entry, .compute = a_compute, .groups = a_groups };
		std::vector<std::shared_ptr<const void>> blocks;
		StepSource::StepConstants(pending, blocks, a_spec, a_effect, a_compute);
		a_client.batch.push_back(std::move(pending));
		for (auto& block : blocks)
			state.postKeep.push_back(std::move(block));
		++state.taken;
		// Says once per effect that a step took it, so a test can tell a path ran. Render thread only.
		static std::array<bool, kEffects.size()> firstTaken{};
		if (!firstTaken[a_effect]) {
			firstTaken[a_effect] = true;
			logger::info("[ORG] ImageSpace: first {} taken by its step", kEffects[a_effect].effectName);
		}
		return true;
	}
}
