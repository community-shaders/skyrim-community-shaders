/**
* @brief The engine target set's formats and descriptions, every target's shape from the recorded properties and the plans, the
* engine's size in BSGraphics::State, and the shape variables the features read.
*/
// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "EnginePorts/Targets/EngineTargetSetInternal.h"
#include "Utils/GameThread.h"

namespace RenderGraph::Engine::Targets
{
	namespace detail
	{
		// --- Formats and descriptions ---

		/** @brief 32-bit float depth, 16-bit with use16BitsDepth, D24S8 with a stencil, which wins. */
		DepthFormats FormatsOf(const DepthStencilTargetProperties& a_props)
		{
			if (a_props.stencil)
				return { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS };
			if (a_props.use16BitsDepth)
				return { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM };
			return { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT };
		}
	}

	namespace
	{
		DXGI_FORMAT WithoutSrgb(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
				return DXGI_FORMAT_B8G8R8X8_UNORM;
			default:
				return a_format;
			}
		}
	}

	namespace detail
	{
		/** @brief The swap chain's format without sRGB: native's declared one, or the guest swap chain's. */
		DXGI_FORMAT SwapChainFormat()
		{
			if (Native::Active())
				return Native::DeclaredBackBufferFormat();
			DXGI_SWAP_CHAIN_DESC desc{};
			if (!globals::d3d::swapChain || FAILED(globals::d3d::swapChain->GetDesc(&desc)))
				RenderGraph::Fatal("engine targets", "the swap chain's format cannot be read, so kFRAMEBUFFER cannot be declared");
			return WithoutSrgb(desc.BufferDesc.Format);
		}

		D3D11_TEXTURE2D_DESC Desc2D(const Shape& a_shape)
		{
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_shape.width;
			desc.Height = a_shape.height;
			desc.MipLevels = a_shape.mips;
			desc.ArraySize = a_shape.depthOrSlices;
			desc.Format = a_shape.format;
			desc.SampleDesc = { 1, 0 };
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = a_shape.bindFlags;
			desc.MiscFlags = a_shape.cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0u;
			return desc;
		}

		D3D11_TEXTURE3D_DESC Desc3D(const Shape& a_shape)
		{
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = a_shape.width;
			desc.Height = a_shape.height;
			desc.Depth = a_shape.depthOrSlices;
			desc.MipLevels = a_shape.mips;
			desc.Format = a_shape.format;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = a_shape.bindFlags;
			return desc;
		}

		Shape CopyShape(const Shape& a_colour, DXGI_FORMAT a_copyFormat)
		{
			auto shape = a_colour;
			shape.format = a_copyFormat;
			shape.bindFlags = D3D11_BIND_SHADER_RESOURCE;
			shape.copy = false;
			return shape;
		}
	}

	namespace
	{
		/** @brief The engine's properties with the plan on top. Only the extent may change between sets. */
		Shape ColourShape(std::uint32_t a_index, const SetState& a_state, const Extent2D& a_display)
		{
			const auto& record = a_state.colours[a_index];
			if (!record.known)
				return {};
			const auto& props = record.props;
			Shape shape{ props.width, props.height, 1, 1, static_cast<DXGI_FORMAT>(props.format.underlying()),
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | (props.supportUnorderedAccess ? static_cast<std::uint32_t>(D3D11_BIND_UNORDERED_ACCESS) : 0u),
				props.copyable, false, false };
			// Native mode declares the camera depth with a fixed mip count (kNativeCameraZLevels), and its mip views follow its extent.
			if (Native::Active() && (a_index == kSaoCameraZ || (a_index >= kSaoMipFirst && a_index < kSaoMipFirst + kSaoMipCount))) {
				const auto& camera = a_state.colours[kSaoCameraZ].props;
				const auto extent = NativeCameraZExtent(camera.width, camera.height);
				const auto level = a_index == kSaoCameraZ ? 0u : a_index - kSaoMipFirst;
				shape.width = (std::max)(extent[0] >> level, 1u);
				shape.height = (std::max)(extent[1] >> level, 1u);
				if (a_index == kSaoCameraZ)
					shape.mips = kNativeCameraZLevels;
				return shape;
			}
			if (a_index == kFramebuffer) {
				// The scene back buffer, which present copies into the swap chain.
				shape.width = a_display.width;
				shape.height = a_display.height;
				shape.format = static_cast<DXGI_FORMAT>(g_framebufferFormat.load(std::memory_order_acquire));
				shape.bindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
				shape.copy = false;
				return shape;
			}
			const auto& plan = a_state.plans[a_index];
			if (!plan)
				return shape;
			if (plan->format != DXGI_FORMAT_UNKNOWN)
				shape.format = plan->format;
			if (plan->bindFlags)
				shape.bindFlags = plan->bindFlags;
			if (const auto& main = a_state.colours[kMain]; plan->mainSize && main.known) {
				shape.width = main.props.width;
				shape.height = main.props.height;
			}
			if (plan->dropCopy)
				shape.copy = false;
			return shape;
		}

		Shape DepthShape(const DepthRecord& a_record)
		{
			if (!a_record.known)
				return {};
			const auto& props = a_record.props;
			return { props.width, props.height, props.arraySize, 1, FormatsOf(props).texture, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, false, false, false };
		}

		Shape CubeShape(const CubeRecord& a_record)
		{
			if (!a_record.known)
				return {};
			const auto& props = a_record.props;
			return { props.width, props.height, 6, 1, static_cast<DXGI_FORMAT>(props.format.underlying()), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
				false, true, false };
		}
	}

	namespace detail
	{
		/** @brief Every target's shape from the recorded properties and the plans. */
		ShapeTable BuildTable(const Extent2D& a_display)
		{
			auto& state = Set();
			ShapeTable table;
			for (std::uint32_t i = 0; i < kColourSlots; ++i)
				table.colours[i] = ColourShape(i, state, a_display);
			for (std::uint32_t i = 0; i < kDepthSlots; ++i)
				table.depths[i] = DepthShape(state.depths[i]);
			for (std::uint32_t i = 0; i < kCubeSlots; ++i)
				table.cubes[i] = CubeShape(state.cubes[i]);
			for (std::uint32_t i = 0; i < kVolumeSlots; ++i)
				table.volumes[i] = state.volumes[i].shape;
			return table;
		}

		Extent2D ScreenSize()
		{
			const auto* state = CS_ENGINE_READ(GraphicsState, RecordTime, RE::BSGraphics::State::GetSingleton());
			return state ? Extent2D{ state->screenWidth, state->screenHeight } : Extent2D{};
		}

		EngineSize ReadEngineSize()
		{
			EngineSize size;
			if (const auto* state = CS_ENGINE_READ(GraphicsState, RecordTime, RE::BSGraphics::State::GetSingleton())) {
				size.width = state->screenWidth;
				size.height = state->screenHeight;
				size.viewport[0] = state->frameBufferViewport[0];
				size.viewport[1] = state->frameBufferViewport[1];
			}
			return size;
		}

		void WriteEngineSize(const EngineSize& a_size)
		{
			if (auto* state = CS_ENGINE_READ(GraphicsState, RecordTime, RE::BSGraphics::State::GetSingleton())) {
				state->screenWidth = a_size.width;
				state->screenHeight = a_size.height;
				state->frameBufferViewport[0] = a_size.viewport[0];
				state->frameBufferViewport[1] = a_size.viewport[1];
			}
		}

		/**
		* @brief Native, game thread: the engine's screen size after a resize, and the menu cursor's bounds with it. The engine sets the
		* bounds from the screen size only at startup and when the map opens or closes, so after a resize the cursor would keep the old size
		* while menus opened since lay out at the new one. As MapMenu does, the bounds become the screen; the
		* position and the cursor's speed (in proportion to the bounds' width) scale with them, and MenuCursor::SetPosition (SE 80430,
		* AE 82542) tells the movies.
		*/
		void WriteGameScreenSize(const EngineSize& a_size)
		{
			GameThread::ExpectWritable("the engine's screen size after a resize");
			WriteEngineSize(a_size);
			auto* cursor = RE::MenuCursor::GetSingleton();
			if (!cursor || !a_size.width || !a_size.height)
				return;
			auto& data = cursor->GetRuntimeData();
			const float oldWidth = data.screenWidthX - data.safeZoneX, oldHeight = data.screenWidthY - data.safeZoneY;
			if (oldWidth <= 0.0f || oldHeight <= 0.0f)
				return;
			const float width = static_cast<float>(a_size.width), height = static_cast<float>(a_size.height);
			const float x = (data.cursorPosX - data.safeZoneX) / oldWidth * width, y = (data.cursorPosY - data.safeZoneY) / oldHeight * height;
			data.defaultMouseSpeed *= width / oldWidth;  // MenuCursor + 0x28, which SetBounds makes from the bounds' width
			data.safeZoneX = 0.0f;
			data.safeZoneY = 0.0f;
			data.screenWidthX = width;
			data.screenWidthY = height;
			using SetPosition = void (*)(RE::MenuCursor*, float, float);
			static REL::Relocation<SetPosition> setPosition{ REL::RelocationID(80430, 82542) };
			setPosition(cursor, x, y);
		}

		/** @brief The shape variables the features read, from the table. */
		void RaiseShapeVariables(const ShapeTable& a_table, const Extent2D& a_display)
		{
			namespace Vars = Frame::Vars;
			Vars::Set(Vars::EngineTargetRecordedShapes(), a_table, kWriter);
			Vars::Set(Vars::DisplaySize(), a_display, kWriter);
			const auto shadow = [](const Shape& a_shape) {
				return Vars::ShadowMapShape{ { a_shape.width, a_shape.height }, static_cast<std::uint32_t>(a_shape.format), a_shape.depthOrSlices };
			};
			if (const auto& shape = a_table.depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS]; shape.width)
				Vars::Set(Vars::EngineShadowMap(), shadow(shape), kWriter);
			if (const auto& shape = a_table.depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM]; shape.width)
				Vars::Set(Vars::ShadowCascades(), shadow(shape), kWriter);
			if (const auto& shape = a_table.cubes[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS]; shape.width)
				Vars::Set(Vars::ReflectionCubemap(), { shape.width }, kWriter);
		}

		/** @brief Without the set (D3D11 mode, or the first set before the graph): the variables from the engine's fields. */
		void RaiseFromFields()
		{
			namespace Vars = Frame::Vars;
			Vars::Set(Vars::DisplaySize(), ScreenSize(), kWriter);
			auto* renderer = Renderer();
			if (!renderer)
				return;
			D3D11_TEXTURE2D_DESC desc{};
			if (auto* shadows = REX::W32::AsReal(DepthData(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS)).texture)) {
				shadows->GetDesc(&desc);
				Vars::Set(Vars::EngineShadowMap(), { { desc.Width, desc.Height }, static_cast<std::uint32_t>(desc.Format), desc.ArraySize }, kWriter);
			}
			if (auto* cascades = REX::W32::AsReal(DepthData(static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM)).texture)) {
				cascades->GetDesc(&desc);
				Vars::Set(Vars::ShadowCascades(), { { desc.Width, desc.Height }, static_cast<std::uint32_t>(desc.Format), desc.ArraySize }, kWriter);
			}
			if (auto* cube = REX::W32::AsReal(CubeData(static_cast<std::uint32_t>(RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS)).texture)) {
				cube->GetDesc(&desc);
				Vars::Set(Vars::ReflectionCubemap(), { desc.Width }, kWriter);
			}
		}
	}
}
