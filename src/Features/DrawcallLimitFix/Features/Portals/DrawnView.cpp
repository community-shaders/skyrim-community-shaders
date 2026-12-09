// The render side's portal walk at the drawn camera (DrawnView.h).

#include "Features/DrawcallLimitFix/Features/Portals/DrawnView.h"

#include "Features/DrawcallLimitFix/Diagnostics/Reports/Schedule.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"

#include <Tracy/Tracy.hpp>
#include <array>
#include <cstring>
#include <mutex>

namespace DCLF::Portals
{
	namespace
	{
		using namespace PortalShapes;

		/** @brief An NiCamera's bytes the walk reads, from a CameraView: rotation, eye and scale, worldToCam, frustum and port. */
		std::array<std::byte, 0x188> CameraBytes(const ::Snapshot::CameraView& a_view)
		{
			std::array<std::byte, 0x188> bytes{};
			RE::NiTransform world;
			world.rotate = a_view.rotation;
			world.translate = a_view.position;
			world.scale = 1.0f;
			std::memcpy(bytes.data() + kCameraRotation, &world, sizeof(world));
			std::memcpy(bytes.data() + kCameraWorldToCam, a_view.worldToCam, sizeof(a_view.worldToCam));
			std::memcpy(bytes.data() + kCameraFrustum, &a_view.frustum, sizeof(a_view.frustum));
			std::memcpy(bytes.data() + kCameraViewport, &a_view.port, sizeof(a_view.port));
			return bytes;
		}

		struct Walks
		{
			std::mutex lock;
			std::unique_ptr<PortalViews> walker = PortalViews::Walker();
			std::shared_ptr<const DrawnWalk> last;
			std::array<std::byte, 0x188> lastCamera{};
			// The report: walks, the callers a cached walk answered, and the walks' time.
			std::uint64_t walks = 0, hits = 0, sumRooms = 0;
			double sumMs = 0.0, maxMs = 0.0;
			Reports::Window window;
		};

		Walks& State()
		{
			static Walks walks;
			return walks;
		}
	}

	std::shared_ptr<const DrawnWalk> DrawnPrograms()
	{
		if (!::Snapshot::FrameCamera::Owned())
			return nullptr;
		const auto* context = PortalViews::Get().FrameContext();
		const auto& view = ::Snapshot::FrameCamera::View();
		if (!context || !context->graph || !view.valid)
			return nullptr;
		const auto camera = CameraBytes(view);
		auto& s = State();
		std::scoped_lock lock(s.lock);
		if (s.last && s.last->generation == context->generation && s.lastCamera == camera) {
			++s.hits;
			return s.last;
		}
		DCLF_ZONE("CS.DCLF.Portals.DrawnWalk");
		LARGE_INTEGER start{}, end{};
		QueryPerformanceCounter(&start);
		auto walk = std::make_shared<DrawnWalk>();
		walk->generation = context->generation;
		if (!s.walker->WalkCopy(*context, camera.data(), walk->words))
			return nullptr;
		QueryPerformanceCounter(&end);
		static const double msPerTick = Reports::MsPerTick();
		walk->ms = static_cast<double>(end.QuadPart - start.QuadPart) * msPerTick;
		const auto& walked = s.walker->Current();
		walk->unbound = walked.visibleUnbound;
		walk->reached.reserve(walked.roomKeys.size());
		for (const void* room : walked.roomKeys) {
			std::int32_t index = -1;
			if (context->rooms)
				if (const auto it = context->rooms->find(room); it != context->rooms->end())
					index = static_cast<std::int32_t>(it->second);
			walk->reached.push_back(index);
		}
		++s.walks;
		s.sumMs += walk->ms;
		s.maxMs = std::max(s.maxMs, walk->ms);
		s.sumRooms += walk->reached.size();
		if (s.window.Tick()) {
			logger::info("[DCLF] drawn portal walk: {} walks, {:.3f} ms mean, {:.3f} ms max; {:.1f} rooms reached mean; {} callers answered from the frame's walk",
				s.walks, s.sumMs / static_cast<double>(s.walks), s.maxMs, static_cast<double>(s.sumRooms) / static_cast<double>(s.walks), s.hits);
			s.walks = s.hits = s.sumRooms = 0;
			s.sumMs = s.maxMs = 0.0;
		}
		s.last = walk;
		s.lastCamera = camera;
		return walk;
	}

	bool UseDrawnPrograms(std::vector<std::uint32_t>& a_words)
	{
		const auto walk = DrawnPrograms();
		if (!walk)
			return false;
		a_words = walk->words;
		return true;
	}
}
