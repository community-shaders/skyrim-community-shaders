// Mirrors each BGSDecalNode's decal array. Edits push a node update, and the capture records the array again.

#include "Features/DrawcallLimitFix/Features/Decals/Decals.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/NodeCaptures.h"

namespace DCLF::Features::Decals
{
	namespace
	{
		// Covers append (AE 15294) and the erase paths (AE 15288, AE 15289, AE 15290, AE 15291).
		// Runs after the call, so the node already holds its new decals.
		void OnDecalArrayEdit(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			Extensions::PushNodeUpdate(SceneWriter::Arg<RE::NiAVObject*>(a_event, 0), Api::kNodeFieldCaptured);
		}
	}

	const void* DecalNodeRtti()
	{
		static const REL::Relocation<const RE::NiRTTI*> decalNode{ RE::BGSDecalNode::Ni_RTTI };
		return decalNode.get();
	}

	void InstallDecalHooks()
	{
		SceneWriter::FollowCall(SWF_HOOK_DECAL_ARRAY_EDIT, &OnDecalArrayEdit, SWF_PHASE_POST);
	}
}

namespace SceneRenderer::Api
{
	bool HasOrderedList(const void* a_rtti) { return a_rtti == DCLF::Features::Decals::DecalNodeRtti(); }

	// Array order. OnVisible culls these last to first.
	void CaptureOrderedList(const RE::NiAVObject& a_node, std::vector<const void*>& a_out)
	{
		for (const auto& decal : static_cast<const RE::BGSDecalNode&>(a_node).GetRuntimeData().decals)
			a_out.push_back(decal ? decal->Get3D() : nullptr);
	}
}
