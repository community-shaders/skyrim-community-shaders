#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "State.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	std::string VariantText(const StepVariant& a_variant)
	{
		const auto& v = a_variant;
		const std::pair<std::string_view, std::int64_t> fields[]{ { "parity", v.parity }, { "normals", v.normals }, { "index", v.index }, { "form", v.form },
			{ "slot", v.slot }, { "in", v.in }, { "out", v.out }, { "last", v.last }, { "masked", v.masked }, { "blurred", v.blurred }, { "blended", v.blended },
			{ "routed", v.routed }, { "posted", v.posted }, { "direct", v.direct } };
		std::string text;
		for (const auto& [name, value] : fields)
			if (value != 0)
				text += fmt::format("{}{} {}", text.empty() ? " (" : ", ", name, value);
		return text.empty() ? text : text + ")";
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
		/** @brief The adopted size at the mip a_name views. */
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

	std::shared_ptr<const Spec> MakeStepSpec(const StepDesc& a_desc, std::uint32_t a_entry, std::string& a_error)
	{
		const auto effect = EffectIndexOf(a_desc.effect);
		if (effect < 0)
			RenderGraph::Fatal("ImageSpace", fmt::format("step {} draws an effect that has no row in kEffects", a_desc.name));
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
		const auto fail = [&](std::string a_why) {
			a_error = std::move(a_why);
			return nullptr;
		};
		auto spec = std::make_shared<Spec>();
		spec->entry = a_entry;
		spec->name = a_desc.name;
		spec->permutation = a_desc.permutation;
		auto& key = spec->key;
		key.effect = static_cast<std::uint32_t>(effect);
		key.output = name(a_desc.output);
		key.output1 = a_desc.output1 ? name(a_desc.output1) : -1;
		key.output2 = a_desc.output2 ? name(a_desc.output2) : -1;
		spec->output = texture(a_desc.output);
		spec->output1 = texture(a_desc.output1);
		spec->output2 = texture(a_desc.output2);
		if (!spec->output)
			return fail("its output could not be resolved");
		if (a_desc.output1 && !spec->output1)
			return fail("its second output could not be resolved");
		if (a_desc.output2 && !spec->output2)
			return fail("its third output could not be resolved");
		// The output may still have its last version's extent.
		std::tie(spec->width, spec->height) = StepOutputExtent(a_desc.output, spec->output);
		for (std::uint32_t slot = 0; slot < kMaxSlots; ++slot) {
			const bool latched = a_desc.latched & (1u << slot);
			if (!latched && !a_desc.inputs[slot])
				continue;
			key.address[slot] = a_desc.samplers[slot].address;
			key.filter[slot] = a_desc.samplers[slot].filter;
			key.inputs[slot] = latched ? kLatchSourceInput : name(a_desc.inputs[slot]);
			if (latched)
				continue;
			spec->inputs[slot] = texture(a_desc.inputs[slot]);
			if (!spec->inputs[slot])
				return fail(fmt::format("its input t{} could not be resolved", slot));
		}
		if (!info.compute) {
			key.blend = a_desc.blend;
			spec->format = format(a_desc.output, spec->output);
			if (spec->output1)
				spec->format1 = format(a_desc.output1, spec->output1);
			if (spec->output2)
				spec->format2 = format(a_desc.output2, spec->output2);
			spec->latchViewport = a_desc.area != StepArea::Full && !info.geometry && !info.vertexStage;
		}
		WantSpecProgram(*spec);
		return spec;
	}

	void AllRows(const StepPart& a_part, std::array<std::uint64_t, 4>& a_rows)
	{
		for (std::uint32_t entry = 0; entry < a_part.count; ++entry)
			if (const auto row = a_part.RowOf(entry); row < 256)
				a_rows[row / 64] |= 1ull << (row % 64);
	}

	bool RowOn(Frame::SegmentId a_segment, std::uint32_t a_row)
	{
		if (a_segment >= Frame::SegmentId::Count || a_row >= 256)
			return false;
		const auto& rows = Frame::Driver::Current().Segment(a_segment).rows;
		return (rows[a_row / 64] >> (a_row % 64) & 1u) != 0;
	}

	FrameAnchors::ClientDesc PartClientDesc(std::size_t a_part, std::vector<FrameAnchors::PassDesc> a_passes)
	{
		const auto& client = IS().post[a_part];
		FrameAnchors::ClientDesc desc{};
		desc.id = client.id;
		desc.passes = std::move(a_passes);
		desc.sharedConstants = true;
		desc.active = [a_part] { return !IS().post[a_part].batch.empty(); };
		desc.commit = [a_part](const FrameAnchors::Point&) {
			auto& current = IS().post[a_part];
			CommitBatch(current.batch, *current.latch, *current.gate);
		};
		return desc;
	}

	void StageStep(PostClient& a_client, std::uint32_t a_entry, const Spec* a_spec, std::size_t a_effect, const StepInput& a_input)
	{
		auto& state = IS();
		const auto& info = kEffects[a_effect];
		const auto uploaded = [&](Constants::Location a_at) {
			if (!a_at)
				RenderGraph::Fatal(info.effectName, "its computed constants could not be uploaded");
			return a_at;
		};
		const auto rows = a_input.rows.Bytes();
		Pending pending{ .entry = a_entry, .compute = info.compute, .groups = a_input.groups, .submitted = a_input.submitted };
		if (info.compute) {
			if (rows.empty())
				RenderGraph::Fatal(info.effectName, "nothing wrote compute constants for its dispatch");
			const auto rowsAt = uploaded(Constants::Upload(rows));
			pending.at = { .srv = rowsAt.srvIndex, .offset = rowsAt.offset, .size = rowsAt.size, .rowsView = rowsAt.constantView };
		} else {
			const auto frameAt = uploaded(NativeSteps::FrameLocation());
			const bool hasRows = a_input.rowsAt || !rows.empty();
			// An effect without rows still gets a valid place to bind.
			const auto rowsAt = a_input.rowsAt ? uploaded(a_input.rowsAt) : hasRows ? uploaded(Constants::Upload(rows)) :
			                                                                          frameAt;
			pending.at = { .srv = rowsAt.srvIndex, .offset = rowsAt.offset, .frameSrv = frameAt.srvIndex, .frameOffset = frameAt.offset, .size = hasRows ? rowsAt.size : 0, .frameSize = frameAt.size, .rowsView = rowsAt.constantView, .frameView = frameAt.constantView };
			const auto jitterUv = globals::features::upscaling.RenderJitterUv();
			pending.at.jitterUv = { jitterUv.x, jitterUv.y };
			if (a_spec && a_spec->latchViewport)
				pending.vertices = 6;
		}
		a_client.batch.push_back(std::move(pending));
		++state.taken;
	}
}
