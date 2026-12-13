// The coordinator's singleton and its per-geometry lookups.

#include "Internal.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"

namespace DCLF::Scene
{
	Coordinator& Coordinator::Get()
	{
		static Coordinator store;
		return store;
	}

	std::uint32_t Coordinator::SceneStep() const
	{
		return sceneWorkThread ? sceneFrame : FrameView::Get().SceneStep();
	}

	std::int32_t Coordinator::FindObject(const RE::BSGeometry* a_geometry) const
	{
		const auto it = tracked.find(const_cast<RE::BSGeometry*>(a_geometry));
		return it == tracked.end() || it->second.objectStamp != objectStamp ? -1 : static_cast<std::int32_t>(it->second.objectId);
	}

	Ineligible Coordinator::Classify(RE::BSGeometry* a_geometry) const
	{
		auto it = tracked.find(a_geometry);
		if (it == tracked.end())
			return Ineligible::NotTriShape;
		const SceneCapture::LiveLeaf leaf(*a_geometry);
		const Ineligible reason = Eligibility::Static(leaf.view, nullptr, nullptr, RootAdmitted(it->second, leaf.view.Type()));
		return reason != Ineligible::None ? reason : ClassifyFrame(it->second);
	}

}
