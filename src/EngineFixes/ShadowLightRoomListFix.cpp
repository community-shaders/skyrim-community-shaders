#include "ShadowLightRoomListFix.h"

EngineFix::Result ShadowLightRoomListFix::Install()
{
	stl::detour_thunk<EnableLight>(REL::RelocationID(99708, 106342));
	return Detoured<EnableLight>() ? Result::Applied : Refuse("ShadowSceneNode::EnableLight could not be hooked");
}

void ShadowLightRoomListFix::EnableLight::thunk(RE::ShadowSceneNode* shadowSceneNode, RE::BSLight* light)
{
	if (!light->IsShadowLight()) {
		func(shadowSceneNode, light);
		return;
	}

	auto& rooms = static_cast<RE::BSShadowLight*>(light)->GetRuntimeData().sceneAccumArray;
	const auto staleCount = rooms.size();
	func(shadowSceneNode, light);

	// A hidden or faded light adds nothing and must keep its list: an empty one makes the light draw the whole scene.
	if (staleCount == 0 || rooms.size() <= staleCount)
		return;
	std::move(rooms.begin() + staleCount, rooms.end(), rooms.begin());
	rooms.resize(rooms.size() - staleCount);
}
