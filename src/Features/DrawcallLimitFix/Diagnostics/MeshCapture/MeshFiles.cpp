#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCheck.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshHistory.h"

#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/CodeCheck.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"
#include "SceneRenderer/Gpu/SceneTreeQueries.h"
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <fmt/ranges.h>

#include <algorithm>
#include <map>
#include <span>

namespace DCLF::Diagnostics::MeshCapture
{
	namespace
	{
		namespace Buffers = ::RenderGraph::Engine::Buffers;
		constexpr double kMB = 1048576.0;

		const char* Name(Check a_check) { return a_check == Check::None ? "-" : a_check == Check::Good ? "good" :
		                                                                                                 "BAD"; }

		std::uint32_t MovesOf(const std::shared_ptr<const org::Range>& a_range)
		{
			const auto* origin = a_range ? a_range->Origin() : nullptr;
			return origin ? origin->moves.load(std::memory_order_relaxed) : 0u;
		}

		std::string ObjectsText(const FrameScene& a_scene, const DrawnMeshes& a_drawn)
		{
			const auto& tables = *a_scene.tables;
			std::map<std::uint32_t, std::vector<std::uint32_t>> objects;
			for (const auto& mesh : a_drawn.meshes)
				for (const auto object : mesh.objects)
					objects[object].push_back(mesh.slot);
			std::string text = "object\tmeshes\tobject LOD\towner\tname < parents\ttype\tflags\tbound x\tbound y\tbound z\tbound radius\tworld (3 rows)\tdrawn index ranges\tmaterial\tthe shape's mesh\n";
			for (const auto& [object, meshes] : objects) {
				const auto slots = fmt::format("{}", fmt::join(meshes, ","));
				std::string ranges;
				for (const auto slot : meshes)
					ranges += fmt::format("{}{}+{}", ranges.empty() ? "" : ",", tables.geometries[slot].firstIndex, tables.geometries[slot].indexCount);
				const auto* shape = object < tables.objectGeometry.size() ? tables.objectGeometry[object] : nullptr;
				const auto* known = a_scene.FactsOf(object);
				if (!shape || !known) {
					text += fmt::format("{}\t{}\t0\t-\t({})\t-\t-\t0\t0\t0\t0\t-\t{}\t-\t-\n", object, slots, shape ? "gone since the frame" : "no shape in the tables", ranges);
					continue;
				}
				ScenePublish::ChainFacts facts;
				(void)ScenePublish::ChainFactsOf(shape, facts);
				const auto& world = known->world;
				const float translate[3] = { world.translate.x, world.translate.y, world.translate.z };
				std::string rows;
				for (std::uint32_t r = 0; r < 3; ++r)
					rows += fmt::format("{}{:.6g} {:.6g} {:.6g} {:.6g}", r ? " | " : "", world.rotate.entry[r][0] * world.scale, world.rotate.entry[r][1] * world.scale,
						world.rotate.entry[r][2] * world.scale, translate[r]);
				text += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{:#x}\t{:.1f}\t{:.1f}\t{:.1f}\t{:.1f}\t{}\t{}\t{}: {}, pixel descriptor {:08X}\t{}\n", object, slots, known->lod ? 1 : 0,
					facts.ownerID ? fmt::format("{} {:08X}", RE::FormTypeToString(facts.ownerType), facts.ownerID) : std::string("-"), known->chain, known->type,
					tables.objects[object].flags, known->centre.x, known->centre.y, known->centre.z, known->radius, rows, ranges, tables.objects[object].materialIndex, known->material,
					tables.objects[object].pipelineIndex < tables.pipelines.size() ? tables.pipelines[tables.objects[object].pipelineIndex].pixelDescriptor : 0u, known->ownMesh);
			}
			return text;
		}

		std::string MeshesText(const SceneTables& a_tables, const DrawnMeshes& a_drawn)
		{
			std::string text =
				"mesh\tobjects\tpixels\tobject LOD\tresult\tstep\tvertices\tindices\tindex pool\tdraw\tindices in range\tfarthest corner (radii)\tlongest edge (radii)\t"
				"leaves its bound\tengine's vertices\tengine's indices\tvertex contents\tindex contents\tvertices at\tindices at\tvertex bytes\tindex bytes\tstride\tvertex count\t"
				"first index\tindex count\tpool first\tpool count\tmoves\tvertex description\tdetail\n";
			for (const auto& mesh : a_drawn.meshes) {
				const auto& g = a_tables.geometries[mesh.slot];
				text += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.2f}\t{:.2f}\t{}\t{}\t{}\t", mesh.slot, fmt::join(mesh.objects, ","), mesh.pixels, mesh.lod ? 1 : 0,
					mesh.Failed() ? "FAILED" : "good", mesh.step.empty() ? "-" : mesh.step, Name(mesh.vertices), Name(mesh.indices), Name(mesh.poolIndices), Name(mesh.draw),
					Name(mesh.inRange), mesh.farRadii, mesh.longestEdge, mesh.leavesBound ? 1 : 0, mesh.engineVertices, mesh.engineIndices);
				text += fmt::format("{}\t{}\t{}:{}\t{}:{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:#x}\t{}\n", mesh.vertexContents, g.indexContents, g.vertexRef.viewSlot,
					g.vertexRef.byteOffset, g.indexRef.viewSlot, g.indexRef.byteOffset, g.vertexBytes, g.indexBytes, g.vertexStride, g.vertexCount, g.firstIndex, g.indexCount,
					mesh.pool.first, mesh.pool.count, MovesOf(mesh.vertexRange) + MovesOf(mesh.indexRange), g.vertexDesc,
					mesh.detail);
			}
			return text;
		}

		void AddPicture(const ObjectPicture::Picture& a_picture, const DrawnMeshes& a_drawn, std::vector<File>& a_files)
		{
			std::string text = "draw,phase,object,mesh,pixels,index count,first index,first instance,vertices view,vertices offset,vertex stride\n";
			for (std::size_t i = 0; i < a_picture.draws.size(); ++i) {
				const auto& draw = a_picture.draws[i];
				const auto& s = draw.sequence;
				const auto mesh = a_drawn.drawMesh[i] == ObjectPicture::kNone ? -1ll : static_cast<long long>(a_drawn.drawMesh[i]);
				text += fmt::format("{},{},{},{},{},{},{},{},{},{},{}\n", draw.slot, draw.phaseTwo ? 2 : 1, s.objectIndex & kObjectIndexMask, mesh, draw.pixels, s.indexCount,
					s.firstIndex, s.firstInstance, s.vertexBufferRef.viewSlot, s.vertexBufferRef.byteOffset, s.vertexStride);
			}
			a_files.push_back({ "draws.csv", text });
			auto& file = a_files.emplace_back(File{ "object-picture.bin", {} });
			for (const auto* plane : { &a_picture.draw, &a_picture.triangle, &a_picture.depth }) {
				const auto bytes = std::as_bytes(std::span(*plane));
				file.bytes.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
			}
		}

		/** @brief Whether the range in the index pool was copied from the index buffer the tables draw the mesh with. */
		std::string PoolSource(const FrameScene& a_scene, std::uint32_t a_mesh)
		{
			if (!a_scene.pool || a_mesh >= a_scene.pool->slots.size() || a_scene.pool->slots[a_mesh].first == Draws::IndexRanges::kNoRange)
				return "no range";
			const auto held = a_scene.pool->slots[a_mesh].contents;
			return held == a_scene.tables->geometries[a_mesh].indexContents ? "same" : fmt::format("DIFFERS: contents {}", held);
		}

		std::string StaleText(const FrameScene& a_scene)
		{
			std::string text = "object\tmesh\tdrawn\tname < parents\tx\ty\tz\tthe shape's mesh\tindex pool\n";
			for (const auto& [object, facts] : a_scene.stale)
				text += fmt::format("{}\t{}\t{}\t{}\t{:.1f}\t{:.1f}\t{:.1f}\t{}\t{}\n", object, a_scene.tables->objects[object].geometryIndex, a_scene.objects.contains(object) ? 1 : 0, facts.chain,
					facts.world.translate.x, facts.world.translate.y, facts.world.translate.z, facts.ownMesh,
					PoolSource(a_scene, a_scene.tables->objects[object].geometryIndex));
			return text;
		}

		std::string ShapesText(const FrameScene& a_scene)
		{
			using What = MeshHistory::ShapeEvent::What;
			std::uint64_t lost = 0;
			const auto events = MeshHistory::ShapeEvents(lost);
			ankerl::unordered_dense::map<const void*, std::vector<const MeshHistory::ShapeEvent*>> eventsOf;
			for (const auto& event : events)
				eventsOf[event.shape].push_back(&event);
			std::string text = fmt::format(
				"The drawn and the stale objects' shapes by render frame: what was read of their mesh, and what they were drawn with.\n"
				"Kept since the start: the last {} events ({} older ones are gone).\n"
				"The history goes by the shape's address, so what comes before a detach can be an earlier shape's that lay there.\n"
				"Contents name a buffer's bytes, as in history.txt and meshes.tsv. A capture whose number is below an earlier one's changes nothing. A capture that read the mesh the last one did is left out.\n\n",
				events.size(), lost);
			std::map<std::uint32_t, const ObjectFacts*> shown;
			for (const auto* facts : { &a_scene.objects, &a_scene.stale })
				for (const auto& [object, known] : *facts)
					shown.emplace(object, &known);
			for (const auto& [object, known] : shown) {
				const auto* shape = object < a_scene.tables->objectGeometry.size() ? a_scene.tables->objectGeometry[object] : nullptr;
				text += fmt::format("object {} {}{}\n", object, known->chain, a_scene.stale.contains(object) ? " STALE" : "");
				const auto at = eventsOf.find(shape);
				if (at == eventsOf.end())
					continue;
				for (const auto* event : at->second) {
					const auto mesh = fmt::format("{} vertices of contents {}, {} indices of contents {}", event->vertexCount, event->vertices, event->indexCount, event->indices);
					text += fmt::format("  frame {}: ", event->frame);
					switch (event->what) {
					case What::Captured:
						text += fmt::format("captured (number {}): {}\n", event->sequence, mesh);
						break;
					case What::Updated:
						text += "a hook reported another mesh\n";
						break;
					case What::Detached:
						text += "detached\n";
						break;
					case What::SlotGiven:
						text += fmt::format("mesh {} given for it: {}\n", event->slot, mesh);
						break;
					case What::Drawn:
						text += fmt::format("object {} draws mesh {}: {}\n", event->object, event->slot, mesh);
						break;
					}
				}
			}
			return text;
		}

		std::string HistoryText(const SceneTables& a_tables, const DrawnMeshes& a_drawn)
		{
			std::string text = "Where the drawn meshes' bytes came from. Places are view:offset, frames are render frames.\n\n";
			const auto buffer = [&](const char* a_what, std::uint64_t a_contents, const std::shared_ptr<const org::Range>& a_range) {
				const auto* origin = Buffers::OriginOf(a_range.get());
				if (!origin) {
					text += fmt::format("  {}: contents {}, not in the geometry pool\n", a_what, a_contents);
					return;
				}
				text += fmt::format("  {}: contents {}, made at frame {}, {} bytes, checksum {:016x}, at {}:{} after {} moves{}, asked for by {}\n", a_what, a_contents, origin->frame,
					origin->bytes, origin->checksum, a_range->Ref().viewSlot, a_range->Ref().byteOffset, MovesOf(a_range),
					a_range->Origin()->written.load(std::memory_order_relaxed) ? ", written by a plugin since" : "", ::RenderGraph::Engine::CodeCheck::ModuleName(origin->maker));
			};
			for (const auto& mesh : a_drawn.meshes) {
				text += fmt::format("mesh {}{}\n", mesh.slot, mesh.Failed() ? " FAILED: " + mesh.step : std::string());
				buffer("vertices", mesh.vertexContents, mesh.vertexRange);
				buffer("indices", a_tables.geometries[mesh.slot].indexContents, mesh.indexRange);
				if (mesh.pool.first == Draws::IndexRanges::kNoRange)
					text += "  index pool: no range\n";
				else
					text += fmt::format("  index pool: {}+{} of contents {}\n", mesh.pool.first, mesh.pool.count, mesh.pool.contents);
			}
			return text;
		}
	}

	std::string PoolsText()
	{
		const auto* draws = DrawsView::Find();
		const auto* indexPool = draws && draws->resources ? draws->resources->pool.get() : nullptr;
		std::string text = "[geometry pool]\n";
		if (const auto* pool = RenderGraphRuntime::Get().GeometryPool())
			for (const auto& line : pool->MakeReport().Lines())
				text += line + '\n';
		text += "\n[index pool]\n";
		if (indexPool) {
			std::uint64_t free = 0, largest = 0;
			for (const auto& [first, count] : indexPool->free) {
				free += count;
				largest = std::max<std::uint64_t>(largest, count);
			}
			const auto indices = indexPool->indices ? indexPool->indices->Get() : nullptr;
			text += fmt::format(
				"slots {}, indices held {}, end {}, free before it {} in {} holes (the largest {}), capacity {}, slots waiting for room {}, found fragmented at version {}, "
				"places changed at serial {}\n",
				indexPool->slots.size(), indexPool->indicesHeld, indexPool->end, free, indexPool->free.size(), largest, indices ? indices->GetSize() / 2 : 0, indexPool->waiting.size(),
				indexPool->fragmentedAt.load(std::memory_order_relaxed), indexPool->firstsSerial);
		} else
			text += "not made yet\n";
		text += fmt::format("\nthe shapes' history: {:.1f} MB\n", MeshHistory::MemoryBytes() / kMB);
		return text;
	}

	void WriteTables(const FrameScene& a_scene, const DrawnMeshes& a_drawn, const ObjectPicture::Picture* a_picture, std::vector<File>& a_files)
	{
		a_files.push_back({ "objects.tsv", ObjectsText(a_scene, a_drawn) });
		a_files.push_back({ "meshes.tsv", MeshesText(*a_scene.tables, a_drawn) });
		if (a_picture)
			AddPicture(*a_picture, a_drawn, a_files);
		a_files.push_back({ "history.txt", HistoryText(*a_scene.tables, a_drawn) });
		a_files.push_back({ "stale.tsv", StaleText(a_scene) });
		a_files.push_back({ "shapes.txt", ShapesText(a_scene) });
	}
}
