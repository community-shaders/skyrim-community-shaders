/** @brief The engine target set's state, the engine's fields, the targets' names, and the queries. */
#include "EnginePorts/Targets/EngineTargetSetInternal.h"

namespace RenderGraph::Engine::Targets
{
	namespace detail
	{
		SetState& Set()
		{
			// Never destroyed: the engine may release fields during process teardown.
			static auto* s_state = new SetState;
			return *s_state;
		}

		std::atomic<bool> g_declared{ false };
		std::atomic<bool> g_handles{ false };
		std::atomic<std::uint32_t> g_framebufferFormat{ DXGI_FORMAT_UNKNOWN };

		RE::BSGraphics::Renderer* Renderer() { return CS_ENGINE_READ(Renderer, RE::BSGraphics::Renderer::GetSingleton()); }

		// Indexed past CommonLib's array sizes: AE has 116 render targets where CommonLib declares 114.
		RE::BSGraphics::RenderTargetData& ColourData(std::uint32_t a_index) { return (&Renderer()->GetRuntimeData().renderTargets[0])[a_index]; }
		RE::BSGraphics::DepthStencilData& DepthData(std::uint32_t a_index) { return (&Renderer()->GetDepthStencilData().depthStencils[0])[a_index]; }

		/**
		 * @brief The engine's window keeps its own pointers to the swap chain target's RTV and SRV and copies them back into kFRAMEBUFFER's field (a movie
		 * frame does), so they must name what the field holds.
		 */
		void AliasWindowViews()
		{
			// The window holds a reference of its own, so the engine's release of it at a resize leaves the field's.
			static ID3D11RenderTargetView* aliasedRtv = nullptr;
			static ID3D11ShaderResourceView* aliasedSrv = nullptr;
			auto& data = ColourData(kFramebuffer);
			// A window whose views the engine changed (a resize) took our references with it.
			for (const auto& window : Renderer()->GetRuntimeData().renderWindows) {
				if (!window.swapChain || window.swapChainRenderTarget != RE::RENDER_TARGET::kFRAMEBUFFER)
					continue;
				if (reinterpret_cast<void*>(window.renderView) != aliasedRtv)
					aliasedRtv = nullptr;
				if (reinterpret_cast<void*>(window.resourceView) != aliasedSrv)
					aliasedSrv = nullptr;
			}
			const auto follow = [](auto*& a_alias, auto* a_view) {
				if (a_view == a_alias)
					return;
				if (a_view)
					a_view->AddRef();
				if (a_alias)
					a_alias->Release();
				a_alias = a_view;
			};
			follow(aliasedRtv, REX::W32::AsReal(data.RTV));
			follow(aliasedSrv, REX::W32::AsReal(data.SRV));
			for (auto& window : Renderer()->GetRuntimeData().renderWindows) {
				if (!window.swapChain || window.swapChainRenderTarget != RE::RENDER_TARGET::kFRAMEBUFFER)
					continue;
				window.renderView = reinterpret_cast<REX::W32::ID3D11RenderTargetView1*>(data.RTV);
				window.resourceView = reinterpret_cast<REX::W32::ID3D11ShaderResourceView1*>(data.SRV);
			}
		}

		RE::BSGraphics::CubemapRenderTargetData& CubeData(std::uint32_t a_index) { return (&Renderer()->GetRendererData().cubemapRenderTargets[0])[a_index]; }
		VolumeFields& VolumeFieldsOf(std::uint32_t a_index) { return *reinterpret_cast<VolumeFields*>(&Renderer()->GetRendererData().texture3DRenderTargets[0] + a_index); }

		namespace
		{
			template <class E>
			std::string EnumName(std::uint32_t a_index, std::uint32_t a_count, const char* a_fallback)
			{
				if (a_index < a_count)
					if (const auto name = magic_enum::enum_name(static_cast<E>(a_index)); !name.empty())
						return std::string(name);
				return fmt::format("{}{}", a_fallback, a_index);
			}
		}

		std::string ColourName(std::uint32_t a_index) { return "Engine::" + EnumName<RE::RENDER_TARGET>(a_index, RE::RENDER_TARGET::kTOTAL, "Target"); }
		std::string DepthName(std::uint32_t a_index)
		{
			return "Engine::Depth::" + EnumName<RE::RENDER_TARGET_DEPTHSTENCIL>(a_index, RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL, "DepthStencil");
		}
		std::string CubeName(std::uint32_t a_index)
		{
			return "Engine::Cubemap::" + EnumName<RE::RENDER_TARGET_CUBEMAP>(a_index, RE::RENDER_TARGETS_CUBEMAP::kTOTAL, "Cubemap");
		}
		std::string VolumeName(std::uint32_t a_index)
		{
			// "Engine::3D::" takes the names without their k.
			auto name = EnumName<RE::RENDER_TARGET_3D>(a_index, RE::RENDER_TARGETS_3D::kTOTAL, "Volume");
			if (name.size() > 1 && name[0] == 'k')
				name.erase(0, 1);
			return "Engine::3D::" + name;
		}

		bool UnbackedVolume(std::uint32_t a_index) { return a_index == RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION || a_index == RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION_COPY; }
	}

	bool SetDeclared() { return g_declared.load(std::memory_order_acquire); }

	namespace
	{
		std::optional<TargetRef> Find(const void* a_handle)
		{
			if (!a_handle || !g_handles.load(std::memory_order_acquire))
				return std::nullopt;
			const auto& map = Set().identify;
			const auto found = map.find(a_handle);
			return found != map.end() ? std::optional<TargetRef>(found->second) : std::nullopt;
		}
	}

	std::optional<TargetRef> Identify(const ID3D11View* a_view) { return Find(a_view); }
	std::optional<TargetRef> Identify(const ID3D11Resource* a_resource) { return Find(a_resource); }

	namespace
	{
		FrameAnchors::Texture UnbackedUse(TargetRef a_target)
		{
			const auto name = Name(a_target);
			Frame::Driver::NoteUnbackedUse(name, fmt::format("a graph import of {}, an engine target with no memory ({}); the reader gets no texture", name,
													 UnbackedReason(a_target)));
			return {};
		}
	}

	FrameAnchors::Texture Slot(TargetRef a_target)
	{
		if (!g_declared.load(std::memory_order_acquire))
			return {};
		auto& state = Set();
		switch (a_target.kind) {
		case Kind::Colour:
		case Kind::ColourCopy:
			{
				if (a_target.index >= kColourSlots)
					return {};
				std::uint32_t index = a_target.index;
				if (state.colours[index].mode == Mode::MipView)
					index = state.colours[index].props.textureTarget;
				const auto& record = state.colours[index];
				if (record.mode == Mode::Unbacked)
					return UnbackedUse(a_target);
				if (record.mode != Mode::Backed)
					return {};
				return SlotOf(a_target.kind == Kind::Colour ? record.main : record.copy);
			}
		case Kind::Depth:
			return a_target.index < kDepthSlots ? SlotOf(state.depths[a_target.index].main) : FrameAnchors::Texture{};
		case Kind::Cubemap:
			return a_target.index < kCubeSlots ? SlotOf(state.cubes[a_target.index].main) : FrameAnchors::Texture{};
		case Kind::Volume:
			if (a_target.index >= kVolumeSlots)
				return {};
			if (UnbackedVolume(a_target.index))
				return UnbackedUse(a_target);
			return SlotOf(state.volumes[a_target.index].main);
		}
		return {};
	}

	FrameAnchors::Texture FramebufferSlot() { return Slot(Colour(kFramebuffer)); }

	DXGI_FORMAT FramebufferFormat() { return static_cast<DXGI_FORMAT>(g_framebufferFormat.load(std::memory_order_acquire)); }

	Shape AdoptedShape(TargetRef a_target)
	{
		if (!g_declared.load(std::memory_order_acquire))
			return {};
		const auto& state = Set();
		switch (a_target.kind) {
		case Kind::Colour:
			return a_target.index < kColourSlots ? state.adopted.colours[a_target.index] : Shape{};
		case Kind::ColourCopy:
			if (a_target.index >= kColourSlots || !state.adopted.colours[a_target.index].copy)
				return {};
			return CopyShape(state.adopted.colours[a_target.index], state.colours[a_target.index].copyFormat);
		case Kind::Depth:
			return a_target.index < kDepthSlots ? state.adopted.depths[a_target.index] : Shape{};
		case Kind::Cubemap:
			return a_target.index < kCubeSlots ? state.adopted.cubes[a_target.index] : Shape{};
		case Kind::Volume:
			return a_target.index < kVolumeSlots ? state.volumes[a_target.index].shape : Shape{};
		}
		return {};
	}

	D3D11_TEXTURE2D_DESC Desc(TargetRef a_target)
	{
		if (a_target.kind == Kind::Volume)
			return {};
		const auto shape = AdoptedShape(a_target);
		return shape.width ? Desc2D(shape) : D3D11_TEXTURE2D_DESC{};
	}

	DXGI_FORMAT ViewFormat(TargetRef a_target)
	{
		const auto shape = AdoptedShape(a_target);
		if (!shape.width)
			return DXGI_FORMAT_UNKNOWN;
		if (a_target.kind != Kind::Depth)
			return shape.format;
		const auto formats = DxgiFormats::DepthFormatsOf(shape.format);
		switch (a_target.view) {
		case View::Dsv:
		case View::ReadOnlyDsv:
			return formats.dsv;
		case View::Srv:
			return formats.srv;
		case View::StencilSrv:
			return formats.stencilSrv;
		default:
			return shape.format;
		}
	}

	bool Unbacked(TargetRef a_target)
	{
		if (!g_declared.load(std::memory_order_acquire))
			return false;
		if (a_target.kind == Kind::Volume)
			return UnbackedVolume(a_target.index);
		if ((a_target.kind == Kind::Colour || a_target.kind == Kind::ColourCopy) && a_target.index < kColourSlots)
			return Set().colours[a_target.index].mode == Mode::Unbacked;
		return false;
	}

	std::string_view UnbackedReason(TargetRef a_target)
	{
		if (!Unbacked(a_target))
			return "";
		if (a_target.kind == Kind::Volume)
			return kUnbackedVolume;
		return Set().colours[a_target.index].unbacked->users;
	}

	std::string Name(TargetRef a_target)
	{
		switch (a_target.kind) {
		case Kind::Colour:
			return ColourName(a_target.index);
		case Kind::ColourCopy:
			return ColourName(a_target.index) + " Copy";
		case Kind::Depth:
			return DepthName(a_target.index);
		case Kind::Cubemap:
			return CubeName(a_target.index);
		case Kind::Volume:
			return VolumeName(a_target.index);
		}
		return {};
	}
}
