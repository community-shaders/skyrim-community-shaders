// A step's rows, computed from the engine's param.

#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "Globals.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "State.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>

namespace RenderGraph::Engine::ImageSpace
{
	namespace NativeSteps
	{
		namespace
		{
			/** @brief By its vtable. */
			bool IsShaderParam(const void* a_param)
			{
				static const auto vtable = RE::VTABLE_ImageSpaceShaderParam[0].address();
				return a_param && *static_cast<const std::uintptr_t*>(a_param) == vtable;
			}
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
				return "a param that is not an ImageSpaceShaderParam";
			}
			const auto* param = static_cast<const RE::ImageSpaceShaderParam*>(a_param);
			return BuildRowsFrom(a_shader, param ? param->pixelConstantGroup : nullptr, param ? param->pixelConstantGroupSize : 0, a_out);
		}

		const char* BuildSpriteFrom(const RE::BSImagespaceShader& a_shader, const std::pair<float, float>& a_output, const float* a_constants, std::uint32_t a_rows,
			const void* a_geometry, ID3D11ShaderResourceView* a_view, Sprite& a_out)
		{
			if (const char* why = BuildShape(a_geometry, a_out))
				return why;
			a_out.view = a_view;
			const auto* base = reinterpret_cast<const std::byte*>(&a_shader);
			const RE::BSGraphics::VertexShader* vertex = nullptr;
			for (const auto& entry : a_shader.vertexShaders) {
				if (vertex)
					return "not exactly one vertex shader";
				vertex = entry;
			}
			if (!vertex)
				return "no vertex shader";
			if (!*reinterpret_cast<const bool*>(base + 0x1A0)) {
				const auto count = *reinterpret_cast<const std::uint32_t*>(base + 0x148);
				if (count > vertex->constantTable.size())
					return "more vertex constants than a table holds";
				if (count > 1 && (!a_constants || a_rows < count - 1))
					return "a param with too few vertex constants";
				for (std::uint32_t row = 0; row < count; ++row) {
					const auto offset = static_cast<std::uint8_t>(vertex->constantTable[row]);
					if ((offset + 4u) * 4u > a_out.vertex.bytes.size())
						return "a vertex constant past the rows a step holds";
					float values[4]{};
					if (row == 0) {
						values[2] = 0.5f / a_output.first;
						values[3] = 0.5f / a_output.second;
					} else {
						std::memcpy(values, a_constants + (row - 1) * 4u, 16);
					}
					std::memcpy(a_out.vertex.bytes.data() + offset * 4u, values, 16);
					a_out.vertex.offsets[row] = offset;
					a_out.vertex.size = (std::max)(a_out.vertex.size, ((offset + 4u) * 4u + 15u) & ~15u);
				}
				a_out.vertex.count = count;
			}
			return nullptr;
		}

		const char* BuildShape(const void* a_geometry, Sprite& a_out)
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
			// Uploaded again only when it changed or the frame did.
			static globals::FrameBuffer s_data{};
			static Constants::Location s_at;
			static std::uint64_t s_frame = UINT64_MAX;
			const auto frame = Frame::Driver::Current().frame;
			const auto& now = Snapshot::FrameCamera::Post().data;
			if (s_at && s_frame == frame && std::memcmp(&s_data, &now, sizeof(now)) == 0)
				return s_at;
			std::memcpy(&s_data, &now, sizeof(now));
			s_at = Constants::Upload(std::as_bytes(std::span(&s_data, 1)));
			s_frame = frame;
			return s_at;
		}
	}
}
