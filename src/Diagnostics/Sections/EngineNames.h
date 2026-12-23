#pragma once

#include "Utils/Runtime.h"

#include <array>
#include <cstdint>
#include <unordered_map>

// The engine functions the capture's job and wait rows name: the serving lists' jobs, the jobs run for each actor, and what Main::Update calls.
// Any other function is shown as its module and offset.

namespace Diagnostics::Sections::EngineNames
{
	struct Name
	{
		std::uint32_t se = 0, ae = 0;  // Address Library ids of SE 1.5.97 and AE 1.6.1170, 0 where the function is not known
		const char* name = nullptr;
	};

	inline constexpr std::array kNames = {
		Name{ 38090, 39045, "TES animation" },
		Name{ 38086, 39040, "Water audio" },
		Name{ 38087, 39041, "Texture update" },
		Name{ 38089, 39044, "Combat manager" },
		Name{ 38145, 39102, "Partial Terrain Manager Update" },
		Name{ 38091, 39046, "JobListEnd (list 1)" },
		Name{ 38094, 39050, "Actor update" },
		Name{ 38093, 39049, "Wait Player Update 1" },
		Name{ 38096, 39052, "JobListEnd (list 2)" },
		Name{ 38095, 39051, "Actor update end" },
		Name{ 38097, 39053, "Actor movement" },
		Name{ 38099, 39055, "Player animation" },
		Name{ 38105, 39061, "Animation files" },
		Name{ 38106, 39062, "Movement avoid box" },
		Name{ 38100, 39056, "Detection" },
		Name{ 38102, 39058, "Pick reference" },
		Name{ 38107, 39063, "Auto aim" },
		Name{ 38098, 39054, "Actor animation" },
		Name{ 38108, 39064, "Ragdoll animation" },
		Name{ 38118, 39074, "VM update" },
		Name{ 38144, 39101, "ClonePools Update" },
		Name{ 38109, 39065, "Combat and magic" },
		Name{ 38101, 39057, "Destructible" },
		Name{ 38110, 39066, "JobListEnd (list 3)" },
		Name{ 38104, 39060, "Quest for events" },
		Name{ 38088, 39042, "UI" },
		Name{ 38113, 39069, "Process lists" },
		Name{ 38114, 39070, "Update low list helper" },
		Name{ 38126, 39082, "Script clear" },
		Name{ 38103, 39059, "Wait For Shadow Culling" },
		Name{ 38111, 39067, "Cell animations" },
		Name{ 38112, 39068, "Ragdoll post physics" },
		Name{ 38116, 39072, "Reset Low list helper" },
		Name{ 38115, 39071, "Low messages" },
		Name{ 38117, 39073, "VM render-safe" },
		Name{ 38128, 39084, "IO" },
		Name{ 38120, 39076, "JobListEnd (list 4)" },
		Name{ 38121, 39077, "Garbage" },
		Name{ 38122, 39078, "Ref movement" },
		Name{ 38123, 39079, "Path update" },
		Name{ 38124, 39080, "Bounds manager" },
		Name{ 38125, 39081, "Avoidance manager" },
		Name{ 38127, 39083, "Sleep manager" },
		Name{ 38129, 39085, "Havok reset" },
		Name{ 38130, 39086, "Post swap" },
		Name{ 38132, 39088, "Particles" },
		Name{ 38134, 39090, "Pathing and nav-mesh" },
		Name{ 38137, 39093, "JobListEnd (list 5)" },
		Name{ 38133, 39089, "Non render-safe AI" },
		Name{ 38143, 39100, "Animated cell object update" },
		Name{ 38136, 39092, "Post process" },
		Name{ 38135, 39091, "Poll controls" },
		Name{ 38138, 39094, "JobListEnd (list 6)" },
		Name{ 38139, 39096, "Face morphing" },
		Name{ 38131, 39087, "Sky" },
		Name{ 38140, 39097, "Shared particles" },
		Name{ 38141, 39098, "Update grass" },
		Name{ 38142, 39099, "Post reset" },
		Name{ 40428, 41444, "actor movement job" },
		Name{ 40429, 41445, "player movement job" },
		Name{ 40430, 41446, "actor world pass job" },
		Name{ 40431, 41447, "ragdoll post physics of one actor" },
		Name{ 0, 41453, "animation update of one actor" },
		Name{ 35551, 36544, "message loop" },
		Name{ 35565, 36564, "Main::Update" },
		Name{ 35556, 36555, "Main::DrawFrame" },
		Name{ 35578, 36581, "Main::UpdatePlayer" },
		Name{ 34553, 35408, "StartFrameJobs" },
		Name{ 34554, 35409, "WaitForFrameJobs" },
		Name{ 68167, 69516, "WaitForJobTask" },
		Name{ 68009, 69377, "JobList::Wait" },
		Name{ 67315, 68617, "poll the input devices" },
		Name{ 75458, 77243, "Renderer::Lock" },
		Name{ 40296, 41306, "movement queue" },
		Name{ 40358, 41371, "player animation" },
		Name{ 39446, 40522, "player 3D update" },
		Name{ 13151, 13291, "TES cell update" },
		Name{ 35568, 36567, "Main housekeeping" },
	};

	/** @brief The functions by address. Empty on another runtime: an id its library lacks is fatal. */
	inline std::unordered_map<std::uintptr_t, const char*> Resolve()
	{
		std::unordered_map<std::uintptr_t, const char*> out;
		if (!Util::Runtime::In(Util::Runtime::kSeAe))
			return out;
		const bool ae = REL::Module::IsAE();
		for (const auto& [seId, aeId, name] : kNames)
			if (const auto id = ae ? aeId : seId)
				out.emplace(REL::ID(id).address(), name);
		return out;
	}
}
