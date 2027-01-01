#include "Features/DrawcallLimitFix/Features/Portals/DrawnView.h"

#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalWalk.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Utils/ThreadSide.h"
#include "Utils/Zones.h"

#include <Tracy/Tracy.hpp>
#include <array>
#include <cstring>

namespace DCLF::Portals
{
	namespace
	{
		using namespace PortalShapes;

		struct Walks
		{
			PortalWalk walk;
			std::shared_ptr<const DrawnWalk> last;
			std::array<std::byte, 0x188> lastCamera{};
		};

		Walks& State()
		{
			static Walks walks;
			return walks;
		}
	}

	std::array<std::byte, 0x188> CameraBytes(const ::Snapshot::CameraView& a_view)
	{
		std::array<std::byte, 0x188> bytes{};
		const auto world = CameraWorld(a_view.rotation, a_view.position);
		std::memcpy(bytes.data() + kCameraRotation, &world, sizeof(world));
		std::memcpy(bytes.data() + kCameraWorldToCam, a_view.worldToCam, sizeof(a_view.worldToCam));
		std::memcpy(bytes.data() + kCameraFrustum, &a_view.frustum, sizeof(a_view.frustum));
		std::memcpy(bytes.data() + kCameraViewport, &a_view.port, sizeof(a_view.port));
		return bytes;
	}

	std::shared_ptr<const DrawnWalk> DrawnPrograms()
	{
		ThreadSide::ExpectRender("the drawn portal walk");
		const auto* context = PortalViews::Get().FrameContext();
		const auto& view = ::Snapshot::FrameCamera::View();
		if (!context || !context->graph || !view.valid)
			return nullptr;
		const auto camera = CameraBytes(view);
		auto& s = State();
		if (s.last && s.last->generation == context->generation && s.lastCamera == camera)
			return s.last;
		DCLF_ZONE("CS.DCLF.Portals.DrawnWalk");
		auto walk = std::make_shared<DrawnWalk>();
		walk->generation = context->generation;
		s.walk.RunMain(*context->graph, camera.data(), context->cameraRoom);
		s.walk.EncodeMain(*context->sharedPrograms, walk->words);
		const auto& walked = s.walk.Current();
		walk->unbound = walked.visibleUnbound;
		walk->reached.reserve(walked.roomKeys.size());
		for (const void* room : walked.roomKeys)
			walk->reached.push_back(GraphIndexOf(context->rooms.get(), room));
		s.last = walk;
		s.lastCamera = camera;
		return walk;
	}
}
