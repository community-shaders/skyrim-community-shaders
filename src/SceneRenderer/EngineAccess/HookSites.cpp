#include "HookSites.h"

#include "EnginePorts/CodeCheck.h"

#include <vector>

namespace SceneRenderer::HookSites
{
	namespace
	{
		namespace Check = ::RenderGraph::Engine::CodeCheck;

		struct State
		{
			std::vector<std::string> conflicts;
			std::size_t checked = 0;
		};
		State& Get()
		{
			static State state;
			return state;
		}

		// What a person needs to tell a patch from a wrong address: the bytes, and each branch around the site that leaves the game's code. The
		// site can sit inside a patch that starts before it.
		void LogSite(std::string_view a_name, std::uintptr_t a_site)
		{
			constexpr std::uintptr_t kReach = 32;
			constexpr std::uintptr_t kLongestBranch = 6;
			logger::error("[DCLF] hook conflict at {}: game {}, address {:#x} (module offset {:#x})", a_name, REL::Module::get().version().string("."), a_site, Check::Offset(a_site));
			const auto begin = a_site - kReach, end = a_site + kReach;
			if (!Check::IsReadable(begin, end + kLongestBranch - begin))
				return;
			std::string bytes;
			for (auto at = begin; at < end; ++at)
				bytes += fmt::format(" {}{:02X}{}", at == a_site ? "[" : "", *reinterpret_cast<const std::uint8_t*>(at), at == a_site ? "]" : "");
			logger::error("[DCLF]   bytes from {} before the site, the site's in brackets:{}", kReach, bytes);
			for (auto at = begin; at < end; ++at)
				if (const auto target = Check::BranchOut(at))
					logger::error("[DCLF]   at site{:+d}: a branch to {}", static_cast<std::intptr_t>(at) - static_cast<std::intptr_t>(a_site), ModuleOf(target));
		}

		// Nothing without a problem.
		void Note(std::string_view a_name, std::uintptr_t a_site, const std::string& a_problem)
		{
			if (a_problem.empty())
				return;
			NoteFailed(a_name, a_problem);
			LogSite(a_name, a_site);
		}

		/** @brief Counts the site. Whether it is a rel32 branch with a_opcode, else a conflict. */
		bool CheckBranch(std::string_view a_name, std::uintptr_t a_site, std::uint8_t a_opcode)
		{
			RequireKnown(a_name, a_site != 0);
			if (!a_site)
				return false;
			const auto problem = Check::BranchProblem(a_site, a_opcode);
			Note(a_name, a_site, problem);
			return problem.empty();
		}
	}

	void RequireCall(std::string_view a_name, std::uintptr_t a_site) { CheckBranch(a_name, a_site, 0xE8); }

	void RequireJump(std::string_view a_name, std::uintptr_t a_site) { CheckBranch(a_name, a_site, 0xE9); }

	void RequireSkippingCall(std::string_view a_name, std::uintptr_t a_site, std::string_view a_when, std::uintptr_t a_target)
	{
		if (!CheckBranch(a_name, a_site, 0xE8))
			return;
		const auto target = Check::BranchTarget(a_site);
		if (!Check::LeadsTo(target, a_target) && !Check::NoteSkippedTarget("DCLF", a_name, a_site, target, a_when, "does not run then") && a_target)
			Note(a_name, a_site, Check::CallProblem(a_site, target, a_target));
	}

	void RequireSkippingEntry(std::string_view a_name, std::uintptr_t a_function, std::string_view a_when)
	{
		RequireKnown(a_name, a_function != 0);
		// A Detours detour relocates a jump it finds at the entry, so it calls on through another module's hook there.
		if (a_function)
			Check::NoteSkippedEntry("DCLF", a_name, a_function, a_when);
	}

	void RequireBytes(std::string_view a_name, std::uintptr_t a_site, std::span<const std::uint8_t> a_bytes)
	{
		RequireKnown(a_name, a_site != 0);
		if (a_site)
			Note(a_name, a_site, Check::BytesProblem(a_site, a_bytes));
	}

	void RequireKnown(std::string_view a_name, bool a_known)
	{
		++Get().checked;
		if (!a_known)
			NoteFailed(a_name, "its address is not known on this runtime");
	}

	void NoteFailed(std::string_view a_name, std::string_view a_why) { Get().conflicts.push_back(fmt::format("{}: {}", a_name, a_why)); }

	std::string Conflicts()
	{
		std::string out;
		for (const auto& conflict : Get().conflicts)
			out += (out.empty() ? "" : "; ") + conflict;
		return out;
	}

	std::size_t Checked() { return Get().checked; }

	std::string ModuleOf(std::uintptr_t a_address) { return Check::ModuleName(a_address); }

	std::string BranchTargetModule(std::uintptr_t a_site) { return ModuleOf(Check::BranchTarget(a_site)); }
}
