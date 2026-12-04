#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Engine/Constants/EngineConstants.h"
#include "RenderGraph/Engine/Targets/TargetRef.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "State.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <cstdint>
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
			auto* view = globals::game::renderer->GetDepthStencilData().depthStencils[a_index].views[0];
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

	const EffectInfo& CoveredEffect(Effects::ImageSpaceEffectEnum a_effect)
	{
		const auto index = EffectIndexOf(a_effect);
		if (index < 0)
			RenderGraph::Fatal("ImageSpace", fmt::format("effect {} is not in CS's effect table", static_cast<std::uint32_t>(a_effect)));
		return kEffects[static_cast<std::size_t>(index)];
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
			if (a_output.engine & kHdrSceneOutput) {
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
			// ratio needs no registration (decision 6a).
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
		static REL::Relocation<void (*)(bool)> setDirtyStates{ REL::RelocationID(75580, 77386) };
		Pending pending{ .entry = a_entry, .compute = a_compute, .groups = a_groups };
		std::vector<std::shared_ptr<const void>> blocks;
		if (a_compute && NativeSteps::Get().armed && NativeSteps::Get().computeRows) {
			// The native post chain's dispatch: its CS b0 rows are computed, nothing of the engine's is bound or captured.
			auto& native = NativeSteps::Get();
			const auto rowsAt = Constants::Upload({ native.rows.bytes.data(), native.rows.size });
			if (!rowsAt.owner) {
				RenderGraph::Fatal(kEffects[a_effect].effectName, "its computed constants have no ring chunk");
			}
			pending.at = { .srv = rowsAt.srvIndex, .offset = rowsAt.offset, .size = native.rows.size };
			blocks.push_back(rowsAt.owner);
			++native.taken;
		} else if (a_compute) {
			// A native dispatch applies no engine state: only the CS b0 buffer is bound for the capture.
			if (!NativeSteps::Get().armed)
				setDirtyStates(true);
			else
				++NativeSteps::Get().taken;
			ID3D11Buffer* constants = Tripwire::Unwrap(Constants::EngineComputeBuffer());
			if (!constants) {
				RenderGraph::Fatal(kEffects[a_effect].effectName, "no engine compute constant buffer");
			}
			globals::d3d::context->CSSetConstantBuffers(0, 1, &constants);
			const auto use = Constants::Capture(Constants::StageBit(Constants::Stage::Compute));
			const auto* slot = use.Valid() ? Constants::Find(use, Constants::Stage::Compute, 0) : nullptr;
			const auto at = slot ? Constants::Where(*slot) : Constants::Location{};
			if (!slot || !at.owner) {
				RenderGraph::Fatal(kEffects[a_effect].effectName, "the capture holds no compute constants for its dispatch");
			}
			pending.at = { .srv = at.srvIndex, .offset = at.offset, .size = at.size };
			blocks.push_back(at.owner);
		} else if (auto& native = NativeSteps::Get(); native.armed) {
			// Native: the rows the engine's SetupGeometry would write and CS's FrameBuffer, with no engine state applied.
			const auto frameAt = NativeSteps::FrameLocation();
			const auto rowsAt = native.rowsAt.owner ? native.rowsAt : native.rows.size ? Constants::Upload({ native.rows.bytes.data(), native.rows.size }) : frameAt;
			if (!frameAt.owner || !rowsAt.owner) {
				RenderGraph::Fatal(kEffects[a_effect].effectName, "its computed constants have no ring chunk");
			}
			pending.at = { .srv = rowsAt.srvIndex, .offset = rowsAt.offset, .frameSrv = frameAt.srvIndex, .frameOffset = frameAt.offset, .size = native.rows.size,
				.frameSize = frameAt.size };
			blocks.push_back(rowsAt.owner);
			blocks.push_back(frameAt.owner);
			++native.taken;
			if (a_spec && a_spec->latchViewport) {
				pending.at.viewport = RenderViewportOf(*a_spec);
				pending.vertices = 6;
			}
		} else {
			setDirtyStates(false);
			const auto use = Constants::Capture(Constants::kDrawStages);
			const auto* slot = use.Valid() ? Constants::Find(use, Constants::Stage::Pixel, 2) : nullptr;
			const auto* frameSlot = use.Valid() ? Constants::Find(use, Constants::Stage::Pixel, 12) : nullptr;
			if (!frameSlot) {
				RenderGraph::Fatal(kEffects[a_effect].effectName, "the capture holds no PerFrame constants for its draw");
			}
			const auto frameAt = Constants::Where(*frameSlot);
			const auto at = slot ? Constants::Where(*slot) : frameAt;
			if (!at.owner || !frameAt.owner) {
				RenderGraph::Fatal(kEffects[a_effect].effectName, "its captured constants have no ring chunk");
			}
			pending.at = { .srv = at.srvIndex, .offset = at.offset, .frameSrv = frameAt.srvIndex, .frameOffset = frameAt.offset, .size = slot ? at.size : 0u,
				.frameSize = frameAt.size };
			blocks.push_back(at.owner);
			blocks.push_back(frameAt.owner);
			// A render-size step draws its quad, two triangles, in the viewport of this draw's ratios. A StepArea::Dynamic step takes the
			// engine's own viewport, which SetDirtyStates just applied: the effect keeps the dynamic-resolution one or sets the whole target.
			if (a_spec && a_spec->latchViewport) {
				pending.at.viewport = RenderViewportOf(*a_spec);
				if (a_spec->followsLock) {
					const auto mip = MipOfName(a_spec->key.output);
					const auto shift = mip == AnchorPasses::kAllMips ? 0u : mip;
					const float width = static_cast<float>((std::max)(a_spec->width >> shift, 1u));
					const float height = static_cast<float>((std::max)(a_spec->height >> shift, 1u));
					D3D11_VIEWPORT viewport{};
					UINT count = 1;
					globals::d3d::context->RSGetViewports(&count, &viewport);
					if (count == 1 && viewport.Width > 0.0f && viewport.Height > 0.0f)
						pending.at.viewport = { std::clamp(SnapToPixel(viewport.Width), 1.0f, width) / width, std::clamp(SnapToPixel(viewport.Height), 1.0f, height) / height,
							0.0f, 0.0f };
				}
				pending.vertices = 6;
			}
		}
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

	void CheckStepState(std::size_t a_effect, const Spec& a_spec, const std::array<std::int32_t, kMaxTargets>& a_targets)
	{
		// A native step applies no engine state, so there is nothing bound to compare.
		if (NativeSteps::Get().armed)
			return;
		static std::set<std::size_t> checked;
		if (!checked.insert(a_effect).second)
			return;
		const auto& shadow = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
		std::string differences;
		const auto note = [&](std::string a_what) {
			if (!differences.empty())
				differences += "; ";
			differences += a_what;
		};
		for (std::uint32_t target = 0; target < kMaxTargets; ++target) {
			const auto bound = static_cast<std::int32_t>(shadow.renderTargets[target]);
			if (a_targets[target] >= 0 && bound != a_targets[target])
				note(fmt::format("target {} is rt{}, the step's rt{}", target, bound, a_targets[target]));
		}
		const auto blend = a_spec.key.blend;
		if (shadow.alphaBlendMode != (blend & 0xFF) || shadow.alphaBlendAlphaToCoverage != ((blend >> 8) & 0xFF) || shadow.alphaBlendWriteMode != ((blend >> 16) & 0xFF))
			note(fmt::format("blend mode {}, coverage {} and write mode {}, the step's {}, {} and {}", shadow.alphaBlendMode, shadow.alphaBlendAlphaToCoverage,
				shadow.alphaBlendWriteMode, blend & 0xFF, (blend >> 8) & 0xFF, (blend >> 16) & 0xFF));
		if (a_spec.depth) {
			const auto depthMode = static_cast<std::uint32_t>(shadow.depthStencilDepthMode);
			if (shadow.depthStencil != IndexOfName(a_spec.key.depth) || depthMode != a_spec.key.depthMode || shadow.depthStencilStencilMode != a_spec.key.stencilMode ||
				shadow.stencilRef != a_spec.key.stencilRef)
				note(fmt::format("depth target {} with depth mode {}, stencil mode {} and reference {}, the step's {}, {}, {} and {}", shadow.depthStencil, depthMode,
					shadow.depthStencilStencilMode, shadow.stencilRef, IndexOfName(a_spec.key.depth), a_spec.key.depthMode, a_spec.key.stencilMode, a_spec.key.stencilRef));
		}
		for (std::uint32_t slot = 0; slot < kEffects[a_effect].samplers; ++slot) {
			if (!SlotRead(a_spec, slot))
				continue;
			const auto address = static_cast<std::uint32_t>(shadow.PSTextureAddressMode[slot].underlying());
			const auto filter = static_cast<std::uint32_t>(shadow.PSTextureFilterMode[slot].underlying());
			if (address != a_spec.key.address[slot] || filter != a_spec.key.filter[slot])
				note(fmt::format("s{} has address {} and filter {}, the step's {} and {}", slot, address, filter, a_spec.key.address[slot], a_spec.key.filter[slot]));
		}
		if (differences.empty())
			logger::info("[ORG] ImageSpace: {}'s step ({}) matches the engine's state at its first draw", kEffects[a_effect].effectName, a_spec.name);
		else
			logger::error("[ORG] ImageSpace: {}'s step ({}) differs from the engine's state at its first draw: {}", kEffects[a_effect].effectName, a_spec.name, differences);
	}
}
