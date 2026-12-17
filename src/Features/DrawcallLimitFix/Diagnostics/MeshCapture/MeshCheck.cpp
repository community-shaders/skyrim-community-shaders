// Which meshes a frame drew, and whether their bytes on the GPU are still the engine's. See MeshCheck.h.

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCheck.h"
#include "Features/DrawcallLimitFix/Core/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Core/Gpu/GpuResources.h"
#include "Features/DrawcallLimitFix/Core/Render/Internal.h"
#include "Features/DrawcallLimitFix/Core/Render/Payload/Geometry.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"

#include "RenderGraph/RenderGraphRuntime.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Resources/Buffers/Buffer.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <stdexcept>
#include <unordered_map>

namespace DCLF::Diagnostics::MeshCapture
{
	namespace
	{
		namespace History = ::RenderGraph::Engine::Buffers::GeometryHistory;
		using Clock = std::chrono::steady_clock;
		using ByteSpan = std::span<const std::byte>;

		constexpr const char* kSame = "same";
		constexpr std::uint64_t kBatchBytes = 64ull << 20;
		// The kept bytes: at most the first of drawn object LOD that passes, at most the second in all.
		constexpr std::uint64_t kLodBytes = 24ull << 20, kKeptBytes = 192ull << 20;
		// A corner this far from its object's bound, in radii and in units past it, is noted.
		constexpr float kFarRadii = 1.5f, kFarUnits = 64.0f;

		double MsSince(Clock::time_point a_start) { return std::chrono::duration<double, std::milli>(Clock::now() - a_start).count(); }

		/** @brief Copies between buffers on a command list of its own, and waits for it. Throws on failure. */
		class Copier
		{
		public:
			Copier() :
				device(org::host::Device(*RenderGraphRuntime::Get().Host()))
			{
				if (rhi::Failed(device.CreateTimeline(timeline, 0, "cs.dclf.mesh-capture")))
					throw std::runtime_error("no timeline for the copies");
			}
			struct Region
			{
				rhi::ResourceHandle to, from;
				std::uint64_t toOffset = 0, fromOffset = 0, bytes = 0;
			};
			void Copy(std::span<const Region> a_regions)
			{
				rhi::CommandAllocatorPtr allocator;
				rhi::CommandListPtr list;
				if (rhi::Failed(device.CreateCommandAllocator(rhi::QueueKind::Graphics, allocator)) ||
					rhi::Failed(device.CreateCommandList(rhi::QueueKind::Graphics, allocator.Get(), list)))
					throw std::runtime_error("no command list for the copies");
				const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
				rhi::BarrierBatch barriers;
				barriers.globals = { &barrier, 1 };
				list->Barriers(barriers);
				for (const auto& region : a_regions)
					list->CopyBufferRegion(region.to, region.toOffset, region.from, region.fromOffset, region.bytes);
				list->Barriers(barriers);
				list->End();
				const rhi::CommandList commands = list.Get();
				const rhi::TimelinePoint point{ timeline->GetHandle(), ++value };
				rhi::SubmitDesc submit;
				submit.signals = { &point, 1 };
				if (rhi::Failed(device.GetQueue(rhi::QueueKind::Graphics).Submit({ &commands, 1 }, submit)))
					throw std::runtime_error("the copies were not submitted");
				if (rhi::Failed(timeline->HostWait(value, kGpuTimeoutMs)))
					throw std::runtime_error("the copies did not finish in time");
			}

		private:
			rhi::Device device;
			rhi::TimelinePtr timeline;
			std::uint64_t value = 0;
		};

		std::shared_ptr<org::Buffer> HostBuffer(std::uint64_t a_bytes, rhi::HeapType a_heap, const char* a_name)
		{
			auto buffer = org::Buffer::CreateShared(rhi::ContentLifetime::Transient, a_heap, a_bytes);
			buffer->SetName(a_name);
			return buffer;
		}

		std::byte* Map(const std::shared_ptr<org::Buffer>& a_buffer)
		{
			void* data = nullptr;
			a_buffer->GetAPIResource().Map(&data);
			if (!data)
				throw std::runtime_error("a host copy could not be mapped");
			return static_cast<std::byte*>(data);
		}

		rhi::ResourceHandle HandleOf(const org::Range& a_range) { return a_range.Resource()->GetAPIResource().GetHandle(); }

		/** @brief The bytes a buffer was made with. Its range is rounded up. */
		std::uint64_t BytesOf(const std::shared_ptr<const org::Range>& a_range, const std::optional<History::Record>& a_record, std::uint64_t a_bytes)
		{
			return a_range ? std::min<std::uint64_t>(a_record ? a_record->bytes : a_bytes, a_range->Size()) : 0;
		}

		/** @brief Whether a geometry slot's range in the index pool is what a_sequence draws. */
		bool DrawsRange(const SceneTables& a_tables, const Draws::IndexPool* a_pool, std::uint32_t a_slot, const DrawSequence& a_sequence)
		{
			if (!a_pool || a_slot >= a_pool->slotFirst.size() || a_slot >= a_tables.geometries.size() || a_pool->slotFirst[a_slot] == Draws::IndexRanges::kNoRange)
				return false;
			const auto& geometry = a_tables.geometries[a_slot];
			return a_pool->slotFirst[a_slot] + geometry.firstIndex == a_sequence.firstIndex && geometry.indexCount == a_sequence.indexCount;
		}

		/** @brief Fills in where a mesh's bytes lie and what the history has of them. */
		void Describe(const SceneTables& a_tables, const Draws::IndexPool* a_pool, Mesh& a_mesh)
		{
			const auto& geometry = a_tables.geometries[a_mesh.slot];
			if (a_mesh.slot < a_tables.geometryImports.size()) {
				const auto& import = a_tables.geometryImports[a_mesh.slot];
				a_mesh.vertexRange = GpuResources::RangeOf(import.vertexOwner);
				a_mesh.indexRange = GpuResources::RangeOf(import.indexOwner);
				a_mesh.vertexContents = GpuResources::ContentsOf(import.vertexOwner);
			}
			a_mesh.vertexRecord = History::Find(a_mesh.vertexContents);
			a_mesh.indexRecord = History::Find(geometry.indexContents);
			if (a_pool && a_mesh.slot < a_pool->slots.size())
				a_mesh.pool = a_pool->slots[a_mesh.slot];
			for (const auto object : a_mesh.objects)
				a_mesh.lod = a_mesh.lod || (object < a_tables.objectGeometry.size() && IsObjectLod(a_tables.objectGeometry[object]));
		}

		void DescribeAll(const SceneTables& a_tables, const Draws::IndexPool* a_pool, DrawnMeshes& a_drawn)
		{
			for (auto& mesh : a_drawn.meshes)
				Describe(a_tables, a_pool, mesh);
		}

		/** @brief A mesh's bytes. Empty for what there is none of. */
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

		/** @brief The engine's own copy of the mesh, where one of its objects' shapes keeps one for these buffers. */
		Bytes EngineCopyOf(const SceneTables& a_tables, const Mesh& a_mesh)
		{
			const auto& buffers = a_tables.geometries[a_mesh.slot];
			for (const auto object : a_mesh.objects) {
				const auto* geometry = object < a_tables.objectGeometry.size() ? a_tables.objectGeometry[object] : nullptr;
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

		/** @brief A buffer's bytes on the GPU against the checksum it was made with. */
		Check CheckSource(Mesh& a_mesh, ByteSpan a_gpu, ByteSpan a_engine, const std::optional<History::Record>& a_record, const char* a_what, const char*& a_engineState)
		{
			if (a_gpu.empty())
				return Check::None;
			if (!a_engine.empty())
				a_engineState = a_engine.size() <= a_gpu.size() && std::memcmp(a_engine.data(), a_gpu.data(), a_engine.size()) == 0 ? kSame : "differs";
			if (!a_record)
				return Check::None;
			if (History::Checksum(a_gpu.data(), a_gpu.size()) == a_record->checksum)
				return Check::Good;
			const auto against = a_engine.empty() ? std::string("the engine keeps no copy to compare") : "against the engine's copy " + Difference(a_gpu, a_engine);
			a_mesh.Blame(a_record->moves ? "move" : "upload",
				fmt::format("its {} on the GPU are not those the engine gave at frame {} ({}; {})", a_what, a_record->frame, against,
					a_record->moves ? fmt::format("the pool has moved them {} times", a_record->moves) : std::string("the pool never moved them: the upload, or a later write over them")));
			return Check::Bad;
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
		void MeasureExtent(const SceneTables& a_tables, Mesh& a_mesh, const Bytes& a_bytes)
		{
			const auto& buffers = a_tables.geometries[a_mesh.slot];
			const auto* geometry = a_mesh.objects.empty() || a_mesh.objects[0] >= a_tables.objectGeometry.size() ? nullptr : a_tables.objectGeometry[a_mesh.objects[0]];
			const auto drawn = a_bytes.pool.empty() ? a_bytes.indices : a_bytes.pool;
			// The vertex description's flags start at bit 44, the positions' first.
			constexpr std::uint64_t kHasPositions = std::uint64_t(1) << 44;
			const std::uint64_t end = std::uint64_t(buffers.firstIndex) + buffers.indexCount;
			if (!geometry || geometry->GetGeometryRuntimeData().skinInstance || !(buffers.vertexDesc & kHasPositions) || buffers.vertexStride < 16 || a_bytes.vertices.empty() ||
				drawn.empty() || end * 2 > drawn.size() || !(geometry->worldBound.radius > 0.0f))
				return;
			const auto position = [&](std::uint32_t a_index, RE::NiPoint3& a_out) {
				const std::uint64_t at = std::uint64_t(a_index) * buffers.vertexStride;
				if (at + 12 > a_bytes.vertices.size())
					return false;
				float v[3];
				std::memcpy(v, a_bytes.vertices.data() + at, sizeof(v));
				a_out = geometry->world * RE::NiPoint3(v[0], v[1], v[2]);
				return true;
			};
			const auto distance = [](const RE::NiPoint3& a_a, const RE::NiPoint3& a_b) {
				const float x = a_a.x - a_b.x, y = a_a.y - a_b.y, z = a_a.z - a_b.z;
				return std::sqrt(x * x + y * y + z * z);
			};
			const auto& bound = geometry->worldBound;
			float farthest = 0.0f, edge = 0.0f;
			bool broken = false;
			for (std::uint64_t i = buffers.firstIndex; i + 2 < end; i += 3) {
				RE::NiPoint3 corner[3];
				if (!position(IndexAt(drawn, i), corner[0]) || !position(IndexAt(drawn, i + 1), corner[1]) || !position(IndexAt(drawn, i + 2), corner[2]))
					continue;  // past the vertices, which CheckIndices names
				for (std::uint32_t c = 0; c < 3; ++c) {
					const float d = distance(corner[c], bound.center), e = distance(corner[c], corner[(c + 1) % 3]);
					if (!std::isfinite(d)) {
						broken = true;
						continue;
					}
					farthest = std::max(farthest, d);
					if (std::isfinite(e))
						edge = std::max(edge, e);
				}
			}
			a_mesh.farRadii = broken ? std::numeric_limits<float>::infinity() : farthest / bound.radius;
			a_mesh.longestEdge = edge / bound.radius;
			a_mesh.leavesBound = broken || (farthest > bound.radius * kFarRadii && farthest > bound.radius + kFarUnits);
		}

		void Keep(const Mesh& a_mesh, const Bytes& a_gpu, const Bytes& a_engine, Totals& a_totals, std::vector<File>& a_files)
		{
			const bool suspect = a_mesh.Failed() || a_mesh.leavesBound;
			if (!suspect && !a_mesh.lod)
				return;
			const std::uint64_t size = a_gpu.vertices.size() + a_gpu.indices.size() + (suspect ? a_gpu.pool.size() + a_engine.vertices.size() + a_engine.indices.size() : 0);
			if (a_totals.keptBytes + size > kKeptBytes || (!suspect && a_totals.lodBytes + size > kLodBytes)) {
				++a_totals.leftOut;
				return;
			}
			a_totals.keptBytes += size;
			a_totals.lodBytes += suspect ? 0 : size;
			const auto add = [&](const char* a_name, ByteSpan a_bytes) {
				if (!a_bytes.empty())
					a_files.push_back({ fmt::format("bytes/mesh-{}-{}.bin", a_mesh.slot, a_name), { a_bytes.begin(), a_bytes.end() } });
			};
			add("vertices-gpu", a_gpu.vertices);
			add("indices-gpu", a_gpu.indices);
			if (a_mesh.poolIndices != Check::Good)
				add("indices-pool", a_gpu.pool);
			if (a_mesh.engineVertices != kSame)
				add("vertices-engine", a_engine.vertices);
			if (a_mesh.engineIndices != kSame)
				add("indices-engine", a_engine.indices);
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

	void WaitForGpu(const char* a_why)
	{
		auto& runtime = RenderGraphRuntime::Get();
		auto* host = runtime.Host();
		if (!host)
			throw std::runtime_error("the render graph is gone");
		runtime.FlushPendingStreamWork();
		runtime.DrainSubmissions(a_why, true);
		if (!org::host::SubmittedPoint(*host).Wait(kGpuTimeoutMs))
			throw std::runtime_error("the GPU did not finish its work in time");
	}

	std::vector<std::byte> ReadBuffer(const std::shared_ptr<org::Buffer>& a_buffer, std::uint64_t a_offset, std::uint64_t a_bytes)
	{
		std::vector<std::byte> out;
		if (!a_buffer || !a_bytes)
			return out;
		if (a_offset + a_bytes > a_buffer->GetSize())
			throw std::runtime_error("the read runs past the buffer");
		const auto host = HostBuffer(a_bytes, rhi::HeapType::Readback, "cs.dclf.capture.read");
		const Copier::Region region{ host->GetAPIResource().GetHandle(), a_buffer->GetAPIResource().GetHandle(), 0, a_offset, a_bytes };
		Copier().Copy({ &region, 1 });
		out.resize(a_bytes);
		std::memcpy(out.data(), Map(host), a_bytes);
		host->GetAPIResource().Unmap(0, 0);
		return out;
	}

	bool IsObjectLod(const RE::BSGeometry* a_geometry)
	{
		return a_geometry && a_geometry->GetType().get() == RE::BSGeometry::Type::kSubIndexTriShape;
	}

	const Draws::IndexPool* Pool()
	{
		const auto* draws = DrawsView::Find();
		return draws && draws->resources ? draws->resources->pool.get() : nullptr;
	}

	DrawnMeshes MeshesOf(const SceneTables& a_tables, const Draws::IndexPool* a_pool, const ObjectPicture::Picture& a_picture)
	{
		DrawnMeshes drawn;
		drawn.drawMesh.reserve(a_picture.draws.size());
		ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> byFirst;
		if (a_pool)
			for (std::uint32_t g = 0; g < a_pool->slotFirst.size() && g < a_tables.geometries.size(); ++g)
				if (a_pool->slotFirst[g] != Draws::IndexRanges::kNoRange)
					byFirst.try_emplace(a_pool->slotFirst[g] + a_tables.geometries[g].firstIndex, g);
		for (const auto& draw : a_picture.draws) {
			const auto& sequence = draw.sequence;
			const std::uint32_t object = sequence.objectIndex & 0x03FFFFFFu;
			std::uint32_t mesh = ObjectPicture::kNone, own = ObjectPicture::kNone;
			if (object < a_tables.objects.size()) {
				own = a_tables.objects[object].geometryIndex;
				Draws::ForEachDrawnGeometry(a_tables, own, Draws::PartitionsOf(a_tables, object), [&](std::uint32_t a_slot) {
					if (mesh == ObjectPicture::kNone && DrawsRange(a_tables, a_pool, a_slot, sequence))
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
			if (mesh >= a_tables.geometries.size()) {
				++drawn.unmatched;
				drawn.drawMesh.push_back(ObjectPicture::kNone);
				continue;
			}
			drawn.drawMesh.push_back(mesh);
			drawn.Add(mesh, object, draw.pixels);
			const auto& geometry = a_tables.geometries[mesh];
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
		DescribeAll(a_tables, a_pool, drawn);
		return drawn;
	}

	DrawnMeshes MeshesInSets(const SceneTables& a_tables, const Draws::IndexPool* a_pool)
	{
		DrawnMeshes drawn;
		for (std::uint32_t object = 0; object < a_tables.objects.size() && object < a_tables.setPhases.size() && object < a_tables.objectGeometry.size(); ++object)
			if (a_tables.setPhases[object] && a_tables.objectGeometry[object])
				Draws::ForEachDrawnGeometry(a_tables, a_tables.objects[object].geometryIndex, Draws::PartitionsOf(a_tables, object),
					[&](std::uint32_t a_slot) { drawn.Add(a_slot, object, 0); });
		DescribeAll(a_tables, a_pool, drawn);
		return drawn;
	}

	Totals CheckMeshes(const SceneTables& a_tables, const Draws::IndexPool* a_pool, std::vector<Mesh>& a_meshes, std::vector<File>& a_files)
	{
		Totals totals;
		Copier copier;
		const auto pool = a_pool && a_pool->indices ? a_pool->indices->Get() : nullptr;
		constexpr std::uint64_t kNowhere = ~0ull;
		struct Place
		{
			std::uint64_t vertices = kNowhere, indices = kNowhere, pool = kNowhere;
		};
		std::shared_ptr<org::Buffer> host;
		std::uint64_t capacity = 0;
		std::vector<std::byte> bytes;
		for (std::size_t begin = 0; begin < a_meshes.size();) {
			std::vector<Copier::Region> regions;
			std::vector<Place> places;
			std::unordered_map<const org::Range*, std::uint64_t> placed;
			std::uint64_t used = 0;
			const auto room = [&](std::uint64_t a_bytes) {
				const auto at = used;
				used += (a_bytes + 63) & ~std::uint64_t(63);
				return at;
			};
			const auto source = [&](const std::shared_ptr<const org::Range>& a_range) {
				if (!a_range)
					return kNowhere;
				const auto [at, added] = placed.try_emplace(a_range.get(), 0);
				if (added) {
					at->second = room(a_range->Size());
					regions.push_back({ {}, HandleOf(*a_range), at->second, a_range->Offset(), a_range->Size() });
				}
				return at->second;
			};
			std::size_t end = begin;
			for (; end < a_meshes.size() && (end == begin || used < kBatchBytes); ++end) {
				const auto& mesh = a_meshes[end];
				Place place{ source(mesh.vertexRange), source(mesh.indexRange), kNowhere };
				if (pool && mesh.pool.first != Draws::IndexRanges::kNoRange && mesh.pool.count) {
					const std::uint64_t size = std::uint64_t(mesh.pool.count) * 2;
					place.pool = room(size);
					regions.push_back({ {}, pool->GetAPIResource().GetHandle(), place.pool, std::uint64_t(mesh.pool.first) * 2, size });
				}
				places.push_back(place);
			}
			const auto copyStart = Clock::now();
			if (!regions.empty()) {
				if (used > capacity) {
					capacity = std::max(used, kBatchBytes);
					host = HostBuffer(capacity, rhi::HeapType::Readback, "cs.dclf.mesh-capture.host");
				}
				for (auto& region : regions)
					region.to = host->GetAPIResource().GetHandle();
				copier.Copy(regions);
				bytes.resize(used);
				std::memcpy(bytes.data(), Map(host), used);
				host->GetAPIResource().Unmap(0, 0);
			}
			totals.copyMs += MsSince(copyStart);
			totals.bytes += used;
			const auto checkStart = Clock::now();
			for (std::size_t i = begin; i < end; ++i) {
				auto& mesh = a_meshes[i];
				const auto& geometry = a_tables.geometries[mesh.slot];
				const auto& place = places[i - begin];
				const auto part = [&](std::uint64_t a_at, std::uint64_t a_size) {
					return a_at == kNowhere ? ByteSpan() : ByteSpan(bytes).subspan(static_cast<std::size_t>(a_at), static_cast<std::size_t>(a_size));
				};
				const Bytes gpu{ part(place.vertices, BytesOf(mesh.vertexRange, mesh.vertexRecord, geometry.vertexBytes)),
					part(place.indices, BytesOf(mesh.indexRange, mesh.indexRecord, geometry.indexBytes)),
					part(place.pool, std::min<std::uint64_t>(mesh.pool.bytes, std::uint64_t(mesh.pool.count) * 2)) };
				const auto engine = EngineCopyOf(a_tables, mesh);
				mesh.vertices = CheckSource(mesh, gpu.vertices, engine.vertices, mesh.vertexRecord, "vertices", mesh.engineVertices);
				mesh.indices = CheckSource(mesh, gpu.indices, engine.indices, mesh.indexRecord, "indices", mesh.engineIndices);
				CheckIndices(mesh, geometry, gpu);
				MeasureExtent(a_tables, mesh, gpu);
				totals.failed += mesh.Failed() ? 1u : 0u;
				Keep(mesh, gpu, engine, totals, a_files);
			}
			totals.checkMs += MsSince(checkStart);
			begin = end;
		}
		return totals;
	}

	std::string Damage(const SceneTables& a_tables, const Draws::IndexPool* a_pool, const DrawnMeshes& a_drawn, const std::string& a_what)
	{
		const Mesh* target = nullptr;
		for (const auto& mesh : a_drawn.meshes)
			if (mesh.lod && mesh.pixels && mesh.vertexRange && mesh.pool.first != Draws::IndexRanges::kNoRange && (!target || mesh.pixels > target->pixels))
				target = &mesh;
		if (!target)
			return "nothing: no object LOD is drawn here";
		const auto& geometry = a_tables.geometries[target->slot];
		const bool index = a_what == "index";
		const auto buffer = index ? a_pool->indices->Get()->GetAPIResource().GetHandle() : HandleOf(*target->vertexRange);
		const std::uint64_t offset = index ? std::uint64_t(target->pool.first) * 2 : target->vertexRange->Offset();
		const std::uint64_t size = index ? std::uint64_t(target->pool.count) * 2 : std::uint64_t(geometry.vertexCount) * geometry.vertexStride;
		const auto back = HostBuffer(size, rhi::HeapType::Readback, "cs.dclf.mesh-capture.damage-host");
		const auto upload = HostBuffer(size, rhi::HeapType::Upload, "cs.dclf.mesh-capture.damage");
		Copier copier;
		const Copier::Region read{ back->GetAPIResource().GetHandle(), buffer, 0, offset, size };
		copier.Copy({ &read, 1 });
		const auto* from = Map(back);
		auto* to = Map(upload);
		std::memcpy(to, from, size);
		// Every element stays a valid one of the mesh, in another's place.
		const std::uint64_t first = index ? geometry.firstIndex : 0, count = index ? geometry.indexCount : geometry.vertexCount;
		const std::uint64_t stride = index ? 2 : geometry.vertexStride;
		for (std::uint64_t i = 0; i < count; ++i)
			std::memcpy(to + (first + i) * stride, from + (first + (i * 7919 + 13) % count) * stride, stride);
		back->GetAPIResource().Unmap(0, 0);
		upload->GetAPIResource().Unmap(0, size);
		const Copier::Region write{ buffer, upload->GetAPIResource().GetHandle(), offset, 0, size };
		copier.Copy({ &write, 1 });
		return fmt::format("shuffled {} of mesh {} (object {}, {} pixels)", index ? "the index pool's indices" : "the geometry pool's vertices", target->slot, target->objects[0],
			target->pixels);
	}
}
