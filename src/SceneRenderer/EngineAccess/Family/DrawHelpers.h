#pragma once

// What the native draw families read and compute alike: a game texture's view, a declared target's format, an object's matrix and
// the bound test of the engine's culls.

#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/PublishedResources.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "Snapshot/ShadowCameras.h"

#include <array>
#include <cstdint>
#include <format>
#include <string>

namespace SceneRenderer::Family
{
	/** @brief The D3D11 view behind a NiSourceTexture's renderer texture (+0x48, then +0x10), without its tripwire wrapper, or null. */
	ID3D11ShaderResourceView* ViewOf(const void* a_texture);

	/** @brief The rhi format an engine target is drawn in (its RTV's, DSV's or cube's), as a program key holds it. 0 for an unknown target. */
	std::uint32_t TargetFormat(::RenderGraph::Engine::Targets::TargetRef a_target);

	inline std::uint32_t ColourFormat(std::uint32_t a_target)
	{
		namespace Targets = ::RenderGraph::Engine::Targets;
		return TargetFormat(Targets::Colour(a_target, Targets::View::Rtv));
	}

	inline std::uint32_t DepthFormat(std::uint32_t a_target)
	{
		namespace Targets = ::RenderGraph::Engine::Targets;
		return TargetFormat(Targets::Depth(a_target, Targets::View::Dsv));
	}

	/** @brief Latches a triangle list's geometry (LatchGeometry) into a draw and the constants its vertex stage pulls it with. */
	template <class Draw, class Constants>
	GeometryResult LatchTriangles(const TriShape* a_shape, std::uint32_t a_triangles, std::uint64_t a_shaderVertexDesc, Draw& a_draw, Constants& a_out, Owners& a_owners,
		std::string& a_detail)
	{
		Geometry geometry;
		const auto result = LatchGeometry(a_shape, 0, a_triangles, a_shaderVertexDesc, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, geometry, a_owners, &a_detail);
		if (result != GeometryResult::Ok) {
			a_detail = std::format("geometry: {} {}", ReasonOf(result), a_detail);
			return result;
		}
		a_out.vertexRef = geometry.vertexRef;
		a_out.indexRef = geometry.indexRef;
		a_out.vertexLayout[0] = static_cast<std::uint32_t>(geometry.layout);
		a_out.vertexLayout[1] = static_cast<std::uint32_t>(geometry.layout >> 32);
		a_out.vertexStride = geometry.stride;
		a_out.firstIndex = geometry.firstIndex;
		a_draw.indexCount = geometry.indexCount;
		return result;
	}

	/**
	 * @brief Puts slot a_slot's texture and sampler (address and filter modes) into a draw's constants. A target the graph writes is read by its
	 * published id through a_read (PublishedReader), so the graph orders the write before the draw. a_window is the texture's window that
	 * the draw waits for.
	 */
	template <class Constants, class Read>
	PassResult BindSlot(ID3D11ShaderResourceView* a_view, DCLF::GpuTextures::ViewKind a_kind, std::uint32_t a_slot, std::uint32_t a_address, std::uint32_t a_filter,
		const Read& a_read, Constants& a_out, Owners& a_owners, std::string& a_why, SlotWindow a_window = SlotWindow::Full)
	{
		using GpuTextures = DCLF::GpuTextures;
		Util::Outcome failure;
		const auto slot = SlotTexture(a_view, a_kind, GpuTextures::Tag(GpuTextures::Source::FrameSlot, a_slot), a_out.textures[a_slot], a_owners, &failure,
			a_window);
		if (slot == SlotResult::Published) {
			const auto id = PublishedResources::ExportedId(a_view);
			if (std::string why; !a_read(id, a_out.textures[a_slot], why)) {
				a_why = std::format("t{} holds '{}': {}", a_slot, id, why);
				return PassResult::Failed;
			}
		} else if (slot != SlotResult::Ok) {
			a_why = std::format("t{}: {}", a_slot, GpuTextures::DescribeFailure(a_view, a_slot, failure));
			return ResultOf(failure);
		}
		a_out.samplers[a_slot] = SlotSampler(a_address, a_filter, a_owners);
		if (a_out.samplers[a_slot] == GpuTextures::kInvalid) {
			a_why = "its sampler modes have no graph sampler";
			return PassResult::Failed;
		}
		return PassResult::Drawn;
	}

	/**
	 * @brief The engine's 4x4 of a transform (13 floats), less a position (3 floats): the rows are the scaled rotation's columns
	 * (AE 106462). The operations keep the engine's order, so the matrix is the engine's to the bit.
	 */
	inline std::array<float, 16> MatrixOf(const float* a_transform, const float* a_adjust)
	{
		const float* r = a_transform;
		const float s = a_transform[12];
		return { s * r[0], s * r[3], s * r[6], 0.0f,
			s * r[1], s * r[4], s * r[7], 0.0f,
			s * r[2], s * r[5], s * r[8], 0.0f,
			a_transform[9] - a_adjust[0], a_transform[10] - a_adjust[1], a_transform[11] - a_adjust[2], 1.0f };
	}

	/** @brief D3DXMatrixMultiplyTranspose: transpose(a * b), each matrix 16 floats. */
	inline void MultiplyTranspose(const float* a_a, const float* a_b, float* a_out)
	{
		for (int i = 0; i < 4; ++i)
			for (int j = 0; j < 4; ++j) {
				float sum = 0.0f;
				for (int k = 0; k < 4; ++k)
					sum += a_a[i * 4 + k] * a_b[k * 4 + j];
				a_out[j * 4 + i] = sum;
			}
	}

	/** @brief Whether a bound lies wholly outside a plane of the set (NiCullingProcess's test: n.c - d < -r). */
	inline bool Outside(const RE::NiBound& a_bound, const ::DCLF::ShadowCameras::Planes& a_planes)
	{
		for (std::uint32_t p = 0; p < 6; ++p) {
			if (!(a_planes.mask & (1u << p)))
				continue;
			const auto& plane = a_planes.plane[p];
			const float distance = plane[0] * a_bound.center.x + plane[1] * a_bound.center.y + plane[2] * a_bound.center.z - plane[3];
			if (distance < -a_bound.radius)
				return true;
		}
		return false;
	}
}
