#pragma once

// Objects of the scene that Interior Sun's own passes draw: the panes and the static shell. Their shaders pull the vertices and the
// placement themselves (InteriorSun/PulledShape.hlsli).

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace DCLF::Integrations::InteriorSun
{
	/** @brief Must match PulledShape in PulledShape.hlsli. */
	struct PulledShape
	{
		RenderGraph::BufferRef vertexAddress;
		RenderGraph::BufferRef indexAddress;
		std::uint32_t vertexLayout[2]{};
		std::uint32_t vertexStride = 0;
		std::uint32_t firstIndex = 0;
		std::uint32_t placements = 0;
		std::uint32_t objectIndex = 0;
		std::uint32_t texture = 0;
		std::uint32_t sampler = 0;
		std::array<float, 4> uvTransform{ 1.0f, 1.0f, 0.0f, 0.0f };
		float alphaReference = -1.0f;  // below zero: no alpha test (OpeningsOrg.hlsl)

		/** @brief From a record's texcoords: offset in xy, scale in zw. */
		void SetTexcoords(const std::array<float, 4>& a_texcoord) { uvTransform = { a_texcoord[2], a_texcoord[3], a_texcoord[0], a_texcoord[1] }; }
	};
	static_assert(sizeof(PulledShape) == 17 * 4, "PulledShape.hlsli's PulledShape is 17 words");

	/** @brief An object with bindings, a geometry with buffers and a material, by its table slots. */
	struct Shape
	{
		std::uint32_t slot = 0;
		std::uint32_t geometryIndex = 0;
		std::uint32_t materialIndex = 0;
		std::uint32_t flags = 0;                   // its alpha test, threshold and sides
		const RE::BSGeometry* geometry = nullptr;  // a key
		bool operator==(const Shape&) const = default;

		bool AlphaTested() const { return (flags & kObjectAlphaTest) != 0; }
		float AlphaThreshold() const { return static_cast<float>((flags >> kObjectAlphaThresholdShift) & 0xFFu) / 255.0f; }
	};
	using Shapes = std::vector<Shape>;

	/** @brief The shapes with a feature object bit. It scans the tables only after one of their logs grew. */
	class ShapeList
	{
	public:
		void Update(const SceneTables& a_tables, std::uint32_t a_featureBit);

		/** @brief Null before the first Update. Another pointer only when a shape changed. */
		const std::shared_ptr<const Shapes>& Get() const { return shapes; }
		/** @brief The objects with the bit, also those that cannot be drawn. */
		std::uint32_t Marked() const { return marked; }

	private:
		std::array<std::uint64_t, 3> listed{};  // the tables' logs at the last scan
		std::shared_ptr<const Shapes> shapes;
		std::uint32_t marked = 0;
	};

	/** @brief a_shape's geometry and placement row, with no texture. */
	PulledShape PullOf(const SceneTables& a_tables, const Shape& a_shape, std::uint32_t a_placements);

	enum class Bound
	{
		Made,
		Waits,       // the texture is on its way
		Impossible,  // the texture or its sampler never gets a descriptor
	};
	/** @brief Binds a_texture with the shape's own addressing. The descriptors' owners go in a_owners. */
	Bound BindTexture(const SceneTables& a_tables, const Shape& a_shape, ID3D11ShaderResourceView* a_texture, PulledShape& a_out, std::vector<std::shared_ptr<const void>>& a_owners);
}
