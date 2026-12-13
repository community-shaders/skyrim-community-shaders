// The armed step and what it reads (StepSource.h).

#include "RenderGraph/Engine/ImageSpace/StepSource.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "Globals.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		const auto& Shadow()
		{
			return RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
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
	}

	ArmedStep::~ArmedStep()
	{
		auto& native = NativeSteps::Get();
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

		void DrawTargets(std::int32_t& a_input, std::int32_t& a_output)
		{
			const auto& native = NativeSteps::Get();
			if (native.shader && !native.boundTargets) {
				NativeSteps::TextureTargets(*native.shader, a_input, a_output);
				return;
			}
			// An explicit Render's caller set them in the shadow state before the call (the TAA helper's).
			const auto& shadow = Shadow();
			a_input = InputOfView(shadow.PSTexture[0]);
			a_output = static_cast<std::int32_t>(shadow.renderTargets[0]);
		}

		void SlotSource(std::uint32_t a_slot, std::int32_t& a_target, ID3D11ShaderResourceView*& a_view)
		{
			const auto& native = NativeSteps::Get();
			a_target = -1;
			a_view = nullptr;
			if (native.masks)
				a_view = (*native.masks)[a_slot];
			else if (native.shader && !NativeSteps::SlotTexture(*native.shader, a_slot, a_target, a_view))
				a_view = nullptr;
		}

		Geometry DrawGeometry()
		{
			const auto& sprite = NativeSteps::Get().sprite;
			return { .shape = sprite.shape, .triangles = sprite.triangles };
		}

		void SpriteTexture(std::int32_t& a_target, ID3D11ShaderResourceView*& a_view)
		{
			const auto& sprite = NativeSteps::Get().sprite;
			a_view = sprite.view;
			a_target = sprite.target;
		}

		const char* SpriteConstants(Constants::Location& a_pixel, Constants::Location& a_vertex)
		{
			auto& native = NativeSteps::Get();
			a_pixel = native.rows.size ? Constants::Upload({ native.rows.bytes.data(), native.rows.size }) : Constants::Location{};
			a_vertex = native.sprite.vertex.size ? Constants::Upload({ native.sprite.vertex.bytes.data(), native.sprite.vertex.size }) : Constants::Location{};
			if (!a_pixel.owner || !a_vertex.owner)
				return "a lens flare sprite has no PerGeometry for a stage; it draws nothing";
			++native.taken;
			return nullptr;
		}

		bool WholeOutput()
		{
			return NativeSteps::Get().fullViewport;
		}

		ID3D11ShaderResourceView* FlowSource()
		{
			const auto& native = NativeSteps::Get();
			// The engine's flow copy set its source in the shadow state before its DispatchComputeShader call.
			return native.flowSource ? native.flowSource : Shadow().CSTexture[0];
		}

		void StepConstants(Pending& a_pending, std::vector<std::shared_ptr<const void>>& a_blocks, const Spec* a_spec, std::size_t a_effect, bool a_compute)
		{
			auto& native = NativeSteps::Get();
			++native.taken;
			if (a_compute && native.computeRows) {
				const auto rowsAt = Constants::Upload({ native.rows.bytes.data(), native.rows.size });
				if (!rowsAt.owner)
					RenderGraph::Fatal(kEffects[a_effect].effectName, "its computed constants have no ring chunk");
				a_pending.at = { .srv = rowsAt.srvIndex, .offset = rowsAt.offset, .size = native.rows.size };
				a_blocks.push_back(rowsAt.owner);
				return;
			}
			if (a_compute) {
				// The effect filled the engine's CS b0 buffer, which the capture reads while it is bound.
				ID3D11Buffer* constants = Tripwire::Unwrap(Constants::EngineComputeBuffer());
				if (!constants)
					RenderGraph::Fatal(kEffects[a_effect].effectName, "no engine compute constant buffer");
				globals::d3d::context->CSSetConstantBuffers(0, 1, &constants);
				const auto use = Constants::Capture(Constants::StageBit(Constants::Stage::Compute));
				const auto* slot = use.Valid() ? Constants::Find(use, Constants::Stage::Compute, 0) : nullptr;
				const auto at = slot ? Constants::Where(*slot) : Constants::Location{};
				if (!slot || !at.owner)
					RenderGraph::Fatal(kEffects[a_effect].effectName, "the capture holds no compute constants for its dispatch");
				a_pending.at = { .srv = at.srvIndex, .offset = at.offset, .size = at.size };
				a_blocks.push_back(at.owner);
				return;
			}
			const auto frameAt = NativeSteps::FrameLocation();
			const auto rowsAt = native.rowsAt.owner ? native.rowsAt : native.rows.size ? Constants::Upload({ native.rows.bytes.data(), native.rows.size }) :
			                                                                             frameAt;
			if (!frameAt.owner || !rowsAt.owner)
				RenderGraph::Fatal(kEffects[a_effect].effectName, "its computed constants have no ring chunk");
			a_pending.at = { .srv = rowsAt.srvIndex, .offset = rowsAt.offset, .frameSrv = frameAt.srvIndex, .frameOffset = frameAt.offset, .size = native.rows.size, .frameSize = frameAt.size };
			a_blocks.push_back(rowsAt.owner);
			a_blocks.push_back(frameAt.owner);
			if (a_spec && a_spec->latchViewport) {
				a_pending.at.viewport = RenderViewportOf(*a_spec);
				a_pending.vertices = 6;
			}
		}
	}
}
