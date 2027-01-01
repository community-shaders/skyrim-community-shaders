/** @brief Every target's description and shape, the engine's size in BSGraphics::State, and the shape variables. */
#include "EnginePorts/Targets/EngineTargetSetInternal.h"

namespace RenderGraph::Engine::Targets
{
	namespace detail
	{
		/** @brief A stencil means D24S8. */
		DxgiFormats::DepthFormats FormatsOf(const DepthStencilTargetProperties& a_props)
		{
			return DxgiFormats::DepthFormatsOf(a_props.stencil ? DXGI_FORMAT_R24G8_TYPELESS : a_props.use16BitsDepth ? DXGI_FORMAT_R16_TYPELESS :
																													   DXGI_FORMAT_R32_TYPELESS);
		}

		D3D11_TEXTURE2D_DESC Desc2D(const Shape& a_shape)
		{
			return {
				.Width = a_shape.width,
				.Height = a_shape.height,
				.MipLevels = a_shape.mips,
				.ArraySize = a_shape.depthOrSlices,
				.Format = a_shape.format,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = a_shape.bindFlags,
				.MiscFlags = a_shape.cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0u,
			};
		}

		D3D11_TEXTURE3D_DESC Desc3D(const Shape& a_shape)
		{
			return {
				.Width = a_shape.width,
				.Height = a_shape.height,
				.Depth = a_shape.depthOrSlices,
				.MipLevels = a_shape.mips,
				.Format = a_shape.format,
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = a_shape.bindFlags,
			};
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
		/** @brief The engine's properties with the plan on top. */
		Shape ColourShape(std::uint32_t a_index, const SetState& a_state, const Extent2D& a_display)
		{
			const auto& record = a_state.colours[a_index];
			if (!record.known)
				return {};
			const auto& props = record.props;
			Shape shape{ props.width, props.height, 1, 1, static_cast<DXGI_FORMAT>(props.format.underlying()),
				D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | (props.supportUnorderedAccess ? static_cast<std::uint32_t>(D3D11_BIND_UNORDERED_ACCESS) : 0u),
				props.copyable, false, false };
			// Declared with a fixed mip count (kNativeCameraZLevels). Its mip views follow its extent.
			if (a_index == kSaoCameraZ || (a_index >= kSaoMipFirst && a_index < kSaoMipFirst + kSaoMipCount)) {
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
			return { props.width, props.height, props.arraySize, 1, FormatsOf(props).image, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, false, false, false };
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
			const auto* state = CS_ENGINE_READ(GraphicsState, RE::BSGraphics::State::GetSingleton());
			return state ? Extent2D{ state->screenWidth, state->screenHeight } : Extent2D{};
		}

		EngineSize ReadEngineSize()
		{
			const auto* state = CS_ENGINE_READ(GraphicsState, RE::BSGraphics::State::GetSingleton());
			return state ? EngineSize{ state->screenWidth, state->screenHeight, { state->frameBufferViewport[0], state->frameBufferViewport[1] } } : EngineSize{};
		}

		/**
		 * @brief Game thread: the engine's screen size after a resize, and the menu cursor's bounds with it, which the engine sets only at startup and when
		 * the map opens or closes. As MapMenu does, the bounds become the screen. The position and speed scale with them.
		 */
		void WriteGameScreenSize(const EngineSize& a_size)
		{
			if (auto* state = CS_ENGINE_READ(GraphicsState, RE::BSGraphics::State::GetSingleton())) {
				state->screenWidth = a_size.width;
				state->screenHeight = a_size.height;
				state->frameBufferViewport[0] = a_size.viewport[0];
				state->frameBufferViewport[1] = a_size.viewport[1];
			}
			auto* cursor = RE::MenuCursor::GetSingleton();
			if (!cursor || !a_size.width || !a_size.height)
				return;
			auto& data = cursor->GetRuntimeData();
			const float oldWidth = data.screenWidthX - data.safeZoneX, oldHeight = data.screenWidthY - data.safeZoneY;
			if (oldWidth <= 0.0f || oldHeight <= 0.0f)
				return;
			const float width = static_cast<float>(a_size.width), height = static_cast<float>(a_size.height);
			const float x = (data.cursorPosX - data.safeZoneX) / oldWidth * width, y = (data.cursorPosY - data.safeZoneY) / oldHeight * height;
			data.defaultMouseSpeed *= width / oldWidth;  // SetBounds makes it from the bounds' width
			data.safeZoneX = 0.0f;
			data.safeZoneY = 0.0f;
			data.screenWidthX = width;
			data.screenWidthY = height;
			using SetPosition = void (*)(RE::MenuCursor*, float, float);
			static REL::Relocation<SetPosition> setPosition{ REL::RelocationID(80430, 82542) };
			setPosition(cursor, x, y);
		}

		void RaiseMapVariables(const ShapeTable& a_table, const Extent2D& a_display)
		{
			namespace Vars = Frame::Vars;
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

		void RaiseShapeVariables(const ShapeTable& a_table, const Extent2D& a_display)
		{
			Frame::Vars::Set(Frame::Vars::EngineTargetRecordedShapes(), a_table, kWriter);
			RaiseMapVariables(a_table, a_display);
		}
	}

	void OnEngineSet()
	{
		const auto display = ScreenSize();
		RaiseMapVariables(BuildTable(display), display);
	}
}
