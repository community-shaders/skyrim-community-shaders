/**
* @brief The engine target set's state and the engine's fields it reads and writes, the targets' names, and the queries
* (EngineTargetSet.h): Identify, Slot, the adopted shapes and descriptions, and whether a target is unbacked or the engine's own.
* The set's other parts are in EngineTargetShapes.cpp, EngineTargetObjects.cpp, EngineTargetSizes.cpp, EngineTargetDetours.cpp and
* EngineTargetDeclare.cpp.
*/
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Engine/Targets/EngineTargetSetInternal.h"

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

		RE::BSGraphics::Renderer* Renderer() { return CS_ENGINE_READ(Renderer, RecordTime, RE::BSGraphics::Renderer::GetSingleton()); }

		// Indexed past CommonLib's array sizes, since AE has 116 render targets where CommonLib declares 114.
		RE::BSGraphics::RenderTargetData& ColourData(std::uint32_t a_index) { return (&Renderer()->GetRuntimeData().renderTargets[0])[a_index]; }
		RE::BSGraphics::DepthStencilData& DepthData(std::uint32_t a_index) { return (&Renderer()->GetDepthStencilData().depthStencils[0])[a_index]; }

		/**
		* @brief The engine's window keeps its own pointers to the swap chain target's RTV and SRV, and copies them back into
		* kFRAMEBUFFER's field (a movie frame does). They alias the field: after the set's writes they name the field's objects.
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
			if (REX::W32::AsReal(data.RTV) != aliasedRtv) {
				if (data.RTV)
					data.RTV->AddRef();
				if (aliasedRtv)
					aliasedRtv->Release();
				aliasedRtv = REX::W32::AsReal(data.RTV);
			}
			if (REX::W32::AsReal(data.SRV) != aliasedSrv) {
				if (data.SRV)
					data.SRV->AddRef();
				if (aliasedSrv)
					aliasedSrv->Release();
				aliasedSrv = REX::W32::AsReal(data.SRV);
			}
			for (auto& window : Renderer()->GetRuntimeData().renderWindows) {
				if (!window.swapChain || window.swapChainRenderTarget != RE::RENDER_TARGET::kFRAMEBUFFER)
					continue;
				window.renderView = reinterpret_cast<REX::W32::ID3D11RenderTargetView1*>(data.RTV);
				window.resourceView = reinterpret_cast<REX::W32::ID3D11ShaderResourceView1*>(data.SRV);
			}
		}

		RE::BSGraphics::CubemapRenderTargetData& CubeData(std::uint32_t a_index) { return (&Renderer()->GetRendererData().cubemapRenderTargets[0])[a_index]; }
	}

	namespace
	{
		RE::BSGraphics::Texture3DTargetData& VolumeData(std::uint32_t a_index) { return (&Renderer()->GetRendererData().texture3DRenderTargets[0])[a_index]; }
	}

	namespace detail
	{
		VolumeFields& VolumeFieldsOf(std::uint32_t a_index) { return *reinterpret_cast<VolumeFields*>(&VolumeData(a_index)); }
	}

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

	namespace detail
	{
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
			// The enum's names carry no k prefix after "Engine::3D::", as the 3D targets were named before.
			auto name = EnumName<RE::RENDER_TARGET_3D>(a_index, RE::RENDER_TARGETS_3D::kTOTAL, "Volume");
			if (name.size() > 1 && name[0] == 'k')
				name.erase(0, 1);
			return "Engine::3D::" + name;
		}

		bool UnbackedVolume(std::uint32_t a_index) { return a_index == RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION || a_index == RE::RENDER_TARGETS_3D::kVOLUMETRIC_LIGHTING_ACCUMULATION_COPY; }
	}

	bool SetDeclared()
	{
		return g_declared.load(std::memory_order_acquire);
	}

	std::optional<TargetRef> Identify(const ID3D11View* a_view)
	{
		if (!a_view || !g_handles.load(std::memory_order_acquire))
			return std::nullopt;
		const auto& map = Set().identify;
		const auto found = map.find(static_cast<const void*>(a_view));
		return found != map.end() ? std::optional<TargetRef>(found->second) : std::nullopt;
	}

	std::optional<TargetRef> Identify(const ID3D11Resource* a_resource)
	{
		if (!a_resource || !g_handles.load(std::memory_order_acquire))
			return std::nullopt;
		const auto& map = Set().identify;
		const auto found = map.find(static_cast<const void*>(a_resource));
		return found != map.end() ? std::optional<TargetRef>(found->second) : std::nullopt;
	}

	namespace
	{
		FrameAnchors::Texture SlotOf(const std::shared_ptr<org::VersionedTexture>& a_slot, std::string a_name)
		{
			if (!a_slot)
				return {};
			return FrameAnchors::Texture(std::move(a_name), a_slot);
		}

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
				const auto& twin = a_target.kind == Kind::Colour ? record.main : record.copy;
				return twin ? SlotOf(twin->Versioned(), twin->Name()) : FrameAnchors::Texture();
			}
		case Kind::Depth:
			if (a_target.index >= kDepthSlots || !state.depths[a_target.index].main)
				return {};
			return SlotOf(state.depths[a_target.index].main->Versioned(), DepthName(a_target.index));
		case Kind::Cubemap:
			if (a_target.index >= kCubeSlots || !state.cubes[a_target.index].main)
				return {};
			return SlotOf(state.cubes[a_target.index].main->Versioned(), CubeName(a_target.index));
		case Kind::Volume:
			if (a_target.index >= kVolumeSlots)
				return {};
			if (UnbackedVolume(a_target.index))
				return UnbackedUse(a_target);
			if (!state.volumes[a_target.index].main)
				return {};
			return SlotOf(state.volumes[a_target.index].main->Versioned(), VolumeName(a_target.index));
		}
		return {};
	}

	FrameAnchors::Texture FramebufferSlot()
	{
		return Slot(Colour(kFramebuffer));
	}

	ID3D11Texture2D* FramebufferTexture()
	{
		if (!g_handles.load(std::memory_order_acquire))
			return nullptr;
		return Set().colours[kFramebuffer].texture.handle.get();
	}

	DXGI_FORMAT FramebufferFormat()
	{
		return static_cast<DXGI_FORMAT>(g_framebufferFormat.load(std::memory_order_acquire));
	}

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
		const auto* entry = Set().colours[a_target.index].unbacked;
		return entry ? entry->users : "";
	}

	bool EngineOwned(TargetRef a_target)
	{
		if (!g_declared.load(std::memory_order_acquire))
			return false;
		return (a_target.kind == Kind::Colour || a_target.kind == Kind::ColourCopy) && a_target.index < kColourSlots &&
		       Set().colours[a_target.index].mode == Mode::EngineOwned;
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
