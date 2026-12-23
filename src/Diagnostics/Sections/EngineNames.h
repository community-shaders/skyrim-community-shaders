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
		REL::RelocationID id;  // of SE 1.5.97 and AE 1.6.1170, 0 where the function is not known
		const char* name = nullptr;
	};

	inline const std::array kNames = {
		Name{ REL::RelocationID(38090, 39045), "TES animation" },
		Name{ REL::RelocationID(38086, 39040), "Water audio" },
		Name{ REL::RelocationID(38087, 39041), "Texture update" },
		Name{ REL::RelocationID(38089, 39044), "Combat manager" },
		Name{ REL::RelocationID(38145, 39102), "Partial Terrain Manager Update" },
		Name{ REL::RelocationID(38091, 39046), "JobListEnd (list 1)" },
		Name{ REL::RelocationID(38094, 39050), "Actor update" },
		Name{ REL::RelocationID(38093, 39049), "Wait Player Update 1" },
		Name{ REL::RelocationID(38096, 39052), "JobListEnd (list 2)" },
		Name{ REL::RelocationID(38095, 39051), "Actor update end" },
		Name{ REL::RelocationID(38097, 39053), "Actor movement" },
		Name{ REL::RelocationID(38099, 39055), "Player animation" },
		Name{ REL::RelocationID(38105, 39061), "Animation files" },
		Name{ REL::RelocationID(38106, 39062), "Movement avoid box" },
		Name{ REL::RelocationID(38100, 39056), "Detection" },
		Name{ REL::RelocationID(38102, 39058), "Pick reference" },
		Name{ REL::RelocationID(38107, 39063), "Auto aim" },
		Name{ REL::RelocationID(38098, 39054), "Actor animation" },
		Name{ REL::RelocationID(38108, 39064), "Ragdoll animation" },
		Name{ REL::RelocationID(38118, 39074), "VM update" },
		Name{ REL::RelocationID(38144, 39101), "ClonePools Update" },
		Name{ REL::RelocationID(38109, 39065), "Combat and magic" },
		Name{ REL::RelocationID(38101, 39057), "Destructible" },
		Name{ REL::RelocationID(38110, 39066), "JobListEnd (list 3)" },
		Name{ REL::RelocationID(38104, 39060), "Quest for events" },
		Name{ REL::RelocationID(38088, 39042), "UI" },
		Name{ REL::RelocationID(38113, 39069), "Process lists" },
		Name{ REL::RelocationID(38114, 39070), "Update low list helper" },
		Name{ REL::RelocationID(38126, 39082), "Script clear" },
		Name{ REL::RelocationID(38103, 39059), "Wait For Shadow Culling" },
		Name{ REL::RelocationID(38111, 39067), "Cell animations" },
		Name{ REL::RelocationID(38112, 39068), "Ragdoll post physics" },
		Name{ REL::RelocationID(38116, 39072), "Reset Low list helper" },
		Name{ REL::RelocationID(38115, 39071), "Low messages" },
		Name{ REL::RelocationID(38117, 39073), "VM render-safe" },
		Name{ REL::RelocationID(38128, 39084), "IO" },
		Name{ REL::RelocationID(38120, 39076), "JobListEnd (list 4)" },
		Name{ REL::RelocationID(38121, 39077), "Garbage" },
		Name{ REL::RelocationID(38122, 39078), "Ref movement" },
		Name{ REL::RelocationID(38123, 39079), "Path update" },
		Name{ REL::RelocationID(38124, 39080), "Bounds manager" },
		Name{ REL::RelocationID(38125, 39081), "Avoidance manager" },
		Name{ REL::RelocationID(38127, 39083), "Sleep manager" },
		Name{ REL::RelocationID(38129, 39085), "Havok reset" },
		Name{ REL::RelocationID(38130, 39086), "Post swap" },
		Name{ REL::RelocationID(38132, 39088), "Particles" },
		Name{ REL::RelocationID(38134, 39090), "Pathing and nav-mesh" },
		Name{ REL::RelocationID(38137, 39093), "JobListEnd (list 5)" },
		Name{ REL::RelocationID(38133, 39089), "Non render-safe AI" },
		Name{ REL::RelocationID(38143, 39100), "Animated cell object update" },
		Name{ REL::RelocationID(38136, 39092), "Post process" },
		Name{ REL::RelocationID(38135, 39091), "Poll controls" },
		Name{ REL::RelocationID(38138, 39094), "JobListEnd (list 6)" },
		Name{ REL::RelocationID(38139, 39096), "Face morphing" },
		Name{ REL::RelocationID(38131, 39087), "Sky" },
		Name{ REL::RelocationID(38140, 39097), "Shared particles" },
		Name{ REL::RelocationID(38141, 39098), "Update grass" },
		Name{ REL::RelocationID(38142, 39099), "Post reset" },
		Name{ REL::RelocationID(40428, 41444), "actor movement job" },
		Name{ REL::RelocationID(40429, 41445), "player movement job" },
		Name{ REL::RelocationID(40430, 41446), "actor world pass job" },
		Name{ REL::RelocationID(40431, 41447), "ragdoll post physics of one actor" },
		Name{ REL::RelocationID(0, 41453), "animation update of one actor" },
		Name{ REL::RelocationID(35551, 36544), "message loop" },
		Name{ REL::RelocationID(35565, 36564), "Main::Update" },
		Name{ REL::RelocationID(35556, 36555), "Main::DrawFrame" },
		Name{ REL::RelocationID(35578, 36581), "Main::UpdatePlayer" },
		Name{ REL::RelocationID(34553, 35408), "StartFrameJobs" },
		Name{ REL::RelocationID(34554, 35409), "WaitForFrameJobs" },
		Name{ REL::RelocationID(68167, 69516), "WaitForJobTask" },
		Name{ REL::RelocationID(68009, 69377), "JobList::Wait" },
		Name{ REL::RelocationID(67315, 68617), "poll the input devices" },
		Name{ REL::RelocationID(75458, 77243), "Renderer::Lock" },
		Name{ REL::RelocationID(40296, 41306), "movement queue" },
		Name{ REL::RelocationID(40358, 41371), "player animation" },
		Name{ REL::RelocationID(39446, 40522), "player 3D update" },
		Name{ REL::RelocationID(13151, 13291), "TES cell update" },
		Name{ REL::RelocationID(35568, 36567), "Main housekeeping" },
	};

	/** @brief The functions by address. Empty on another runtime: an id its library lacks is fatal. */
	inline std::unordered_map<std::uintptr_t, const char*> Resolve()
	{
		std::unordered_map<std::uintptr_t, const char*> out;
		if (!Util::Runtime::In(Util::Runtime::kSeAe))
			return out;
		for (const auto& [id, name] : kNames)
			if (id.id())
				out.emplace(id.address(), name);
		return out;
	}
}
