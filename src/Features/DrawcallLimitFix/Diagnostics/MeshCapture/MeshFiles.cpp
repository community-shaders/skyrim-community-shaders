// The tables in the capture's mesh/ folder. See MeshCheck.h.

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCheck.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshHistory.h"

#include "EnginePorts/CodeCheck.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Render/Main/Resources.h"

#include "RenderGraph/RenderGraphRuntime.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <span>

namespace DCLF::Diagnostics::MeshCapture
{
	namespace
	{
		namespace History = ::RenderGraph::Engine::Buffers::GeometryHistory;
		constexpr double kMB = 1048576.0;

		const char* Name(Check a_check) { return a_check == Check::None ? "-" : a_check == Check::Good ? "good" :
		                                                                                                 "BAD"; }

		std::string ObjectsText(const FrameScene& a_scene, const DrawnMeshes& a_drawn)
		{
			const auto& tables = *a_scene.tables;
			std::map<std::uint32_t, std::vector<std::uint32_t>> objects;
			for (const auto& mesh : a_drawn.meshes)
				for (const auto object : mesh.objects)
					objects[object].push_back(mesh.slot);
			std::string text = "object\tmeshes\tobject LOD\towner\tname < parents\ttype\tflags\tbound x\tbound y\tbound z\tbound radius\tworld (3 rows)\tdrawn index ranges\tmaterial\tthe shape's mesh\n";
			for (const auto& [object, meshes] : objects) {
				std::string slots, ranges;
				for (const auto slot : meshes) {
					slots += fmt::format("{}{}", slots.empty() ? "" : ",", slot);
					ranges += fmt::format("{}{}+{}", ranges.empty() ? "" : ",", tables.geometries[slot].firstIndex, tables.geometries[slot].indexCount);
				}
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
				std::string objects;
				for (const auto object : mesh.objects)
					objects += fmt::format("{}{}", objects.empty() ? "" : ",", object);
				text += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.2f}\t{:.2f}\t{}\t{}\t{}\t", mesh.slot, objects, mesh.pixels, mesh.lod ? 1 : 0,
					mesh.Failed() ? "FAILED" : "good", mesh.step.empty() ? "-" : mesh.step, Name(mesh.vertices), Name(mesh.indices), Name(mesh.poolIndices), Name(mesh.draw),
					Name(mesh.inRange), mesh.farRadii, mesh.longestEdge, mesh.leavesBound ? 1 : 0, mesh.engineVertices, mesh.engineIndices);
				text += fmt::format("{}\t{}\t{}:{}\t{}:{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:#x}\t{}\n", mesh.vertexContents, g.indexContents, g.vertexRef.viewSlot,
					g.vertexRef.byteOffset, g.indexRef.viewSlot, g.indexRef.byteOffset, g.vertexBytes, g.indexBytes, g.vertexStride, g.vertexCount, g.firstIndex, g.indexCount,
					mesh.pool.first, mesh.pool.count, (mesh.vertexRecord ? mesh.vertexRecord->moves : 0u) + (mesh.indexRecord ? mesh.indexRecord->moves : 0u), g.vertexDesc,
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
				text += fmt::format("{},{},{},{},{},{},{},{},{},{},{}\n", draw.slot, draw.phaseTwo ? 2 : 1, s.objectIndex & 0x03FFFFFFu, mesh, draw.pixels, s.indexCount,
					s.firstIndex, s.firstInstance, s.vertexBufferRef.viewSlot, s.vertexBufferRef.byteOffset, s.vertexStride);
			}
			AddText(a_files, "draws.csv", text);
			File file{ "object-picture.bin", {} };
			const auto plane = a_picture.draw.size() * sizeof(std::uint32_t);
			file.bytes.resize(plane * 3);
			std::memcpy(file.bytes.data(), a_picture.draw.data(), plane);
			std::memcpy(file.bytes.data() + plane, a_picture.triangle.data(), plane);
			std::memcpy(file.bytes.data() + plane * 2, a_picture.depth.data(), plane);
			a_files.push_back(std::move(file));
		}

		/** @brief The objects whose shape has another mesh than they are drawn with. */
		std::string StaleText(const FrameScene& a_scene)
		{
			std::string text = "object\tmesh\tdrawn\tname < parents\tx\ty\tz\tthe shape's mesh\n";
			for (const auto& [object, facts] : a_scene.stale)
				text += fmt::format("{}\t{}\t{}\t{}\t{:.1f}\t{:.1f}\t{:.1f}\t{}\n", object, a_scene.tables->objects[object].geometryIndex, a_scene.objects.contains(object) ? 1 : 0, facts.chain,
					facts.world.translate.x, facts.world.translate.y, facts.world.translate.z, facts.ownMesh);
			return text;
		}

		/** @brief What the scene learned of the drawn and the stale objects' shapes, and drew them with. */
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
					case What::CapturedAtLoad:
						text += fmt::format("attached with its capture from the load (number {}): {}\n", event->sequence, mesh);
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
			using PoolEvent = MeshHistory::PoolEvent;
			std::uint64_t movesLost = 0, poolLost = 0, rangesLost = 0;
			const auto moves = History::Moves(movesLost);
			const auto pool = MeshHistory::PoolEvents(poolLost);
			const auto ranges = MeshHistory::RangeEvents(rangesLost);
			ankerl::unordered_dense::map<std::uint64_t, std::vector<const History::Move*>> movesOf;
			for (const auto& move : moves)
				movesOf[move.contents].push_back(&move);
			const auto whole = [](const PoolEvent& a_event) { return a_event.what == PoolEvent::What::RelaidOut || a_event.what == PoolEvent::What::Rebuilt; };
			ankerl::unordered_dense::map<std::uint32_t, std::vector<const PoolEvent*>> poolOf;
			std::vector<const PoolEvent*> wholes;
			for (const auto& event : pool)
				(whole(event) ? wholes : poolOf[event.slot]).push_back(&event);
			ankerl::unordered_dense::map<const void*, std::vector<const MeshHistory::RangeEvent*>> rangesOf;
			for (const auto& event : ranges)
				rangesOf[event.shape].push_back(&event);

			std::string text = fmt::format(
				"The drawn meshes' histories by render frame. Places are view:offset.\n"
				"Kept since the start: the last {} moves ({} older ones are gone), {} index pool events ({} gone), {} drawn range changes ({} gone).\n"
				"A relayout packs every range of the index pool and copies each again. Ranges it gave meshes are not listed.\n\n",
				moves.size(), movesLost, pool.size(), poolLost, ranges.size(), rangesLost);
			const auto buffer = [&](const char* a_what, std::uint64_t a_contents, const std::optional<History::Record>& a_record) {
				if (!a_record) {
					text += fmt::format("  {}: contents {}, not in the geometry pool\n", a_what, a_contents);
					return;
				}
				text += fmt::format("  {}: contents {}, made at frame {} at {}:{}, {} bytes, checksum {:016x}, moved {} times{}, asked for by {}\n", a_what, a_contents, a_record->frame,
					a_record->made.view, a_record->made.offset, a_record->bytes, a_record->checksum, a_record->moves,
					a_record->rewritten ? ", then written by a plugin" : "", ::RenderGraph::Engine::CodeCheck::ModuleName(a_record->maker));
				if (const auto at = movesOf.find(a_contents); at != movesOf.end())
					for (const auto* move : at->second)
						text += fmt::format("    frame {}: moved from {}:{} to {}:{} in batch {}\n", move->frame, move->from.view, move->from.offset, move->to.view, move->to.offset,
							move->batch);
			};
			const auto wholeText = [&](const PoolEvent& a_event) {
				text += fmt::format("    frame {}: {}, {} ranges copied\n", a_event.frame, a_event.what == PoolEvent::What::RelaidOut ? "relayout" : "every range given out anew", a_event.copies);
			};
			constexpr std::size_t kWholesShown = 8;
			for (const auto& mesh : a_drawn.meshes) {
				text += fmt::format("mesh {}{}\n", mesh.slot, mesh.Failed() ? " FAILED: " + mesh.step : std::string());
				buffer("vertices", mesh.vertexContents, mesh.vertexRecord);
				buffer("indices", a_tables.geometries[mesh.slot].indexContents, mesh.indexRecord);
				if (mesh.pool.first == Draws::IndexRanges::kNoRange)
					text += "  index pool: no range\n";
				else
					text += fmt::format("  index pool: {}+{}\n", mesh.pool.first, mesh.pool.count);
				// The slot's own events, then the pool's whole updates after them, which moved its range too. Both lie in the one ring, in order.
				const PoolEvent* last = nullptr;
				if (const auto at = poolOf.find(mesh.slot); at != poolOf.end())
					for (const auto* event : at->second) {
						last = event;
						if (event->what == PoolEvent::What::Waiting)
							text += fmt::format("    frame {}: no room yet for contents {}\n", event->frame, event->contents);
						else
							text += fmt::format("    frame {}: {} {}+{} of contents {}\n", event->frame, event->what == PoolEvent::What::Given ? "given and copied" : "released", event->first,
								event->count, event->contents);
					}
				auto at = last ? std::ranges::upper_bound(wholes, last) : wholes.begin();
				if (const auto left = static_cast<std::size_t>(wholes.end() - at); left > kWholesShown) {
					text += fmt::format("    {} more relayouts, then\n", left - kWholesShown);
					at = wholes.end() - kWholesShown;
				}
				for (; at != wholes.end(); ++at)
					wholeText(**at);
				for (const auto object : mesh.objects) {
					const auto changes = object < a_tables.objectGeometry.size() ? rangesOf.find(a_tables.objectGeometry[object]) : rangesOf.end();
					if (changes == rangesOf.end())
						continue;
					text += fmt::format("  drawn ranges of object {}\n", object);
					for (const auto* event : changes->second)
						text += fmt::format("    frame {}: {} ranges of {} indices in all, the first {}+{}, the last up to {}\n", event->frame, event->ranges, event->indices, event->first,
							event->firstCount, event->end);
				}
			}
			return text;
		}
	}

	void AddText(std::vector<File>& a_files, std::string a_name, const std::string& a_text)
	{
		const auto bytes = std::as_bytes(std::span(a_text));
		a_files.push_back({ std::move(a_name), { bytes.begin(), bytes.end() } });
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
		const auto costs = History::GetCosts();
		const double megabytes = costs.createdBytes / kMB;
		text += fmt::format(
			"\n[what the history costs, since the start]\n"
			"checksums of {} buffers, {:.1f} MB: {:.1f} ms on the threads that loaded them, {:.4f} ms per MB\n"
			"filing on the render thread: {:.5f} ms a frame over {} frames, the longest {:.3f} ms; the pool's list of moves was read too late {} times\n"
			"memory: {} buffers and the moves {:.1f} MB, index pool and drawn range events {:.1f} MB\n",
			costs.created, megabytes, costs.checksumMs, megabytes > 0.0 ? costs.checksumMs / megabytes : 0.0, costs.frames ? costs.frameMs / costs.frames : 0.0, costs.frames,
			costs.longestFrameMs, costs.movesMissed, costs.records, costs.memoryBytes / kMB, MeshHistory::MemoryBytes() / kMB);
		return text;
	}

	void WriteTables(const FrameScene& a_scene, const DrawnMeshes& a_drawn, const ObjectPicture::Picture* a_picture, std::vector<File>& a_files)
	{
		AddText(a_files, "objects.tsv", ObjectsText(a_scene, a_drawn));
		AddText(a_files, "meshes.tsv", MeshesText(*a_scene.tables, a_drawn));
		if (a_picture)
			AddPicture(*a_picture, a_drawn, a_files);
		AddText(a_files, "history.txt", HistoryText(*a_scene.tables, a_drawn));
		AddText(a_files, "stale.tsv", StaleText(a_scene));
		AddText(a_files, "shapes.txt", ShapesText(a_scene));
	}
}
