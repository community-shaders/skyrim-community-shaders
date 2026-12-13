// The portal-strict point lights' per-object gate (StrictGates.h): the chain, its verdict per context, and the programs reader.

#include "Features/DrawcallLimitFix/Features/Portals/StrictGates.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBytecode.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/FrameAnchors.h"

#include <algorithm>
#include <cstring>

namespace DCLF::Portals
{
	namespace
	{
		struct Set
		{
			float plane[6][4];
			std::uint32_t mask, pad[3];
		};
		static_assert(sizeof(Set) == kPortalSetBytes);

		constexpr std::uint32_t kAlwaysDraw = 1u << 11;
		constexpr std::uint32_t kMaxDepth = 256;
	}

	ProgramWords::ProgramWords(std::span<const std::uint32_t> a_words) :
		words(a_words)
	{
		if (words.size() >= kPortalHeaderBytes / 4) {
			count = words[kPortalSetBytes / 4];
			records = words[kPortalSetBytes / 4 + 1];
			// A directory that does not fit is no program at all.
			if (kPortalHeaderBytes / 4 + std::size_t(count) * (kPortalDirectoryBytes / 4) > words.size())
				count = 0;
		}
	}

	const std::uint32_t* ProgramWords::Entry(std::uint32_t a_program) const
	{
		return a_program < count ? words.data() + kPortalHeaderBytes / 4 + std::size_t(a_program) * (kPortalDirectoryBytes / 4) : nullptr;
	}

	bool ProgramWords::Reached(std::uint32_t a_program) const
	{
		const auto* entry = Entry(a_program);
		return entry && (entry[0] & kPortalReached);
	}

	bool ProgramWords::HasOps(std::uint32_t a_program) const
	{
		const auto* entry = Entry(a_program);
		return entry && entry[1] != 0;
	}

	bool ProgramWords::Pass(std::uint32_t a_program, const float a_centre[3], float a_radius) const
	{
		const auto* entry = Entry(a_program);
		if (!entry)
			return false;
		const std::size_t recordsBase = kPortalHeaderBytes / 4 + std::size_t(count) * (kPortalDirectoryBytes / 4);
		const std::size_t setsBase = recordsBase + std::size_t(records) * (kPortalOpBytes / 4);
		std::uint32_t op = entry[3];
		// The shader's loop: a producer invariant failure never accepts a bound.
		for (std::uint32_t step = 0; step < entry[7] && op < entry[1]; ++step) {
			const std::size_t at = recordsBase + (std::size_t(entry[4]) + op) * (kPortalOpBytes / 4);
			if (at + 4 > words.size())
				return false;
			const auto* record = words.data() + at;
			if (record[0] == PortalBytecode::kAccept || record[0] == PortalBytecode::kReject)
				return record[0] == PortalBytecode::kAccept;
			const std::size_t setAt = setsBase + (std::size_t(entry[5]) + record[1]) * (kPortalSetBytes / 4);
			if (record[1] >= entry[2] || setAt + kPortalSetBytes / 4 > words.size())
				return false;
			Set set;
			std::memcpy(&set, words.data() + setAt, sizeof(set));
			op = PortalBytecode::Test(set, record[0], a_centre, a_radius) ? record[2] : record[3];
		}
		return false;
	}

	bool GateFactsOf(const void* a_object, ScenePublish::GateFacts& a_out)
	{
		using ScenePublish::ChainState;
		using ScenePublish::GateNode;
		a_out.chain.clear();
		a_out.gates.clear();
		if (!a_object)
			return false;
		if (ScenePublish::Publishing()) {
			const auto state = ScenePublish::GateFactsOf(a_object, a_out);
			if (state != ChainState::Unknown)
				return state != ChainState::Pending;
			// The callers hold a_object (a listed fade root, or a table's geometry); only a logged or fatal miss names it.
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::PortalChain, a_object, [&] {
				return Engine::LiveReads::Describe(static_cast<const RE::NiAVObject*>(a_object), "portal chain");  // lifetime-ok: held by the caller, a diagnostic at a logged miss
			});
			return false;
		}
		// The lane-absent path keeps no records. Native's render half runs beside the game thread's next update, which can free the chain.
		if (::RenderGraph::Engine::Native::Active() && !Scene::FrameView::InGameHalf() && ::FrameAnchors::IsRenderOwner()) {
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::PortalChain, a_object);
			return false;
		}
		Engine::LiveReads::Note(Engine::LiveReads::Site::PortalChain);  // lifetime-ok: the lane-absent path, off native's render half
		static const std::uintptr_t room = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSMultiBoundRoom[0] }.address();
		static const std::uintptr_t shared = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSPortalSharedNode[0] }.address();
		static const std::uintptr_t multiBound = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSMultiBoundNode[0] }.address();
		const auto* node = static_cast<const RE::NiAVObject*>(a_object);  // lifetime-ok: the lane-absent path, off native's render half
		for (std::uint32_t depth = 0; node && depth < kMaxDepth; node = node->parent, ++depth) {  // lifetime-ok: the lane-absent path, off native's render half
			a_out.chain.push_back(node);
			const auto vtable = *reinterpret_cast<const std::uintptr_t*>(node);
			if (vtable == shared)
				a_out.gates.push_back({ node, GateNode::Kind::Shared });
			else if (vtable == room || vtable == multiBound) {
				const auto& data = static_cast<const RE::BSMultiBoundNode*>(node)->GetRuntimeData();  // lifetime-ok: the lane-absent path, off native's render half
				const bool isRoom = vtable == room;
				a_out.gates.push_back({ node, isRoom ? GateNode::Kind::Room : GateNode::Kind::MultiBound, static_cast<std::uint8_t>(data.cullingMode),
					!isRoom && data.multiBound && !(Engine::FlagsOf(node) & kAlwaysDraw) });
			}
		}
		return true;
	}

	void ChainOf(const void* a_object, GateChain& a_out)
	{
		using ScenePublish::GateNode;
		a_out.clear();
		thread_local ScenePublish::GateFacts facts;
		if (!Portals::GateFactsOf(a_object, facts))
			return;
		for (const auto& gate : facts.gates)
			switch (gate.kind) {
			case GateNode::Kind::Room:
				a_out.push_back({ GateLink::kRoom, gate.node, PortalViews::Get().ProgramOfRoom(gate.node), gate.cullingMode });
				break;
			case GateNode::Kind::Shared:
				a_out.push_back({ GateLink::kShared, gate.node });
				break;
			case GateNode::Kind::MultiBound:
				if (gate.cullingMode == static_cast<std::uint8_t>(RE::BSCullingProcess::BSCPCullingType::kAllPass))
					a_out.push_back({ GateLink::kAllPass, gate.node });
				else if (gate.shape)
					a_out.push_back({ GateLink::kShape, gate.node });
				break;
			}
		std::reverse(a_out.begin(), a_out.end());
	}

	GateVerdict Evaluate(std::span<const GateLink> a_chain, const Context& a_context)
	{
		// Process1 from the request's mode 4, the node types' OnVisible on the way down.
		const ProgramWords programs(a_context.programs);
		GateVerdict verdict;
		std::uint32_t mode = 4, program = kPortalNoProgram;
		for (const auto& link : a_chain) {
			switch (link.kind) {
			case GateLink::kAllPass:
				if (mode != 3)
					mode = 1;
				break;
			case GateLink::kShape:
				if (mode != 1 && mode != 3 && mode != 4)
					verdict.unmodelled = true;
				break;
			case GateLink::kRoom:
				{
					const bool reached = link.program != kPortalNoProgram && programs.Reached(link.program);
					if (!reached && mode != 1 && mode != 3)
						return { false, false, verdict.unmodelled, kPortalNoProgram };
					if (link.roomMode != 1 && link.roomMode != 3)
						program = reached ? link.program : kPortalNoProgram;
					if (mode != 3 && mode != 4)
						mode = link.roomMode;
					break;
				}
			case GateLink::kShared:
				{
					const auto& shared = a_context.sharedNodes;
					const bool reached = std::find(shared.begin(), shared.end(), link.node) != shared.end();
					if (!reached && mode != 1 && mode != 3)
						return { false, false, verdict.unmodelled, kPortalNoProgram };
					program = kPortalNoProgram;
					break;
				}
			}
		}
		if (mode == 2)
			return { false, false, verdict.unmodelled, kPortalNoProgram };
		verdict.untested = mode == 1;
		// Process1's compound test: the room's frustum with operators, outside mode 3.
		verdict.program = !verdict.untested && mode != 3 && program != kPortalNoProgram && programs.HasOps(program) ? program : kPortalNoProgram;
		return verdict;
	}

	bool Admit(const Context& a_context, std::span<const GateLink> a_chain, const float a_centre[3], float a_radius)
	{
		const auto verdict = Evaluate(a_chain, a_context);
		if (!verdict.open)
			return false;
		if (verdict.program == kPortalNoProgram)
			return true;
		return ProgramWords(a_context.programs).Pass(verdict.program, a_centre, a_radius);
	}

	std::uint32_t GateWord(std::span<const GateLink> a_chain, const Context& a_context)
	{
		if (a_context.kind != Context::Kind::PointLight || !a_context.strict)
			return kPortalNoProgram;
		const auto verdict = Evaluate(a_chain, a_context);
		return verdict.open ? verdict.program : kGateClosed;
	}
}
