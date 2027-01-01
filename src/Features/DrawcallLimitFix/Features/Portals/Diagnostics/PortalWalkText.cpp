// A capture's walk.txt: a walk of the graph's copy at a drawn camera, written out. Packaging worker. It reads no engine object.

#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalHistory.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalPrograms.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalWalk.h"

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

namespace DCLF
{
	namespace
	{
		using namespace PortalShapes;

		/** @brief A token stream in short form: "&(" AND, "|(" OR, ")" close, "P3" a portal test on set 3, "O3" an occluder test. */
		std::string StreamText(const PortalModel::Program& a_program)
		{
			std::string out;
			const auto count = std::min<std::size_t>(a_program.freeOp, a_program.ops.size());
			for (std::size_t i = 0; i < count; ++i) {
				const std::uint32_t word = a_program.ops[i].word;
				if (IsTest(word) && i + 1 < count)
					out += fmt::format(" {}{}", word == kPortalTest ? 'P' : 'O', a_program.ops[++i].word);
				else
					out += word == kAnd ? " &(" : word == kOr ? " |(" :
					                          word == kClose  ? " )" :
					                                            fmt::format(" ?{}", word);
			}
			return out;
		}

		std::string ProgramText(const PortalModel::Program& a_program)
		{
			const auto& p = a_program;
			std::string out = fmt::format("{} ops, {} sets{}:{}\n", p.freeOp, p.freePlane, p.skipView ? ", no view test" : "", StreamText(p));
			auto it = std::back_inserter(out);
			if (p.freeOp && p.finalized) {
				try {
					const auto lowered = PortalBytecode::Lower<PortalModel::Op>(std::span(p.ops).first(std::min<std::size_t>(p.freeOp + 3, p.ops.size())), p.firstOp, p.freePlane);
					for (std::size_t i = 0; i < lowered.instructions.size(); ++i) {
						const auto& op = lowered.instructions[i];
						if (op.kind == kAccept || op.kind == kReject)
							fmt::format_to(it, "    op {}: {}\n", i, op.kind == kAccept ? "ACCEPT" : "REJECT");
						else
							fmt::format_to(it, "    op {}: {} test, set {}, passes to {}, fails to {}\n", i, op.kind == PortalBytecode::kPortal ? "portal" : "occluder", op.set, op.yes, op.no);
					}
				} catch (const std::exception& e) {
					fmt::format_to(it, "    not lowered ({})\n", e.what());
				}
			}
			for (std::uint32_t s = 0; s < p.freePlane && s < p.sets.size(); ++s) {
				fmt::format_to(it, "    set {}: mask {:#x}", s, p.sets[s].mask);
				for (std::uint32_t k = 0; k < 6; ++k)
					if (const auto& plane = p.sets[s].plane[k]; (p.sets[s].mask >> k) & 1)
						fmt::format_to(it, " {} ({:.4f} {:.4f} {:.4f} {:.1f})", k, plane[0], plane[1], plane[2], plane[3]);
				out += '\n';
			}
			return out;
		}

		/** @brief Each item of the graph's and the rooms' lists once, with the lists that hold it. */
		std::vector<std::pair<const void*, std::string>> ItemsOf(const Portals::GraphCopy& a_graph, std::size_t a_graphHead, std::size_t a_roomHead)
		{
			std::vector<std::pair<const void*, std::string>> items;
			const auto add = [&](const void* a_owner, std::size_t a_head, const std::string& a_name) {
				for (const void* item : a_graph.List(a_owner, a_head)) {
					if (!item)
						continue;
					const auto known = std::ranges::find(items, item, &std::pair<const void*, std::string>::first);
					if (known == items.end())
						items.emplace_back(item, a_name);
					else
						known->second += ", " + a_name;
				}
			};
			add(a_graph.graph, a_graphHead, "the graph");
			for (std::size_t i = 0; i < a_graph.rooms.size(); ++i)
				if (a_graph.rooms[i])
					add(a_graph.rooms[i], a_roomHead, fmt::format("room {}", i));
			return items;
		}

		std::string ShapePlace(const std::byte* a_shape)
		{
			return fmt::format("at ({:.0f} {:.0f} {:.0f}), half {:.0f} by {:.0f}", At<float>(a_shape, kShapeCentre), At<float>(a_shape, kShapeCentre + 4),
				At<float>(a_shape, kShapeCentre + 8), At<float>(a_shape, kShapeHalfX), At<float>(a_shape, kShapeHalfY));
		}
	}

	std::string PortalWalk::SpaceName(const void* a_room) const
	{
		if (!a_room)
			return "unbound";
		const auto it = std::ranges::find(graph->rooms, a_room);
		return it != graph->rooms.end() ? fmt::format("room {}", it - graph->rooms.begin()) : fmt::format("room {} (NOT in the graph's list)", a_room);
	}

	std::string PortalWalk::Text(const Portals::Context& a_context, const std::byte* a_camera, std::span<const std::uint32_t> a_drawn, std::span<const std::string> a_roomNames)
	{
		std::vector<std::string> steps;
		std::vector<std::uint32_t> words;
		if (!a_context.graph)
			return "The context holds no graph.\n";
		const auto& graph = *a_context.graph;
		PortalWalk walk;
		walk.notes = &steps;
		walk.RunMain(graph, a_camera, a_context.cameraRoom);
		walk.EncodeMain(*a_context.sharedPrograms, words);
		const auto& walked = walk.frame;
		const auto& eye = walk.camera.eye;
		const auto nameOf = [&](std::size_t a_program) {
			return Features::Portals::History::ProgramName(a_context, a_roomNames, static_cast<std::uint32_t>(a_program));
		};

		std::string out = fmt::format("Context {}, rooms version {}, eye ({:.1f} {:.1f} {:.1f}), view mask {:#x}. Its words are {} the frame's.\n",
			a_context.generation, a_context.roomsGeneration, eye.x, eye.y, eye.z, walk.camera.view.mask,
			std::ranges::equal(words, a_drawn) ? "the SAME as" : "DIFFERENT from");
		auto it = std::back_inserter(out);

		fmt::format_to(it, "\n[graph {}: {} rooms, {} shared nodes, {} always-render children]\n", graph.graph, graph.rooms.size(), graph.shared.size(),
			a_context.alwaysRender ? a_context.alwaysRender->size() : 0);
		for (std::size_t i = 0; i < graph.rooms.size(); ++i) {
			// The directory entry's cull mode.
			const std::size_t entry = kPortalHeaderBytes / 4 + (1 + i) * (kPortalDirectoryBytes / 4);
			fmt::format_to(it, "{} {}: cull mode {}, {} portals, {} occluders\n", nameOf(1 + i), graph.rooms[i], entry + 6 < words.size() ? words[entry + 6] : 0,
				graph.List(graph.rooms[i], kRoomPortals).size(), graph.List(graph.rooms[i], kRoomOccluders).size());
		}
		for (const auto& [portal, owners] : ItemsOf(graph, kGraphPortals, kRoomPortals)) {
			const auto* bytes = graph.Bytes(portal);
			const void* shared = At<const void*>(bytes, kPortalShared);
			const auto program = Portals::GraphIndexOf(a_context.sharedPrograms.get(), shared);
			fmt::format_to(it, "portal {} of {}: {} and {}, shared node {} {}; {}\n", portal, owners, walk.SpaceName(At<const void*>(bytes, kPortalRoomA)),
				walk.SpaceName(At<const void*>(bytes, kPortalRoomB)), shared, program >= 0 ? fmt::format("program {}", program) : std::string("NOT in the index"),
				ShapePlace(bytes));
		}

		out += "\n[the walk]\n";
		for (const auto& step : steps)
			out += step + '\n';

		out += "\n[occluders]\n";
		for (const auto& [occluder, owners] : ItemsOf(graph, kGraphOccluders, kRoomOccluders)) {
			const auto state = walk.states.find(occluder);
			const std::uint32_t last = state != walk.states.end() ? state->second : 0;
			fmt::format_to(it, "{} {} of {}: {}, {}\n", graph.IsPlane(occluder) ? "plane" : "box", occluder, owners, last == 1 ? "accepted" : last == 2 ? "rejected" :
																																						  "not tested",
				ShapePlace(graph.Bytes(occluder)));
		}

		out += "\n[programs]\n";
		const auto program = [&](std::size_t a_number, const Program* a_program) {
			fmt::format_to(it, "program {}, {}: {}", a_number, nameOf(a_number), a_program ? ProgramText(*a_program) : std::string("not reached\n"));
		};
		program(0, walked.visibleUnbound ? &walked.unbound : nullptr);
		for (std::size_t i = 0; i < graph.rooms.size(); ++i)
			program(1 + i, walk.RoomProgram(graph.rooms[i]));
		for (std::size_t i = 0; i < graph.shared.size() && i < walked.shared.size(); ++i)
			program(1 + graph.rooms.size() + i, walked.sharedReached[i] ? &walked.shared[i] : nullptr);
		fmt::format_to(it, "program {}, always-render: {}\n", a_context.alwaysRenderProgram, walked.accumulated.empty() ? "unbound space's" : "the view test alone");
		return out;
	}
}
