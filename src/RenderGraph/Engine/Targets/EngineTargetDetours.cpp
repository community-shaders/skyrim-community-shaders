/**
* @brief The engine's side of the set (EngineTargets.h): the four create detours and their install, and the set's begin and end.
*/
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Engine/Targets/EngineTargetSetInternal.h"

#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"

namespace RenderGraph::Engine::Targets
{
	namespace
	{
		// --- The create detours ---

		/** @brief Whether two properties differ in their extent at most. */
		bool SameButExtent(const RenderTargetProperties& a_left, const RenderTargetProperties& a_right)
		{
			return a_left.format == a_right.format && a_left.copyable == a_right.copyable && a_left.supportUnorderedAccess == a_right.supportUnorderedAccess &&
			       a_left.allowMipGeneration == a_right.allowMipGeneration && a_left.mipLevel == a_right.mipLevel && a_left.textureTarget == a_right.textureTarget;
		}
	}

	namespace detail
	{
		/** @brief Why a later set's target the first set never made cannot be declared now. */
		std::string LaterSetTarget(const std::string& a_name)
		{
			return fmt::format("the engine made {} at a later set, which its first set did not make, so it has no declaration", a_name);
		}

		void CheckDepthSlices(std::uint32_t a_index, std::uint32_t a_slices)
		{
			if (a_slices == 0 || a_slices > kMaxDepthSlices)
				RenderGraph::Fatal("engine targets", fmt::format("{} has {} slices; the set takes 1 to {}", DepthName(a_index), a_slices, kMaxDepthSlices));
		}
	}

	namespace
	{
		/** @brief A create outside a set after DeclareSet raises the shapes at once. */
		void RaiseOutsideSet()
		{
			auto& state = Set();
			if (state.inSet)
				return;
			const auto display = Frame::Vars::Written(Frame::Vars::DisplaySize());
			RaiseShapeVariables(BuildTable(display), display);
		}

		struct CreateRenderTarget
		{
			static void thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_target, const char* a_name, RenderTargetProperties* a_properties)
			{
				if (g_probe) {
					if (a_properties && a_target < kColourSlots)
						g_probe->colours[a_target] = { a_properties->width, a_properties->height };
					return;
				}
				if (!a_properties || a_target >= kColourSlots) {
					func(a_renderer, a_target, a_name, a_properties);
					return;
				}
				auto& record = Set().colours[a_target];
				if (!g_declared.load(std::memory_order_acquire)) {
					// The first set, made with D3D11 before the graph exists. DeclareSet takes it over.
					record.props = *a_properties;
					record.known = true;
					record.made = true;
					func(a_renderer, a_target, a_name, a_properties);
					return;
				}
				if (record.mode == Mode::Unknown)
					RenderGraph::Fatal("engine targets", LaterSetTarget(ColourName(a_target)));
				record.made = true;
				if (record.mode == Mode::EngineOwned) {
					record.props = *a_properties;
					func(a_renderer, a_target, a_name, a_properties);
					return;
				}
				// A declared target keeps the first set's format and flags; only its extent follows the screen, as at a native resize.
				// The luminance chain's targets change roles with its length (a 1x1 adaptation target becomes a 2x2 step).
				if (!SameButExtent(record.props, *a_properties))
					logger::info("[ORG] engine target set: the engine made {} at {}x{} with format {} (UAV {}, copyable {}) at a later set; it keeps the "
								 "first set's format {} (UAV {}, copyable {})",
						ColourName(a_target), a_properties->width, a_properties->height, a_properties->format.underlying(),
						a_properties->supportUnorderedAccess, a_properties->copyable, record.props.format.underlying(), record.props.supportUnorderedAccess,
						record.props.copyable);
				// A side the engine divided to 0 (a client a few pixels tall) is 1: a declared target is made with CS's resources, which
				// need a size. Native resizes size it the same way (SizesFor).
				record.props.width = (std::max)(a_properties->width, 1u);
				record.props.height = (std::max)(a_properties->height, 1u);
				auto& data = ColourData(a_target);
				const auto name = ColourName(a_target);
				if (record.mode != Mode::MipView) {
					RefillField(data.texture, record.texture, name);
					RefillField(data.textureCopy, record.textureCopy, name);
					RefillField(data.SRVCopy, record.srvCopy, name);
				}
				RefillField(data.RTV, record.rtv, name);
				RefillField(data.SRV, record.srv, name);
				RefillField(data.UAV, record.uav, name);
				RaiseOutsideSet();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct CreateDepthStencilTarget
		{
			static void thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_target, const char* a_name, DepthStencilTargetProperties* a_properties)
			{
				if (g_probe) {
					if (a_properties && a_target < kDepthSlots)
						g_probe->depths[a_target] = { a_properties->width, a_properties->height };
					return;
				}
				if (!a_properties || a_target >= kDepthSlots) {
					func(a_renderer, a_target, a_name, a_properties);
					return;
				}
				auto& record = Set().depths[a_target];
				if (!g_declared.load(std::memory_order_acquire)) {
					record.props = *a_properties;
					record.known = true;
					func(a_renderer, a_target, a_name, a_properties);
					return;
				}
				if (!record.main)
					RenderGraph::Fatal("engine targets", LaterSetTarget(DepthName(a_target)));
				CheckDepthSlices(a_target, a_properties->arraySize);
				record.props = *a_properties;
				auto& data = DepthData(a_target);
				const auto name = DepthName(a_target);
				RefillField(data.texture, record.texture, name);
				for (std::uint32_t slice = 0; slice < kMaxDepthSlices; ++slice) {
					RefillField(data.views[slice], record.views[slice], name);
					RefillField(data.readOnlyViews[slice], record.readOnlyViews[slice], name);
				}
				RefillField(data.depthSRV, record.depthSrv, name);
				RefillField(data.stencilSRV, record.stencilSrv, name);
				RaiseOutsideSet();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct CreateCubeMapRenderTarget
		{
			static void thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_target, const char* a_name, CubeMapRenderTargetProperties* a_properties)
			{
				// The cubemap's size does not follow the screen.
				if (g_probe)
					return;
				if (!a_properties || a_target >= kCubeSlots) {
					func(a_renderer, a_target, a_name, a_properties);
					return;
				}
				auto& record = Set().cubes[a_target];
				if (!g_declared.load(std::memory_order_acquire)) {
					record.props = *a_properties;
					record.known = true;
					func(a_renderer, a_target, a_name, a_properties);
					return;
				}
				if (!record.main)
					RenderGraph::Fatal("engine targets", LaterSetTarget(CubeName(a_target)));
				record.props = *a_properties;
				auto& data = CubeData(a_target);
				const auto name = CubeName(a_target);
				RefillField(data.texture, record.texture, name);
				for (std::uint32_t face = 0; face < 6; ++face)
					RefillField(data.cubeSideRTV[face], record.faces[face], name);
				RefillField(data.SRV, record.srv, name);
				RaiseOutsideSet();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// 3D targets are made when volumetric lighting first renders, inside a frame. The set declared them at setup, so this
		// only checks the engine's arguments and fills the fields.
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
					// A new volumetric lighting quality makes the volume again at another size. It has no memory and nothing draws
					// through it (the port's VolumetricLighting::Volume follows the setting), so its handles stay.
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
		if (!Engine::GraphMode())
			return;
		logger::info("[ORG] engine target set: hooking the render target creation functions");
		stl::detour_thunk<CreateRenderTarget>(REL::RelocationID(75467, 77253));
		stl::detour_thunk<CreateDepthStencilTarget>(REL::RelocationID(75469, 77255));
		stl::detour_thunk<Create3DRenderTarget>(REL::RelocationID(75470, 77256));
		stl::detour_thunk<CreateCubeMapRenderTarget>(REL::RelocationID(75471, 77257));
	}

	void BeginSet()
	{
		Set().inSet = true;
		// Native mode, a later set: the engine took its size from GetBuffer's description (CreateSwapChainViews), which is
		// kFRAMEBUFFER's adopted one. The swap chain's new size goes in its place, so the engine asks for its targets at that size.
		if (!g_declared.load(std::memory_order_acquire) || !Native::Active())
			return;
		std::uint32_t width = 0, height = 0;
		if (!Native::EngineSwapChainExtent(width, height))
			return;
		EngineSize size;
		size.width = width;
		size.height = height;
		size.viewport[0] = width;
		size.viewport[1] = height;
		WriteEngineSize(size);
	}

	void EndSet()
	{
		auto& state = Set();
		state.inSet = false;
		if (!g_declared.load(std::memory_order_acquire)) {
			// The first set, or D3D11 mode: the variables from the engine's own fields. DeclareSet writes the table.
			RaiseFromFields();
			return;
		}
		// The engine released the fields of targets it never makes again (Deferred's planned ones), and made kFRAMEBUFFER's from
		// the swap chain. They get the set's handles back.
		auto& framebuffer = ColourData(kFramebuffer);
		const auto& framebufferRecord = state.colours[kFramebuffer];
		if (REX::W32::AsReal(framebuffer.texture) != framebufferRecord.texture.handle.get())
			ReleaseField(framebuffer.texture);
		if (REX::W32::AsReal(framebuffer.RTV) != framebufferRecord.rtv.handle.get())
			ReleaseField(framebuffer.RTV);
		if (REX::W32::AsReal(framebuffer.SRV) != framebufferRecord.srv.handle.get())
			ReleaseField(framebuffer.SRV);
		for (std::uint32_t i = 0; i < kColourSlots; ++i) {
			const auto& record = state.colours[i];
			if (record.mode != Mode::Backed && record.mode != Mode::Unbacked && record.mode != Mode::MipView)
				continue;
			auto& data = ColourData(i);
			const auto name = ColourName(i);
			if (record.mode != Mode::MipView) {
				RefillField(data.texture, record.texture, name);
				RefillField(data.textureCopy, record.textureCopy, name);
				RefillField(data.SRVCopy, record.srvCopy, name);
			}
			RefillField(data.RTV, record.rtv, name);
			RefillField(data.SRV, record.srv, name);
			RefillField(data.UAV, record.uav, name);
		}
		AliasWindowViews();
		// The engine wrote its new size. It keeps drawing at the size of the targets it has until the revision is adopted.
		state.wanted = ReadEngineSize();
		WriteEngineSize(state.adoptedSize);
		const Extent2D display{ state.wanted.width, state.wanted.height };
		RaiseShapeVariables(BuildTable(display), display);
		ImageSpace::OnTargetsResized();
		logger::info("[ORG] engine target set: the engine made its targets again at {}x{}; the next revision brings them", display.width, display.height);
	}

	bool OwnsSets()
	{
		return g_declared.load(std::memory_order_acquire);
	}
}
