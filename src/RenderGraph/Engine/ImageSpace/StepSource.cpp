// Every place a step's sources differ between a native step and a captured draw (StepSource.h).

#include "RenderGraph/Engine/ImageSpace/StepSource.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "Globals.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"

#include <algorithm>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		const auto& Shadow()
		{
			return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
		}

		/** @brief BSGraphics::Renderer::SetDirtyStates: applies the engine's pending state for a draw (false) or a dispatch (true). */
		void SetDirtyStates(bool a_compute)
		{
			static REL::Relocation<void (*)(bool)> setDirtyStates{ REL::RelocationID(75580, 77386) };
			setDirtyStates(a_compute);
		}
	}

	ArmedStep::ArmedStep(std::size_t a_effect, const RE::BSImagespaceShader* a_shader, bool a_computeRows, bool a_fullViewport, bool a_boundTargets)
	{
		auto& native = NativeSteps::Get();
		native.effect = a_effect;
		native.shader = a_shader;
		native.computeRows = a_computeRows;
		native.fullViewport = a_fullViewport;
		native.boundTargets = a_boundTargets;
		native.armed = true;
	}

	ArmedStep::~ArmedStep()
	{
		auto& native = NativeSteps::Get();
		native.armed = false;
		native.computeRows = false;
		native.fullViewport = false;
		native.boundTargets = false;
		native.flowSource = nullptr;
		native.masks = nullptr;
	}

	namespace StepSource
	{
		void SetRows(const NativeSteps::Rows& a_rows)
		{
			auto& native = NativeSteps::Get();
			native.rows = a_rows;
			native.rowsAt = {};
			native.sprite = {};
		}

		bool EngineStateBound()
		{
			return !NativeSteps::Get().armed;
		}

		void DrawTargets(bool a_compute, std::int32_t& a_input, std::int32_t& a_output)
		{
			const auto& native = NativeSteps::Get();
			if (native.armed && native.shader && !a_compute && !native.boundTargets) {
				// A native draw through base Render applied no engine state: its targets come from the effect's texture list. An explicit
				// Render's caller set them in the shadow state before the call (ImageSpaceFill's target, the TAA helper's), so it reads
				// them there like a captured draw.
				NativeSteps::TextureTargets(*native.shader, a_input, a_output);
				return;
			}
			const auto& shadow = Shadow();
			a_input = InputOfView(a_compute ? shadow.CSTexture[0] : shadow.PSTexture[0]);
			a_output = a_compute ? TargetOfUav(shadow.CSUAV[0]) : static_cast<std::int32_t>(shadow.renderTargets[0]);
		}

		void SlotSource(std::uint32_t a_slot, std::int32_t& a_target, ID3D11ShaderResourceView*& a_view)
		{
			const auto& native = NativeSteps::Get();
			if (native.armed && native.masks) {
				// A snapshot bake: its masks are loaded textures, never engine targets.
				a_view = (*native.masks)[a_slot];
				a_target = -1;
				return;
			}
			if (native.armed && native.shader) {
				// Native: the slot from the effect's texture list.
				std::int32_t listedTarget = -1;
				ID3D11ShaderResourceView* listedView = nullptr;
				const bool known = NativeSteps::SlotTexture(*native.shader, a_slot, listedTarget, listedView);
				a_view = known ? listedView : nullptr;
				a_target = listedTarget;
				return;
			}
			a_view = Shadow().PSTexture[a_slot];
			// Default textures are loaded textures like the masks, so read them by heap index.
			const auto input = a_view ? InputOfView(a_view) : -1;
			a_target = input >= 0 && !(input & kDefaultTextureInput) ? input : -1;
		}

		Geometry DrawGeometry()
		{
			const auto& native = NativeSteps::Get();
			if (native.armed) {
				// Native: the quad BuildShape or BuildSprite read from the geometry the engine passed to Render.
				return { .shape = native.sprite.shape, .start = 0, .triangles = native.sprite.triangles };
			}
			const auto& state = IS();
			return { .shape = state.drawShape, .start = state.drawStart, .triangles = state.drawTriangles, .topology = static_cast<std::uint32_t>(Shadow().topology) };
		}

		void SpriteTexture(std::int32_t& a_target, ID3D11ShaderResourceView*& a_view)
		{
			const auto& native = NativeSteps::Get();
			if (native.armed) {
				// Native: the texture BuildSprite took from the flare's data.
				a_view = native.sprite.view;
				a_target = native.sprite.target;
				return;
			}
			a_view = Shadow().PSTexture[0];
			const auto bound = a_view ? InputOfView(a_view) : -1;
			a_target = bound >= 0 && !(bound & kDefaultTextureInput) ? bound : -1;
		}

		const char* SpriteConstants(Constants::Location& a_pixel, Constants::Location& a_vertex)
		{
			auto& native = NativeSteps::Get();
			if (native.armed) {
				// Native: the rows BuildSprite made, with no engine state applied.
				a_pixel = native.rows.size ? Constants::Upload({ native.rows.bytes.data(), native.rows.size }) : Constants::Location{};
				a_vertex = native.sprite.vertex.size ? Constants::Upload({ native.sprite.vertex.bytes.data(), native.sprite.vertex.size }) : Constants::Location{};
				if (!a_pixel.owner || !a_vertex.owner)
					return "a native lens flare sprite has no PerGeometry for a stage; it draws nothing";
				++native.taken;
				return nullptr;
			}
			SetDirtyStates(false);
			// Both stages read their own PerGeometry: the vertex stage places the sprite, the pixel stage tints it.
			const auto use = Constants::Capture(Constants::kDrawStages);
			const auto* pixel = use.Valid() ? Constants::Find(use, Constants::Stage::Pixel, 2) : nullptr;
			const auto* vertex = use.Valid() ? Constants::Find(use, Constants::Stage::Vertex, 2) : nullptr;
			if (!pixel)
				return "a lens flare sprite's capture holds no PerGeometry for its pixel stage; it draws nothing";
			if (!vertex)
				return "a lens flare sprite's capture holds no PerGeometry for its vertex stage; it draws nothing";
			a_pixel = Constants::Where(*pixel);
			a_vertex = Constants::Where(*vertex);
			if (!a_pixel.owner || !a_vertex.owner)
				RenderGraph::Fatal("ISLensFlare", "its captured constants have no ring chunk");
			return nullptr;
		}

		bool WholeOutput()
		{
			const auto& native = NativeSteps::Get();
			return native.armed && native.fullViewport;
		}

		ID3D11ShaderResourceView* FlowSource()
		{
			const auto& native = NativeSteps::Get();
			return native.armed ? native.flowSource : Shadow().CSTexture[0];
		}

		void StepConstants(Pending& a_pending, std::vector<std::shared_ptr<const void>>& a_blocks, const Spec* a_spec, std::size_t a_effect, bool a_compute)
		{
			if (a_compute && NativeSteps::Get().armed && NativeSteps::Get().computeRows) {
				// The native post chain's dispatch: its CS b0 rows are computed, nothing of the engine's is bound or captured.
				auto& native = NativeSteps::Get();
				const auto rowsAt = Constants::Upload({ native.rows.bytes.data(), native.rows.size });
				if (!rowsAt.owner) {
					RenderGraph::Fatal(kEffects[a_effect].effectName, "its computed constants have no ring chunk");
				}
				a_pending.at = { .srv = rowsAt.srvIndex, .offset = rowsAt.offset, .size = native.rows.size };
				a_blocks.push_back(rowsAt.owner);
				++native.taken;
			} else if (a_compute) {
				// A native dispatch applies no engine state: only the CS b0 buffer is bound for the capture.
				if (!NativeSteps::Get().armed)
					SetDirtyStates(true);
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
				a_pending.at = { .srv = at.srvIndex, .offset = at.offset, .size = at.size };
				a_blocks.push_back(at.owner);
			} else if (auto& native = NativeSteps::Get(); native.armed) {
				// Native: the rows the engine's SetupGeometry would write and CS's FrameBuffer, with no engine state applied.
				const auto frameAt = NativeSteps::FrameLocation();
				const auto rowsAt = native.rowsAt.owner ? native.rowsAt : native.rows.size ? Constants::Upload({ native.rows.bytes.data(), native.rows.size }) : frameAt;
				if (!frameAt.owner || !rowsAt.owner) {
					RenderGraph::Fatal(kEffects[a_effect].effectName, "its computed constants have no ring chunk");
				}
				a_pending.at = { .srv = rowsAt.srvIndex, .offset = rowsAt.offset, .frameSrv = frameAt.srvIndex, .frameOffset = frameAt.offset, .size = native.rows.size,
					.frameSize = frameAt.size };
				a_blocks.push_back(rowsAt.owner);
				a_blocks.push_back(frameAt.owner);
				++native.taken;
				if (a_spec && a_spec->latchViewport) {
					a_pending.at.viewport = RenderViewportOf(*a_spec);
					a_pending.vertices = 6;
				}
			} else {
				SetDirtyStates(false);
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
				a_pending.at = { .srv = at.srvIndex, .offset = at.offset, .frameSrv = frameAt.srvIndex, .frameOffset = frameAt.offset, .size = slot ? at.size : 0u,
					.frameSize = frameAt.size };
				a_blocks.push_back(at.owner);
				a_blocks.push_back(frameAt.owner);
				// A render-size step draws its quad, two triangles, in the viewport of this draw's ratios. A StepArea::Dynamic step takes the
				// engine's own viewport, which SetDirtyStates just applied: the effect keeps the dynamic-resolution one or sets the whole target.
				if (a_spec && a_spec->latchViewport) {
					a_pending.at.viewport = RenderViewportOf(*a_spec);
					if (a_spec->followsLock) {
						const auto mip = MipOfName(a_spec->key.output);
						const auto shift = mip == AnchorPasses::kAllMips ? 0u : mip;
						const float width = static_cast<float>((std::max)(a_spec->width >> shift, 1u));
						const float height = static_cast<float>((std::max)(a_spec->height >> shift, 1u));
						D3D11_VIEWPORT viewport{};
						UINT count = 1;
						globals::d3d::context->RSGetViewports(&count, &viewport);
						if (count == 1 && viewport.Width > 0.0f && viewport.Height > 0.0f)
							a_pending.at.viewport = { std::clamp(SnapToPixel(viewport.Width), 1.0f, width) / width, std::clamp(SnapToPixel(viewport.Height), 1.0f, height) / height,
								0.0f, 0.0f };
					}
					a_pending.vertices = 6;
				}
			}
		}
	}
}
