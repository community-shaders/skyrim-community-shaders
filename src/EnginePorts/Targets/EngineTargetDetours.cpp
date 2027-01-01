/** @brief The create detours and their install. */
#include "EnginePorts/Targets/EngineTargetSetInternal.h"

namespace RenderGraph::Engine::Targets
{
	namespace
	{
		/** @brief Records the first set's targets, made with D3D11 before the graph exists, for DeclareSet. Nothing makes a target again after that. */
		template <auto Records, auto NameOf, class Properties>
		struct CreateTarget
		{
			static void thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_target, const char* a_name, Properties* a_properties)
			{
				auto& records = Set().*Records;
				const bool known = a_properties && a_target < records.size();
				if (g_probe) {
					// The cubemap's size does not follow the screen.
					if constexpr (std::is_same_v<Properties, RenderTargetProperties>) {
						if (known)
							g_probe->colours[a_target] = { a_properties->width, a_properties->height };
					} else if constexpr (std::is_same_v<Properties, DepthStencilTargetProperties>) {
						if (known)
							g_probe->depths[a_target] = { a_properties->width, a_properties->height };
					}
					return;
				}
				if (known) {
					if (g_declared.load(std::memory_order_acquire))
						RenderGraph::Fatal("engine targets", fmt::format("{} was made again after the set was declared", NameOf(a_target)));
					auto& record = records[a_target];
					record.props = *a_properties;
					record.known = true;
					if constexpr (requires { record.made; })
						record.made = true;
				}
				func(a_renderer, a_target, a_name, a_properties);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		using CreateRenderTarget = CreateTarget<&SetState::colours, &ColourName, RenderTargetProperties>;
		using CreateDepthStencilTarget = CreateTarget<&SetState::depths, &DepthName, DepthStencilTargetProperties>;
		using CreateCubeMapRenderTarget = CreateTarget<&SetState::cubes, &CubeName, CubeMapRenderTargetProperties>;

		// The engine makes the 3D targets inside a frame, when volumetric lighting first renders. The set declared them at setup, so this only checks the
		// engine's arguments and fills the fields.
		struct Create3DRenderTarget
		{
			static void thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_target, const char* a_name, std::uint32_t a_width, std::uint32_t a_height,
				std::uint32_t a_depth, std::int32_t a_usage, std::uint32_t a_format)
			{
				// Dynamic and staging variants are CPU-visible, which an exported image is not.
				if (a_target >= kVolumeSlots || a_usage != D3D11_USAGE_DEFAULT || !g_declared.load(std::memory_order_acquire)) {
					func(a_renderer, a_target, a_name, a_width, a_height, a_depth, a_usage, a_format);
					return;
				}
				auto& record = Set().volumes[a_target];
				const auto name = VolumeName(a_target);
				const Shape asked{ a_width, a_height, a_depth, 1, static_cast<DXGI_FORMAT>(a_format), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, false,
					false, true };
				if (!record.known) {
					if (!UnbackedVolume(a_target))
						RenderGraph::Fatal("engine targets", fmt::format("the engine made the 3D target {} ({}x{}x{}, format {}), which the set did not declare{}", name, a_width, a_height, a_depth,
																 a_format, a_target == kNoiseVolume ? " (the noise volume's INI size iVolumetricLightingNoiseTexture*:Display was not readable at setup)" : ""));
					MakeUnbackedVolume(a_target, asked);
					logger::info("[ORG] engine target set: {} has no memory ({}x{}x{}): {}", name, a_width, a_height, a_depth, kUnbackedVolume);
				} else if (!(record.shape == asked) && UnbackedVolume(a_target)) {
					// A new volumetric lighting quality makes the volume again at another size. It has no memory, so its handles stay.
					logger::info("[ORG] engine target set: {} made again at {}x{}x{}; it has no memory, so its handles stay", name, a_width, a_height, a_depth);
				} else if (!(record.shape == asked)) {
					RenderGraph::Fatal("engine targets", fmt::format("the engine made the 3D target {} as {}x{}x{} format {}, but it is declared as {}x{}x{} format {}", name, a_width, a_height, a_depth,
															 a_format, record.shape.width, record.shape.height, record.shape.depthOrSlices, static_cast<std::uint32_t>(record.shape.format)));
				}
				FillVolume(a_target);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		logger::info("[ORG] engine target set: hooking the render target creation functions");
		stl::detour_thunk<CreateRenderTarget>(REL::RelocationID(75467, 77253));
		stl::detour_thunk<CreateDepthStencilTarget>(REL::RelocationID(75469, 77255));
		stl::detour_thunk<Create3DRenderTarget>(REL::RelocationID(75470, 77256));
		stl::detour_thunk<CreateCubeMapRenderTarget>(REL::RelocationID(75471, 77257));
	}
}
