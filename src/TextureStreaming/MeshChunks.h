#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <vector>

/**
 * @brief A mesh in chunks, each with its place and its texture density, so that a mesh that spans a whole cell asks for what its nearest
 * part needs. No dependencies, so the CPU tests build it.
 */
namespace TextureStreaming::MeshChunks
{
	struct Mesh
	{
		std::vector<std::array<float, 3>> positions;
		std::vector<std::array<float, 2>> uvs;  // parallel to positions
		std::vector<std::uint16_t> indices;
	};

	struct Chunk
	{
		std::array<float, 3> centre{}, half{};  // its box, in model space
		float density = 0.0f;                   // log2 of the UV one model unit covers
	};

	inline constexpr std::size_t kChunkTriangles = 256, kMaxChunks = 64;

	namespace Detail
	{
		struct Triangle
		{
			std::array<float, 3> low, high;
			float density, area;
			float Middle(int a_axis) const { return low[a_axis] + high[a_axis]; }
		};

		inline Chunk Measure(std::span<Triangle> a_triangles)
		{
			std::array<float, 3> low = a_triangles[0].low, high = a_triangles[0].high;
			float area = 0.0f;
			for (const auto& triangle : a_triangles) {
				area += triangle.area;
				for (int i = 0; i < 3; ++i) {
					low[i] = std::min(low[i], triangle.low[i]);
					high[i] = std::max(high[i], triangle.high[i]);
				}
			}
			Chunk chunk;
			for (int i = 0; i < 3; ++i) {
				chunk.centre[i] = (low[i] + high[i]) * 0.5f;
				chunk.half[i] = (high[i] - low[i]) * 0.5f;
			}
			// The density all but a tenth of the surface is at or above: the least dense part needs the finest mip, and a few stretched
			// triangles must not decide.
			std::sort(a_triangles.begin(), a_triangles.end(), [](const Triangle& a_left, const Triangle& a_right) { return a_left.density < a_right.density; });
			float passed = 0.0f;
			for (const auto& triangle : a_triangles) {
				chunk.density = triangle.density;
				passed += triangle.area;
				if (passed >= area * 0.1f)
					break;
			}
			return chunk;
		}

		inline void Split(std::span<Triangle> a_triangles, std::size_t a_most, std::vector<Chunk>& a_out)
		{
			if (a_triangles.size() <= a_most) {
				a_out.push_back(Measure(a_triangles));
				return;
			}
			std::array<float, 3> low, high;
			low.fill(std::numeric_limits<float>::max());
			high.fill(std::numeric_limits<float>::lowest());
			for (const auto& triangle : a_triangles)
				for (int i = 0; i < 3; ++i) {
					low[i] = std::min(low[i], triangle.Middle(i));
					high[i] = std::max(high[i], triangle.Middle(i));
				}
			int axis = 0;
			for (int i = 1; i < 3; ++i)
				if (high[i] - low[i] > high[axis] - low[axis])
					axis = i;
			const std::size_t middle = a_triangles.size() / 2;
			std::nth_element(a_triangles.begin(), a_triangles.begin() + static_cast<std::ptrdiff_t>(middle), a_triangles.end(),
				[axis](const Triangle& a_left, const Triangle& a_right) { return a_left.Middle(axis) < a_right.Middle(axis); });
			Split(a_triangles.first(middle), a_most, a_out);
			Split(a_triangles.subspan(middle), a_most, a_out);
		}
	}

	/** @brief The mesh's chunks. Triangles with no area, or with one UV all over, need no resolution and are left out. */
	inline std::vector<Chunk> Build(const Mesh& a_mesh)
	{
		std::vector<Detail::Triangle> triangles;
		triangles.reserve(a_mesh.indices.size() / 3);
		const std::size_t vertices = std::min(a_mesh.positions.size(), a_mesh.uvs.size());
		for (std::size_t i = 0; i + 2 < a_mesh.indices.size(); i += 3) {
			const std::size_t a = a_mesh.indices[i], b = a_mesh.indices[i + 1], c = a_mesh.indices[i + 2];
			if (a >= vertices || b >= vertices || c >= vertices)
				continue;
			const auto &pa = a_mesh.positions[a], &pb = a_mesh.positions[b], &pc = a_mesh.positions[c];
			const auto &ta = a_mesh.uvs[a], &tb = a_mesh.uvs[b], &tc = a_mesh.uvs[c];
			const std::array<float, 3> ab{ pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2] }, ac{ pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2] };
			const std::array<float, 3> cross{ ab[1] * ac[2] - ab[2] * ac[1], ab[2] * ac[0] - ab[0] * ac[2], ab[0] * ac[1] - ab[1] * ac[0] };
			const float area = std::sqrt(cross[0] * cross[0] + cross[1] * cross[1] + cross[2] * cross[2]);
			const float uvArea = std::abs((tb[0] - ta[0]) * (tc[1] - ta[1]) - (tb[1] - ta[1]) * (tc[0] - ta[0]));
			if (!(area > 0.0f) || !(uvArea > 0.0f) || !std::isfinite(area) || !std::isfinite(uvArea))
				continue;
			Detail::Triangle triangle;
			for (int k = 0; k < 3; ++k) {
				triangle.low[k] = std::min({ pa[k], pb[k], pc[k] });
				triangle.high[k] = std::max({ pa[k], pb[k], pc[k] });
			}
			triangle.area = area;
			triangle.density = 0.5f * std::log2(uvArea / area);
			triangles.push_back(triangle);
		}
		std::vector<Chunk> chunks;
		if (!triangles.empty())
			Detail::Split(triangles, std::max(kChunkTriangles, (triangles.size() + kMaxChunks - 1) / kMaxChunks), chunks);
		return chunks;
	}

	/** @brief The camera in a mesh's model space. */
	struct View
	{
		std::array<float, 3> eye{}, forward{};
		float cosine = -1.0f;  // of the view's corner angle
	};

	/** @brief a_world is a rotation, a uniform scale and a translation, 3x4 by rows. A zero scale gives no view. */
	inline bool ToModel(const std::array<float, 12>& a_world, const float (&a_eye)[3], const float (&a_forward)[3], float a_cosine, View& a_out)
	{
		const float squared = a_world[0] * a_world[0] + a_world[4] * a_world[4] + a_world[8] * a_world[8];
		if (!(squared > 0.0f) || !std::isfinite(squared))
			return false;
		const float length = std::sqrt(squared);
		for (int column = 0; column < 3; ++column) {
			a_out.eye[column] = a_out.forward[column] = 0.0f;
			for (int row = 0; row < 3; ++row) {
				a_out.eye[column] += a_world[row * 4 + column] * (a_eye[row] - a_world[row * 4 + 3]) / squared;
				a_out.forward[column] += a_world[row * 4 + column] * a_forward[row] / length;
			}
		}
		a_out.cosine = a_cosine;
		return true;
	}

	/** @brief The finest footprints (log2 of the UV one pixel covers) a mesh's chunks ask for: all of them, and those in view. Infinity: none. */
	struct Footprints
	{
		float any = std::numeric_limits<float>::infinity(), inView = std::numeric_limits<float>::infinity();
	};

	inline Footprints FootprintsOf(std::span<const Chunk> a_chunks, const View& a_view, float a_pixelsPerRadian, float a_scale)
	{
		Footprints out;
		const float pixels = std::log2(a_pixelsPerRadian * std::max(a_scale, 0.01f));
		for (const auto& chunk : a_chunks) {
			float outside = 0.0f, squared = 0.0f, along = 0.0f, radius = 0.0f;
			for (int i = 0; i < 3; ++i) {
				const float to = chunk.centre[i] - a_view.eye[i], beyond = std::max(std::abs(to) - chunk.half[i], 0.0f);
				outside += beyond * beyond;
				squared += to * to;
				along += to * a_view.forward[i];
				radius += chunk.half[i] * chunk.half[i];
			}
			// The surface is somewhere in the box, so the distance to the box is the least it can be. Half the box's thinnest side stands in
			// where the camera is closer than that or inside, and a unit where the box is flat.
			const float distance = std::max({ std::sqrt(outside), std::min({ chunk.half[0], chunk.half[1], chunk.half[2] }), 1.0f });
			const float footprint = chunk.density + std::log2(distance) - pixels;
			out.any = std::min(out.any, footprint);
			// The corner angle errs towards in view.
			if (along >= std::sqrt(squared) * a_view.cosine - std::sqrt(radius))
				out.inView = std::min(out.inView, footprint);
		}
		return out;
	}
}
