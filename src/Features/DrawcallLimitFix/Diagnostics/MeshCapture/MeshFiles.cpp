// The tables in the capture's mesh/ folder. See MeshCheck.h.

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshCheck.h"
#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/MeshHistory.h"

#include "SceneRenderer/Gpu/ScenePublish.h"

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

		std::string Chain(const RE::NiAVObject* a_object)
		{
			std::string chain;
			std::uint32_t depth = 0;
			for (const auto* at = a_object; at && depth < 5; at = at->parent, ++depth)
				chain += fmt::format("{}'{}'", depth ? " < " : "", at->name.c_str() ? at->name.c_str() : "");
			std::ranges::replace(chain, '\t', ' ');
			return chain;
		}

		std::string ObjectsText(const SceneTables& a_tables, const DrawnMeshes& a_drawn)
		{
			std::map<std::uint32_t, std::vector<std::uint32_t>> objects;
			for (const auto& mesh : a_drawn.meshes)
				for (const auto object : mesh.objects)
					objects[object].push_back(mesh.slot);
			std::string text = "object\tmeshes\tobject LOD\towner\tname < parents\ttype\tflags\tbound x\tbound y\tbound z\tbound radius\tworld (3 rows)\tdrawn index ranges\n";
			for (const auto& [object, meshes] : objects) {
				std::string slots, ranges;
				for (const auto slot : meshes) {
					slots += fmt::format("{}{}", slots.empty() ? "" : ",", slot);
					ranges += fmt::format("{}{}+{}", ranges.empty() ? "" : ",", a_tables.geometries[slot].firstIndex, a_tables.geometries[slot].indexCount);
				}
				const auto* geometry = object < a_tables.objectGeometry.size() ? a_tables.objectGeometry[object] : nullptr;
				if (!geometry) {
					text += fmt::format("{}\t{}\t0\t-\t(no shape in the tables)\t-\t-\t0\t0\t0\t0\t-\t{}\n", object, slots, ranges);
					continue;
				}
				ScenePublish::ChainFacts facts;
				(void)ScenePublish::ChainFactsOf(geometry, facts);
				const auto& world = geometry->world;
				const float translate[3] = { world.translate.x, world.translate.y, world.translate.z };
				std::string rows;
				for (std::uint32_t r = 0; r < 3; ++r)
					rows += fmt::format("{}{:.6g} {:.6g} {:.6g} {:.6g}", r ? " | " : "", world.rotate.entry[r][0] * world.scale, world.rotate.entry[r][1] * world.scale,
						world.rotate.entry[r][2] * world.scale, translate[r]);
				const auto& bound = geometry->worldBound;
				text += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{:#x}\t{:.1f}\t{:.1f}\t{:.1f}\t{:.1f}\t{}\t{}\n", object, slots, IsObjectLod(geometry) ? 1 : 0,
					facts.ownerID ? fmt::format("{} {:08X}", RE::FormTypeToString(facts.ownerType), facts.ownerID) : std::string("-"), Chain(geometry),
					static_cast<std::uint32_t>(geometry->GetType().underlying()), a_tables.objects[object].flags, bound.center.x, bound.center.y, bound.center.z, bound.radius, rows,
					ranges);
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
				text += fmt::format("  {}: contents {}, made at frame {} at {}:{}, {} bytes, checksum {:016x}, moved {} times\n", a_what, a_contents, a_record->frame,
					a_record->made.view, a_record->made.offset, a_record->bytes, a_record->checksum, a_record->moves);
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

		std::string PoolsText(const Draws::IndexPool* a_pool)
		{
			std::string text = "[geometry pool]\n";
			if (const auto* pool = RenderGraphRuntime::Get().GeometryPool())
				for (const auto& line : pool->MakeReport().Lines())
					text += line + '\n';
			text += "\n[index pool]\n";
			if (a_pool) {
				std::uint64_t free = 0, largest = 0;
				for (const auto& [first, count] : a_pool->free) {
					free += count;
					largest = std::max<std::uint64_t>(largest, count);
				}
				const auto indices = a_pool->indices ? a_pool->indices->Get() : nullptr;
				text += fmt::format(
					"slots {}, indices held {}, end {}, free before it {} in {} holes (the largest {}), capacity {}, slots waiting for room {}, found fragmented at version {}, "
					"places changed at serial {}\n",
					a_pool->slots.size(), a_pool->indicesHeld, a_pool->end, free, a_pool->free.size(), largest, indices ? indices->GetSize() / 2 : 0, a_pool->waiting.size(),
					a_pool->fragmentedAt.load(std::memory_order_relaxed), a_pool->firstsSerial);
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
	}

	void AddText(std::vector<File>& a_files, std::string a_name, const std::string& a_text)
	{
		const auto bytes = std::as_bytes(std::span(a_text));
		a_files.push_back({ std::move(a_name), { bytes.begin(), bytes.end() } });
	}

	void WriteTables(const SceneTables& a_tables, const Draws::IndexPool* a_pool, const DrawnMeshes& a_drawn, const ObjectPicture::Picture* a_picture, std::vector<File>& a_files)
	{
		AddText(a_files, "objects.tsv", ObjectsText(a_tables, a_drawn));
		AddText(a_files, "meshes.tsv", MeshesText(a_tables, a_drawn));
		if (a_picture)
			AddPicture(*a_picture, a_drawn, a_files);
		AddText(a_files, "history.txt", HistoryText(a_tables, a_drawn));
		AddText(a_files, "pools.txt", PoolsText(a_pool));
	}
}
