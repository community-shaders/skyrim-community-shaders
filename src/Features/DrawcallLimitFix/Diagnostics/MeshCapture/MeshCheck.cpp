#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCheck.h"
#include "SceneRenderer/Render/Main/Resources.h"

#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Gpu/SceneTreeQueries.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Payload/Geometry.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/MaterialPort.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <Resources/Buffers/Buffer.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <unordered_map>

namespace DCLF::Diagnostics::MeshCapture
{
	namespace
	{
		namespace Buffers = ::RenderGraph::Engine::Buffers;
		using ByteSpan = std::span<const std::byte>;

		constexpr const char* kSame = "same";
		constexpr std::uint64_t kBatchBytes = 64ull << 20;
		// Of all the bytes kept for the capture's files, and as much again for the suspects.
		constexpr std::uint64_t kKeptBytes = 192ull << 20;
		// A corner this far from its object's bound, in radii and in units past it, is noted.
		constexpr float kFarRadii = 1.5f, kFarUnits = 64.0f;

		/** @brief The bytes a buffer was made with. Its range is rounded up. */
		std::uint64_t BytesOf(const std::shared_ptr<const org::Range>& a_range, std::uint64_t a_bytes)
		{
			const auto* origin = Buffers::OriginOf(a_range.get());
			return a_range ? std::min<std::uint64_t>(origin ? origin->bytes : a_bytes, a_range->Size()) : 0;
		}

		/** @brief Whether a geometry slot's range in the index pool is what a_sequence draws. */
		bool DrawsRange(const SceneTables& a_tables, const PoolRanges* a_pool, std::uint32_t a_slot, const DrawSequence& a_sequence)
		{
			if (!a_pool || a_slot >= a_pool->slotFirst.size() || a_slot >= a_tables.geometries.size() || a_pool->slotFirst[a_slot] == Draws::IndexRanges::kNoRange)
				return false;
			const auto& geometry = a_tables.geometries[a_slot];
			return a_pool->slotFirst[a_slot] + geometry.firstIndex == a_sequence.firstIndex && geometry.indexCount == a_sequence.indexCount;
		}

		/** @brief Fills in where a mesh's bytes lie. */
		void Describe(const FrameScene& a_scene, const Draws::IndexPool* a_now, Mesh& a_mesh)
		{
			const auto& tables = *a_scene.tables;
			if (a_mesh.slot < tables.geometryImports.size()) {
				const auto& import = tables.geometryImports[a_mesh.slot];
				a_mesh.vertexRange = GpuResources::RangeOf(import.vertexOwner);
				a_mesh.indexRange = GpuResources::RangeOf(import.indexOwner);
				a_mesh.vertexContents = GpuResources::ContentsOf(import.vertexOwner);
			}
			// A slot given out again since the frame may have other indices in its range by now.
			if (a_scene.pool && a_mesh.slot < a_scene.pool->slots.size() && a_now && a_mesh.slot < a_now->slots.size() &&
				a_now->slots[a_mesh.slot].first == a_scene.pool->slots[a_mesh.slot].first && a_now->slots[a_mesh.slot].contents == a_scene.pool->slots[a_mesh.slot].contents)
				a_mesh.pool = a_scene.pool->slots[a_mesh.slot];
			for (const auto object : a_mesh.objects)
				if (const auto* facts = a_scene.FactsOf(object))
					a_mesh.lod = a_mesh.lod || facts->lod;
		}

		std::string Chain(const void* a_object)
		{
			auto chain = ::SceneRenderer::ScenePublish::NamesOf(a_object, 5);
			std::ranges::replace(chain, '\t', ' ');
			return chain;
		}

		std::string Material(const RE::BSGeometry& a_shape)
		{
			const auto* property = a_shape.GetGeometryRuntimeData().shaderProperty.get();
			if (!property)
				return "no shader";
			std::string text = property->GetRTTI() ? property->GetRTTI()->GetName() : "?";
			const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(property);
			// The main thread may give the property another material meanwhile, so this one is held.
			const auto taken = lighting ? MaterialPort::TakeMaterial(*lighting) : MaterialPort::TakenMaterial{};
			if (taken.referenced) {
				const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(taken.material);  // lifetime-ok: the reference taken above
				const char* path = material->diffuseTexture ? material->diffuseTexture->name.c_str() : nullptr;
				// Many loaded textures have no name. The set they were loaded from has the path.
				if ((!path || !*path) && material->textureSet)
					path = material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
				text += fmt::format(" feature {}, diffuse '{}'", static_cast<int>(material->GetFeature()), path ? path : "");
				MaterialPort::ReleaseTaken(taken.material);
			}
			std::ranges::replace(text, '\t', ' ');
			return text;
		}

		/** @brief The shape of the frame's object, while the scene still has it under that object. */
		const RE::BSGeometry* ShapeOf(const SceneTables& a_then, const SceneTables& a_now, std::uint32_t a_object)
		{
			const auto* shape = a_object < a_then.objectGeometry.size() ? a_then.objectGeometry[a_object] : nullptr;
			return shape && a_object < a_now.objectGeometry.size() && a_now.objectGeometry[a_object] == shape ? shape : nullptr;
		}

		/** @brief Whether the shape has the buffers the tables draw it with, and what it has when they are others. */
		std::string OwnMesh(const SceneTables& a_tables, std::uint32_t a_slot, const RE::BSGeometry& a_shape)
		{
			const auto& data = a_shape.GetGeometryRuntimeData();
			// A skin's partitions have buffers of their own, and a layer draws a second index list.
			if (data.skinInstance || !const_cast<RE::BSGeometry&>(a_shape).AsTriShape() || a_slot >= a_tables.geometries.size() ||
				(a_slot < a_tables.geometryLayerKey.size() && a_tables.geometryLayerKey[a_slot]))
				return "-";
			const auto* renderer = data.rendererData;
			if (!renderer)
				return "none";
			auto* const vertices = reinterpret_cast<ID3D11Buffer*>(renderer->vertexBuffer);
			auto* const indices = reinterpret_cast<ID3D11Buffer*>(renderer->indexBuffer);
			const auto& drawn = a_tables.geometries[a_slot];
			if (vertices == drawn.vertexBuffer && indices == drawn.indexBuffer)
				return "same";
			const auto& shape = static_cast<const RE::BSTriShape&>(a_shape).GetTrishapeRuntimeData();
			const auto own = vertices ? ::RenderGraph::Engine::Tripwire::GeometryOf(vertices) : nullptr;
			const auto range = own ? own->Current() : nullptr;
			const auto* made = Buffers::OriginOf(range.get());
			return fmt::format("DIFFERS: {} vertices of contents {} ({}), {} indices of contents {}. Drawn: {} vertices, {} indices of contents {}", shape.vertexCount, own ? own->Contents() : 0,
				made ? fmt::format("made at frame {} by {}", made->frame, ::RenderGraph::Engine::CodeCheck::ModuleName(made->maker)) : std::string("not in the geometry pool"),
				shape.triangleCount * 3u, Buffers::ContentsOf(indices), drawn.vertexCount, drawn.indexCount, drawn.indexContents);
		}

		ObjectFacts FactsOfShape(const RE::BSGeometry& a_shape, std::string&& a_ownMesh)
		{
			return { .lod = IsObjectLod(&a_shape), .skinned = a_shape.GetGeometryRuntimeData().skinInstance != nullptr, .type = static_cast<std::uint32_t>(const_cast<RE::BSGeometry&>(a_shape).GetType().underlying()), .chain = Chain(&a_shape), .material = Material(a_shape), .world = a_shape.world, .centre = a_shape.worldBound.center, .radius = a_shape.worldBound.radius, .ownMesh = std::move(a_ownMesh) };
		}

		const Draws::IndexPool* Pool()
		{
			const auto* draws = DrawsView::Find();
			return draws && draws->resources ? draws->resources->pool.get() : nullptr;
		}

		void DescribeAll(FrameScene& a_scene, DrawnMeshes& a_drawn)
		{
			// Empty when the world was left since the frame: no shape is read then.
			const auto& tables = ::SceneRenderer::Scene::FrameView::Get().GetTables();
			for (const auto& mesh : a_drawn.meshes)
				for (const auto object : mesh.objects) {
					const auto* shape = ShapeOf(*a_scene.tables, tables, object);
					if (!shape || a_scene.objects.contains(object))
						continue;
					a_scene.objects.emplace(object, FactsOfShape(*shape, OwnMesh(*a_scene.tables, mesh.slot, *shape)));
				}
			// Every object, since the one that is wrong may be behind the camera by the time the capture records.
			for (std::uint32_t object = 0; object < tables.objects.size() && object < tables.setPhases.size() && object < tables.objectGeometry.size(); ++object) {
				const auto* shape = tables.setPhases[object] ? ShapeOf(*a_scene.tables, tables, object) : nullptr;
				if (!shape)
					continue;
				auto own = OwnMesh(tables, tables.objects[object].geometryIndex, *shape);
				a_scene.compared += own != "-" ? 1u : 0u;
				if (own != "-" && own != kSame)
					a_scene.stale.emplace(object, FactsOfShape(*shape, std::move(own)));
			}
			for (auto& mesh : a_drawn.meshes)
				Describe(a_scene, Pool(), mesh);
			// Object LOD first and by pixels, which is the order the kept bytes fill up in.
			std::ranges::stable_sort(a_drawn.meshes, [](const Mesh& a_a, const Mesh& a_b) { return a_a.lod != a_b.lod ? a_a.lod : a_a.pixels > a_b.pixels; });
		}

		struct Bytes
		{
			ByteSpan vertices, indices, pool;
		};

		std::uint32_t IndexAt(ByteSpan a_bytes, std::uint64_t a_index)
		{
			std::uint16_t index;
			std::memcpy(&index, a_bytes.data() + a_index * 2, sizeof(index));
			return index;
		}

		std::string Difference(ByteSpan a_a, ByteSpan a_b)
		{
			const std::size_t size = std::min(a_a.size(), a_b.size());
			std::size_t firstByte = size, lastByte = 0, count = 0;
			for (std::size_t i = 0; i < size; ++i)
				if (a_a[i] != a_b[i]) {
					firstByte = std::min(firstByte, i);
					lastByte = i;
					++count;
				}
			return count ? fmt::format("{} of {} bytes differ, between bytes {} and {}", count, size, firstByte, lastByte) : std::string("no byte differs");
		}

		/** @brief A buffer's bytes on the GPU against the checksum it was made with. */
		Check CheckSource(Mesh& a_mesh, ByteSpan a_gpu, const std::shared_ptr<const org::Range>& a_range, const char* a_what)
		{
			const auto* origin = Buffers::OriginOf(a_range.get());
			if (a_gpu.empty() || !origin || a_range->Origin()->written.load(std::memory_order_relaxed))
				return Check::None;
			if (Buffers::Checksum(a_gpu.data(), a_gpu.size()) == origin->checksum)
				return Check::Good;
			const auto moves = a_range->Origin()->moves.load(std::memory_order_relaxed);
			a_mesh.Blame(moves ? "move" : "upload",
				fmt::format("its {} on the GPU are not those the engine gave at frame {} ({})", a_what, origin->frame,
					moves ? fmt::format("the pool has moved them {} times", moves) : std::string("the pool never moved them: the upload, or a later write over them")));
			return Check::Bad;
		}

		/** @brief The engine's own copy of the mesh, where one of its objects' shapes keeps one for these buffers. */
		Bytes EngineCopyOf(const SceneTables& a_tables, const SceneTables& a_now, const Mesh& a_mesh)
		{
			const auto& buffers = a_tables.geometries[a_mesh.slot];
			for (const auto object : a_mesh.objects) {
				const auto* geometry = ShapeOf(a_tables, a_now, object);
				const auto* data = geometry ? geometry->GetGeometryRuntimeData().rendererData : nullptr;
				if (!data || static_cast<const void*>(data->vertexBuffer) != static_cast<const void*>(buffers.vertexBuffer) ||
					static_cast<const void*>(data->indexBuffer) != static_cast<const void*>(buffers.indexBuffer))
					continue;
				Bytes copy;
				if (data->rawVertexData)
					copy.vertices = { reinterpret_cast<const std::byte*>(data->rawVertexData),
						static_cast<std::size_t>(std::min<std::uint64_t>(std::uint64_t(buffers.vertexCount) * buffers.vertexStride, buffers.vertexBytes)) };
				// Only as far as the mesh draws: the length of the engine's whole list is not known here.
				if (data->rawIndexData)
					copy.indices = { reinterpret_cast<const std::byte*>(data->rawIndexData),
						static_cast<std::size_t>(std::min<std::uint64_t>((std::uint64_t(buffers.firstIndex) + buffers.indexCount) * 2, buffers.indexBytes)) };
				return copy;
			}
			return {};
		}

		void CheckIndices(Mesh& a_mesh, const GeometryBuffers& a_geometry, const Bytes& a_bytes)
		{
			if (!a_bytes.pool.empty() && !a_bytes.indices.empty()) {
				const auto size = std::min(a_bytes.pool.size(), a_bytes.indices.size());
				a_mesh.poolIndices = std::memcmp(a_bytes.pool.data(), a_bytes.indices.data(), size) == 0 ? Check::Good : Check::Bad;
				if (a_mesh.poolIndices == Check::Bad)
					a_mesh.Blame("index pool copy", fmt::format("its index pool range {}+{} is not its index buffer: {}", a_mesh.pool.first, a_mesh.pool.count,
														Difference(a_bytes.pool, a_bytes.indices)));
			}
			const auto drawn = a_bytes.pool.empty() ? a_bytes.indices : a_bytes.pool;
			// The buffer's vertices, not vertexCount: a skin partition counts its own and indexes the whole skin's.
			const std::uint64_t vertices = a_geometry.vertexStride ? (a_bytes.vertices.empty() ? a_geometry.vertexBytes : a_bytes.vertices.size()) / a_geometry.vertexStride : 0;
			if (drawn.empty() || !vertices)
				return;
			const std::uint64_t end = std::uint64_t(a_geometry.firstIndex) + a_geometry.indexCount;
			if (end * 2 > drawn.size()) {
				a_mesh.inRange = Check::Bad;
				a_mesh.Blame("draw", fmt::format("it draws indices {}+{} of {}", a_geometry.firstIndex, a_geometry.indexCount, drawn.size() / 2));
				return;
			}
			std::uint32_t past = 0, highest = 0;
			for (std::uint64_t i = a_geometry.firstIndex; i < end; ++i) {
				const auto index = IndexAt(drawn, i);
				highest = std::max(highest, index);
				past += index >= vertices ? 1u : 0u;
			}
			a_mesh.inRange = past ? Check::Bad : Check::Good;
			if (past)
				a_mesh.Blame("original", fmt::format("{} of its indices name vertices past its {} (the highest {})", past, vertices, highest));
		}

		/** @brief How far the drawn triangles reach from the object's bound, for a rigid mesh with its positions in the vertex buffer. */
		void MeasureExtent(const FrameScene& a_scene, Mesh& a_mesh, const Bytes& a_bytes)
		{
			const auto& buffers = a_scene.tables->geometries[a_mesh.slot];
			const auto* object = a_mesh.objects.empty() ? nullptr : a_scene.FactsOf(a_mesh.objects[0]);
			const auto drawn = a_bytes.pool.empty() ? a_bytes.indices : a_bytes.pool;
			// The vertex description's flags start at bit 44, the positions' first.
			constexpr std::uint64_t kHasPositions = std::uint64_t(1) << 44;
			const std::uint64_t end = std::uint64_t(buffers.firstIndex) + buffers.indexCount;
			if (!object || object->skinned || !(buffers.vertexDesc & kHasPositions) || buffers.vertexStride < 16 || a_bytes.vertices.empty() ||
				drawn.empty() || end * 2 > drawn.size() || !(object->radius > 0.0f))
				return;
			const auto position = [&](std::uint32_t a_index, RE::NiPoint3& a_out) {
				const std::uint64_t at = std::uint64_t(a_index) * buffers.vertexStride;
				if (at + 12 > a_bytes.vertices.size())
					return false;
				float v[3];
				std::memcpy(v, a_bytes.vertices.data() + at, sizeof(v));
				a_out = object->world * RE::NiPoint3(v[0], v[1], v[2]);
				return true;
			};
			float farthest = 0.0f, edge = 0.0f;
			bool broken = false;
			for (std::uint64_t i = buffers.firstIndex; i + 2 < end; i += 3) {
				RE::NiPoint3 corner[3];
				if (!position(IndexAt(drawn, i), corner[0]) || !position(IndexAt(drawn, i + 1), corner[1]) || !position(IndexAt(drawn, i + 2), corner[2]))
					continue;  // past the vertices, which CheckIndices names
				for (std::uint32_t c = 0; c < 3; ++c) {
					const float d = corner[c].GetDistance(object->centre), e = corner[c].GetDistance(corner[(c + 1) % 3]);
					if (!std::isfinite(d)) {
						broken = true;
						continue;
					}
					farthest = std::max(farthest, d);
					if (std::isfinite(e))
						edge = std::max(edge, e);
				}
			}
			a_mesh.farRadii = broken ? std::numeric_limits<float>::infinity() : farthest / object->radius;
			a_mesh.longestEdge = edge / object->radius;
			a_mesh.leavesBound = broken || (farthest > object->radius * kFarRadii && farthest > object->radius + kFarUnits);
		}

		void AddBytes(const Mesh& a_mesh, const char* a_name, ByteSpan a_bytes, std::vector<File>& a_files)
		{
			if (!a_bytes.empty())
				a_files.push_back({ fmt::format("bytes/mesh-{}-{}.bin", a_mesh.slot, a_name), { reinterpret_cast<const char*>(a_bytes.data()), a_bytes.size() } });
		}

		void Keep(const Mesh& a_mesh, const Bytes& a_gpu, Totals& a_totals, std::vector<File>& a_files)
		{
			if (!a_mesh.Failed() && !a_mesh.leavesBound)
				return;
			const std::uint64_t size = a_gpu.vertices.size() + a_gpu.indices.size() + a_gpu.pool.size();
			if (a_totals.keptBytes + size > kKeptBytes) {
				++a_totals.leftOut;
				return;
			}
			a_totals.keptBytes += size;
			AddBytes(a_mesh, "vertices-gpu", a_gpu.vertices, a_files);
			AddBytes(a_mesh, "indices-gpu", a_gpu.indices, a_files);
			if (a_mesh.poolIndices != Check::Good)
				AddBytes(a_mesh, "indices-pool", a_gpu.pool, a_files);
		}
	}

	Mesh& DrawnMeshes::Of(std::uint32_t a_geometry)
	{
		const auto [at, added] = byGeometry.try_emplace(a_geometry, static_cast<std::uint32_t>(meshes.size()));
		if (added)
			meshes.emplace_back().slot = a_geometry;
		return meshes[at->second];
	}

	void DrawnMeshes::Add(std::uint32_t a_geometry, std::uint32_t a_object, std::uint32_t a_pixels)
	{
		auto& mesh = Of(a_geometry);
		if (mesh.objects.empty() || mesh.objects.back() != a_object)
			mesh.objects.push_back(a_object);
		mesh.pixels += a_pixels;
	}

	FrameScene TakeScene()
	{
		FrameScene scene;
		scene.tables = ::SceneRenderer::Scene::FrameView::Get().AcceptedTables();
		if (const auto* pool = Pool(); pool && scene.tables)
			scene.pool = PoolRanges{ .slots = pool->slots, .slotFirst = pool->slotFirst, .indices = pool->indices ? pool->indices->Get() : nullptr };
		return scene;
	}

	bool IsObjectLod(const RE::BSGeometry* a_geometry)
	{
		return a_geometry && a_geometry->GetType().get() == RE::BSGeometry::Type::kSubIndexTriShape;
	}

	DrawnMeshes MeshesOf(FrameScene& a_scene, const ObjectPicture::Picture& a_picture)
	{
		const auto& tables = *a_scene.tables;
		const auto* pool = a_scene.pool ? &*a_scene.pool : nullptr;
		DrawnMeshes drawn;
		drawn.drawMesh.reserve(a_picture.draws.size());
		ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> byFirst;
		if (pool)
			for (std::uint32_t g = 0; g < pool->slotFirst.size() && g < tables.geometries.size(); ++g)
				if (pool->slotFirst[g] != Draws::IndexRanges::kNoRange)
					byFirst.try_emplace(pool->slotFirst[g] + tables.geometries[g].firstIndex, g);
		for (const auto& draw : a_picture.draws) {
			const auto& sequence = draw.sequence;
			const std::uint32_t object = sequence.objectIndex & kObjectIndexMask;
			std::uint32_t mesh = ObjectPicture::kNone, own = ObjectPicture::kNone;
			if (object < tables.objects.size()) {
				own = tables.objects[object].geometryIndex;
				Draws::ForEachDrawnGeometry(tables, own, Draws::DrawnRangesOf(tables, object), [&](std::uint32_t a_slot) {
					if (mesh == ObjectPicture::kNone && DrawsRange(tables, pool, a_slot, sequence))
						mesh = a_slot;
				});
			}
			std::string wrong;
			if (mesh == ObjectPicture::kNone) {
				const auto other = byFirst.find(sequence.firstIndex);
				wrong = fmt::format("draw {} of object {} draws {} indices from the index pool's {}, which is {}", draw.slot, object, sequence.indexCount, sequence.firstIndex,
					other == byFirst.end() ? std::string("no mesh's range") : fmt::format("mesh {}'s", other->second));
				mesh = own;
			}
			if (mesh >= tables.geometries.size()) {
				++drawn.unmatched;
				drawn.drawMesh.push_back(ObjectPicture::kNone);
				continue;
			}
			drawn.drawMesh.push_back(mesh);
			drawn.Add(mesh, object, draw.pixels);
			const auto& geometry = tables.geometries[mesh];
			const auto& ref = sequence.vertexBufferRef;
			if (wrong.empty() && (ref.viewSlot != geometry.vertexRef.viewSlot || ref.byteOffset != geometry.vertexRef.byteOffset || sequence.vertexStride != geometry.vertexStride))
				wrong = fmt::format("draw {} of object {} reads vertices at {}:{} with stride {}, and the mesh has them at {}:{} with {}", draw.slot, object, ref.viewSlot,
					ref.byteOffset, sequence.vertexStride, geometry.vertexRef.viewSlot, geometry.vertexRef.byteOffset, geometry.vertexStride);
			auto& entry = drawn.Of(mesh);
			if (wrong.empty()) {
				if (entry.draw == Check::None)
					entry.draw = Check::Good;
			} else {
				entry.draw = Check::Bad;
				entry.Blame("draw", wrong);
			}
		}
		DescribeAll(a_scene, drawn);
		return drawn;
	}

	DrawnMeshes MeshesInSets(FrameScene& a_scene)
	{
		const auto& tables = *a_scene.tables;
		DrawnMeshes drawn;
		for (std::uint32_t object = 0; object < tables.objects.size() && object < tables.setPhases.size() && object < tables.objectGeometry.size(); ++object)
			if (tables.setPhases[object] && tables.objectGeometry[object])
				Draws::ForEachDrawnGeometry(tables, tables.objects[object].geometryIndex, Draws::DrawnRangesOf(tables, object),
					[&](std::uint32_t a_slot) { drawn.Add(a_slot, object, 0); });
		DescribeAll(a_scene, drawn);
		return drawn;
	}

	Batch ReadMeshes(const FrameScene& a_scene, const std::vector<Mesh>& a_meshes, std::size_t a_begin)
	{
		Batch batch{ .begin = a_begin, .end = a_begin };
		std::vector<::RenderGraph::HostCopy::Part> parts;
		std::unordered_map<const org::Range*, std::uint64_t> placed;
		std::uint64_t bytes = 0;
		const auto add = [&](std::shared_ptr<org::Buffer> a_from, std::uint64_t a_offset, std::uint64_t a_bytes) {
			parts.push_back({ std::move(a_from), a_offset, a_bytes });
			bytes += a_bytes;
			return static_cast<std::uint64_t>(parts.size() - 1);
		};
		const auto source = [&](const std::shared_ptr<const org::Range>& a_range) {
			if (!a_range)
				return Batch::kNowhere;
			const auto [at, added] = placed.try_emplace(a_range.get(), 0);
			if (added)
				at->second = add(a_range->Resource(), a_range->Offset(), a_range->Size());
			return at->second;
		};
		for (; batch.end < a_meshes.size() && (batch.end == a_begin || bytes < kBatchBytes); ++batch.end) {
			const auto& mesh = a_meshes[batch.end];
			Batch::Place place{ source(mesh.vertexRange), source(mesh.indexRange) };
			if (a_scene.pool && a_scene.pool->indices && mesh.pool.first != Draws::IndexRanges::kNoRange && mesh.pool.count)
				place.pool = add(a_scene.pool->indices, std::uint64_t(mesh.pool.first) * 2, std::uint64_t(mesh.pool.count) * 2);
			batch.places.push_back(place);
		}
		if (!parts.empty())
			batch.copy = ::RenderGraph::HostCopy::Submit("cs.dclf.mesh-capture", std::move(parts));
		return batch;
	}

	void CheckMeshes(const FrameScene& a_scene, std::vector<Mesh>& a_meshes, const Batch& a_batch, Totals& a_totals, std::vector<File>& a_files, std::vector<Suspect>& a_suspects)
	{
		a_totals.bytes += a_batch.copy ? a_batch.copy->Size() : 0;
		for (std::size_t i = a_batch.begin; i < a_batch.end; ++i) {
			auto& mesh = a_meshes[i];
			const auto& geometry = a_scene.tables->geometries[mesh.slot];
			const auto& place = a_batch.places[i - a_batch.begin];
			const auto part = [&](std::uint64_t a_at, std::uint64_t a_size) {
				if (a_at == Batch::kNowhere)
					return ByteSpan();
				const auto bytes = a_batch.copy->Bytes(static_cast<std::size_t>(a_at));
				return bytes.first(static_cast<std::size_t>(std::min<std::uint64_t>(a_size, bytes.size())));
			};
			const Bytes gpu{ part(place.vertices, BytesOf(mesh.vertexRange, geometry.vertexBytes)),
				part(place.indices, BytesOf(mesh.indexRange, geometry.indexBytes)),
				part(place.pool, std::min<std::uint64_t>(mesh.pool.bytes, std::uint64_t(mesh.pool.count) * 2)) };
			mesh.vertices = CheckSource(mesh, gpu.vertices, mesh.vertexRange, "vertices");
			mesh.indices = CheckSource(mesh, gpu.indices, mesh.indexRange, "indices");
			CheckIndices(mesh, geometry, gpu);
			MeasureExtent(a_scene, mesh, gpu);
			a_totals.failed += mesh.Failed() ? 1u : 0u;
			Keep(mesh, gpu, a_totals, a_files);
			if (mesh.Failed() || mesh.leavesBound) {
				const std::uint64_t size = gpu.vertices.size() + gpu.indices.size();
				if (a_totals.suspectBytes + size > kKeptBytes) {
					++a_totals.notCompared;
					continue;
				}
				a_totals.suspectBytes += size;
				a_suspects.push_back({ i, { gpu.vertices.begin(), gpu.vertices.end() }, { gpu.indices.begin(), gpu.indices.end() } });
			}
		}
	}

	void CompareWithEngine(const FrameScene& a_scene, std::vector<Mesh>& a_meshes, const std::vector<Suspect>& a_suspects, Totals& a_totals, std::vector<File>& a_files)
	{
		const auto& now = ::SceneRenderer::Scene::FrameView::Get().GetTables();
		for (const auto& suspect : a_suspects) {
			auto& mesh = a_meshes[suspect.mesh];
			const auto engine = EngineCopyOf(*a_scene.tables, now, mesh);
			const auto compare = [&](ByteSpan a_gpu, ByteSpan a_engine, const char* a_what, const char* a_file, const char*& a_state, Check a_check) {
				if (a_engine.empty() || a_gpu.empty())
					return;
				a_state = a_engine.size() <= a_gpu.size() && std::memcmp(a_engine.data(), a_gpu.data(), a_engine.size()) == 0 ? kSame : "differs";
				if (a_state == kSame)
					return;
				if (a_check == Check::Bad)
					mesh.detail += fmt::format("; its {} against the engine's copy: {}", a_what, Difference(a_gpu, a_engine));
				if (a_totals.keptBytes + a_engine.size() <= kKeptBytes) {
					a_totals.keptBytes += a_engine.size();
					AddBytes(mesh, a_file, a_engine, a_files);
				}
			};
			compare(suspect.vertices, engine.vertices, "vertices", "vertices-engine", mesh.engineVertices, mesh.vertices);
			compare(suspect.indices, engine.indices, "indices", "indices-engine", mesh.engineIndices, mesh.indices);
		}
	}
}
