
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/EngineReads.h"

#include "Deferred.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Pipeline/StateConversion.h"

namespace SceneRenderer
{
	RasterStateArray& EngineRasterStates()
	{
		static auto* states = reinterpret_cast<RasterStateArray*>(REL::RelocationID(524748, 411363).address());
		return *states;
	}

	const EngineStateTable::Blend* EngineStateTable::BlendAt(const std::vector<Blend>& a_table, std::uint32_t a_blendMode, std::uint32_t a_alphaToCoverage,
		std::uint32_t a_writeMode, std::uint32_t a_extra)
	{
		if (a_blendMode >= kBlendModes || a_alphaToCoverage >= 2 || a_writeMode >= kWriteModes || a_extra >= 2)
			return nullptr;
		return &a_table[((a_blendMode * 2 + a_alphaToCoverage) * kWriteModes + a_writeMode) * 2 + a_extra];
	}

	const EngineStateTable::DepthStencil* EngineStateTable::DepthStencilAt(std::uint32_t a_depthMode, std::uint32_t a_stencilMode) const
	{
		return a_depthMode < kDepthModes && a_stencilMode < kStencilModes ? &depthStencil[a_depthMode * kStencilModes + a_stencilMode] : nullptr;
	}

	std::shared_ptr<const EngineStateTable> ReadEngineStateTable()
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		auto table = std::make_shared<EngineStateTable>();
		for (std::size_t mode = 0; mode < table->depthBias.size(); ++mode)
			if (auto* state = EngineRasterStates()[0][1][mode][0]) {
				D3D11_RASTERIZER_DESC desc{};
				state->GetDesc(&desc);
				table->depthBias[mode] = { static_cast<float>(desc.DepthBias), desc.DepthBiasClamp, desc.SlopeScaledDepthBias, true };
				if (!table->frontCCW)
					table->frontCCW = desc.FrontCounterClockwise != FALSE;
			}
		const auto read = [](auto* a_stateOf, std::vector<EngineStateTable::Blend>& a_into) {
			a_into.reserve(EngineStateTable::kBlendModes * 2 * EngineStateTable::kWriteModes * 2);
			for (std::uint32_t mode = 0; mode < EngineStateTable::kBlendModes; ++mode)
				for (std::uint32_t alphaToCoverage = 0; alphaToCoverage < 2; ++alphaToCoverage)
					for (std::uint32_t writeMode = 0; writeMode < EngineStateTable::kWriteModes; ++writeMode)
						for (std::uint32_t extra = 0; extra < 2; ++extra) {
							auto& out = a_into.emplace_back();
							const auto blend = Pipeline::FindBlend(a_stateOf(mode, alphaToCoverage, writeMode, extra));
							if (!blend) {
								out.error = "there is no engine state object";
								continue;
							}
							out.state = blend->rhi;
							out.error = blend->error.empty() && blend->dualSource ? std::string("it reads a second source") : blend->error;
							out.readsBlendFactor = Pipeline::ReadsBlendFactor(blend->d3d);
						}
		};
		read(&Pipeline::EngineBlendState, table->forward);
		read(&Deferred::BlendState, table->deferred);
		table->depthStencil.reserve(EngineStateTable::kDepthModes * EngineStateTable::kStencilModes);
		for (std::uint32_t depth = 0; depth < EngineStateTable::kDepthModes; ++depth)
			for (std::uint32_t stencil = 0; stencil < EngineStateTable::kStencilModes; ++stencil) {
				const auto state = Pipeline::FindDepthStencil(Pipeline::EngineDepthStencilState(depth, stencil));
				table->depthStencil.push_back(state ? EngineStateTable::DepthStencil{ state->rhi, true } : EngineStateTable::DepthStencil{});
			}
		return table;
	}

	std::uint32_t DecalDepthBiasMode(std::uint32_t a_decalGroup)
	{
		return DecalDepthBiasMode(a_decalGroup, CS_ENGINE_READ(Camera, RE::DrawWorld::GetSingleton()).disableSunShadows);
	}

	std::uint32_t DecalDepthBiasMode(std::uint32_t a_decalGroup, bool a_variant)
	{
		// The byte the ToggleDepthBias console command flips, read by AE 106586.
		static const REL::Relocation<std::uint8_t*> depthBiasEnabled{ REL::Offset(Engine::Address::kDepthBiasEnabled) };
		const std::uint32_t variant = a_variant ? 1u : 0u;
		switch (a_decalGroup) {
		case 1:
			return *depthBiasEnabled ? 6u + variant : 0u;
		case 2:
			return 10u + variant;
		case 3:
			// A multi-index shape's layer, geometry group 2 (AE 106586 + 0xca).
			return *depthBiasEnabled ? 8u + variant : 0u;
		default:
			return 0;
		}
	}
}
