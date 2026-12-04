// ImageSpace steps without the engine's draw: a covered draw is staged from rows computed from the engine's param, and the engine's
// Render returns at once. Steps NativeStepNow declines stay the capture's.

#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "Globals.h"
#include "RenderGraph/Engine/Constants/EngineConstants.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "State.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace RenderGraph::Engine::ImageSpace
{
	namespace NativeSteps
	{
		namespace
		{
			/** @brief Whether a_param is an ImageSpaceShaderParam (its vtable), whose constant groups the generic SetupGeometry reads. */
			bool IsShaderParam(const void* a_param)
			{
				static const auto vtable = RE::VTABLE_ImageSpaceShaderParam[0].address();
				return a_param && *static_cast<const std::uintptr_t*>(a_param) == vtable;
			}
		}
	}

	namespace NativeSteps
	{
		State& Get()
		{
			static State state;
			return state;
		}

		void TextureTargets(const RE::BSImagespaceShader& a_shader, std::int32_t& a_input, std::int32_t& a_output)
		{
			const auto& textures = static_cast<const RE::ImageSpaceEffect&>(a_shader).effectTextures;
			const auto targetOf = [&](std::uint16_t a_index) {
				const auto* texture = a_index < textures.capacity() ? textures[a_index] : nullptr;
				return texture ? static_cast<std::int32_t>(texture->renderTarget) : -1;
			};
			a_output = targetOf(0);
			a_input = targetOf(1);
		}

		bool SlotTexture(const RE::BSImagespaceShader& a_shader, std::uint32_t a_slot, std::int32_t& a_target, ID3D11ShaderResourceView*& a_view)
		{
			a_target = -1;
			a_view = nullptr;
			const auto& textures = static_cast<const RE::ImageSpaceEffect&>(a_shader).effectTextures;
			const auto index = static_cast<std::uint16_t>(a_slot + 1);
			const auto* texture = index < textures.capacity() ? textures[index] : nullptr;
			if (!texture)
				return true;
			if (texture->renderTarget >= 0) {
				a_target = texture->renderTarget;
				return true;
			}
			if (texture->texture) {
				const auto* renderer = *reinterpret_cast<const std::byte* const*>(reinterpret_cast<const std::byte*>(texture->texture.get()) + 0x48);
				a_view = renderer ? Tripwire::Unwrap(*reinterpret_cast<ID3D11ShaderResourceView* const*>(renderer + 0x10)) : nullptr;
				return true;
			}
			return *reinterpret_cast<const std::int32_t*>(reinterpret_cast<const std::byte*>(texture) + 0xC) < 0;
		}

		const RE::BSGraphics::PixelShader* PixelShaderOf(const RE::BSImagespaceShader& a_shader)
		{
			const RE::BSGraphics::PixelShader* found = nullptr;
			for (const auto& entry : a_shader.pixelShaders) {
				if (found)
					return nullptr;
				found = entry;
			}
			return found;
		}

		const char* BuildRowsFrom(const RE::BSImagespaceShader& a_shader, const float* a_constants, std::uint32_t a_rows, Rows& a_out)
		{
			a_out = {};
			Get().rowsAt = {};
			const auto* base = reinterpret_cast<const std::byte*>(&a_shader);
			if (*reinterpret_cast<const bool*>(base + 0x1A0))
				return nullptr;
			const auto count = *reinterpret_cast<const std::uint32_t*>(base + 0x160);
			if (count == 0)
				return nullptr;
			if (count > a_out.offsets.size())
				return "more pixel constants than a table holds";
			// Both groups count float4 rows.
			if (!a_constants || a_rows < count)
				return "a param with too few pixel constants";
			const auto* pixel = PixelShaderOf(a_shader);
			if (!pixel)
				return "not exactly one pixel shader";
			for (std::uint32_t row = 0; row < count; ++row) {
				const auto offset = static_cast<std::uint8_t>(pixel->constantTable[row]);
				const auto end = (offset + 4u) * 4u;
				if (end > a_out.bytes.size())
					return "a constant past the rows a step holds";
				std::memcpy(a_out.bytes.data() + offset * 4u, a_constants + row * 4u, 16);
				a_out.offsets[row] = offset;
				a_out.size = (std::max)(a_out.size, (end + 15u) & ~15u);
			}
			a_out.count = count;
			return nullptr;
		}

		const char* BuildRows(const RE::BSImagespaceShader& a_shader, const void* a_param, Rows& a_out)
		{
			const auto* base = reinterpret_cast<const std::byte*>(&a_shader);
			if (!*reinterpret_cast<const bool*>(base + 0x1A0) && *reinterpret_cast<const std::uint32_t*>(base + 0x160) != 0 && !IsShaderParam(a_param)) {
				a_out = {};
				Get().rowsAt = {};
				return "a param that is not an ImageSpaceShaderParam";
			}
			const auto* param = static_cast<const RE::ImageSpaceShaderParam*>(a_param);
			return BuildRowsFrom(a_shader, param ? param->pixelConstantGroup : nullptr, param ? param->pixelConstantGroupSize : 0, a_out);
		}

		const char* BoundRows(Rows& a_out)
		{
			a_out = {};
			auto& native = Get();
			native.rowsAt = {};
			const auto use = Constants::Capture(Constants::StageBit(Constants::Stage::Pixel));
			if (!use.Valid())
				return "the capture is not active";
			const auto* slot = Constants::Find(use, Constants::Stage::Pixel, 2);
			if (!slot)
				return nullptr;
			const auto bytes = Constants::Bytes(*slot);
			const auto at = Constants::Where(*slot);
			if (!at.owner)
				return "bound rows the ring does not hold";
			// The ring holds them all; the copy keeps the row count.
			std::memcpy(a_out.bytes.data(), bytes.data(), (std::min)(bytes.size(), a_out.bytes.size()));
			a_out.size = static_cast<std::uint32_t>(bytes.size());
			a_out.count = (std::min)(a_out.size / 16u, static_cast<std::uint32_t>(a_out.offsets.size()));
			for (std::uint32_t row = 0; row < a_out.count; ++row)
				a_out.offsets[row] = static_cast<std::uint8_t>(row * 4);
			native.rowsAt = at;
			return nullptr;
		}

		const char* BuildSpriteFrom(const RE::BSImagespaceShader& a_shader, std::int32_t a_output, const float* a_constants, std::uint32_t a_rows,
			const void* a_geometry, std::int32_t a_target, const RE::NiTexture* a_texture, State::Sprite& a_out)
		{
			a_out = {};
			const auto* base = reinterpret_cast<const std::byte*>(&a_shader);
			const RE::BSGraphics::VertexShader* vertex = nullptr;
			for (const auto& entry : a_shader.vertexShaders) {
				if (vertex)
					return "not exactly one vertex shader";
				vertex = entry;
			}
			if (!vertex)
				return "no vertex shader";
			// The manager is the object at this address (CommonLib's GetSingleton reads it as a pointer).
			static REL::Relocation<const RE::BSGraphics::RenderTargetManager*> managerAt{ REL::RelocationID(524970, 411451) };
			const auto* manager = managerAt.get();
			const auto* graphics = CS_ENGINE_READ(GraphicsState, RecordTime, globals::game::graphicsState);
			if (a_output < 0 || a_output >= RE::RENDER_TARGET::kTOTAL || !manager || !graphics)
				return "no output target";
			if (!*reinterpret_cast<const bool*>(base + 0x1A0)) {
				const auto count = *reinterpret_cast<const std::uint32_t*>(base + 0x148);
				if (count > vertex->constantTable.size())
					return "more vertex constants than a table holds";
				if (count > 1 && (!a_constants || a_rows < count - 1))
					return "a param with too few vertex constants";
				const auto& data = graphics->GetRuntimeData();
				const bool locked = data.dynamicResolutionLock != 0;
				const auto& target = manager->renderTargetData[a_output];
				const auto scaled = [](std::uint32_t a_size, float a_ratio) {
					return static_cast<float>(static_cast<std::uint32_t>(static_cast<std::int64_t>(static_cast<float>(a_size) * a_ratio)));
				};
				for (std::uint32_t row = 0; row < count; ++row) {
					const auto offset = static_cast<std::uint8_t>(vertex->constantTable[row]);
					if ((offset + 4u) * 4u > a_out.vertex.bytes.size())
						return "a vertex constant past the rows a step holds";
					float values[4]{};
					if (row == 0) {
						values[2] = 0.5f / scaled(target.width, locked ? 1.0f : data.dynamicResolutionWidthRatio);
						values[3] = 0.5f / scaled(target.height, locked ? 1.0f : data.dynamicResolutionHeightRatio);
					} else {
						std::memcpy(values, a_constants + (row - 1) * 4u, 16);
					}
					std::memcpy(a_out.vertex.bytes.data() + offset * 4u, values, 16);
					a_out.vertex.offsets[row] = offset;
					a_out.vertex.size = (std::max)(a_out.vertex.size, ((offset + 4u) * 4u + 15u) & ~15u);
				}
				a_out.vertex.count = count;
			}
			const auto* geometry = static_cast<const RE::BSGeometry*>(a_geometry);
			if (!geometry || geometry->GetType().get() != RE::BSGeometry::Type::kTriShape)
				return "a sprite that is not a TriShape";
			a_out.shape = geometry->GetGeometryRuntimeData().rendererData;
			a_out.triangles = static_cast<const RE::BSTriShape*>(geometry)->GetTrishapeRuntimeData().triangleCount;
			if (a_target >= 0) {
				a_out.target = a_target;
			} else if (a_texture) {
				const auto* renderer = *reinterpret_cast<const std::byte* const*>(reinterpret_cast<const std::byte*>(a_texture) + 0x48);
				a_out.view = renderer ? Tripwire::Unwrap(*reinterpret_cast<ID3D11ShaderResourceView* const*>(renderer + 0x10)) : nullptr;
			}
			return nullptr;
		}

		const char* BuildSprite(const RE::BSImagespaceShader& a_shader, const void* a_param, const void* a_geometry, State::Sprite& a_out)
		{
			const auto* param = IsShaderParam(a_param) ? static_cast<const RE::ImageSpaceShaderParam*>(a_param) : nullptr;
			const auto& textures = static_cast<const RE::ImageSpaceEffect&>(a_shader).effectTextures;
			const auto* input = textures.capacity() > 1 ? textures[1] : nullptr;
			if (input && input->renderTarget < 0 && *reinterpret_cast<const std::int32_t*>(reinterpret_cast<const std::byte*>(input) + 0xC) >= 0) {
				a_out = {};
				return "a depth texture at slot 0";
			}
			const auto* output = textures.capacity() > 0 ? textures[0] : nullptr;
			return BuildSpriteFrom(a_shader, output ? output->renderTarget : -1, param ? param->vertexConstantGroup : nullptr, param ? param->vertexConstantGroupSize : 0, a_geometry,
				input ? input->renderTarget : -1, input ? input->texture.get() : nullptr, a_out);
		}

		const char* BuildShape(const void* a_geometry, State::Sprite& a_out)
		{
			a_out = {};
			const auto* geometry = static_cast<const RE::BSGeometry*>(a_geometry);
			if (!geometry || geometry->GetType().get() != RE::BSGeometry::Type::kTriShape)
				return "a geometry that is not a TriShape";
			a_out.shape = geometry->GetGeometryRuntimeData().rendererData;
			a_out.triangles = static_cast<const RE::BSTriShape*>(geometry)->GetTrishapeRuntimeData().triangleCount;
			return nullptr;
		}

		Constants::Location FrameLocation()
		{
			auto& native = Get();
			const auto frame = Frame::Driver::Current().frame;
			const auto& now = Snapshot::FrameCamera::Post().data;
			if (native.frameAt.owner && native.frameAtFrame == frame && std::memcmp(native.frame.data(), &now, kFrameBytes) == 0)
				return native.frameAt;
			std::memcpy(native.frame.data(), &now, kFrameBytes);
			native.frameAt = Constants::Upload(native.frame);
			native.frameAtFrame = frame;
			return native.frameAt;
		}
	}
}
