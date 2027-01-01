#include "MeshReleaseWatch.h"

#include "EnginePorts/Buffers/EngineBuffers.h"
#include "RenderGraph/Async/EventQueue.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"
#include "Utils/CodeAddress.h"

#include <ankerl/unordered_dense.h>

#include <atomic>
#include <cstdint>
#include <utility>

namespace SceneRenderer::MeshReleaseWatch
{
	namespace
	{
		struct Holder
		{
			RE::NiPointer<RE::BSGeometry> geometry;  // holder: DCLF.MeshReleaseWatch.Holders
			// The record's, only compared. Null for one that isn't.
			const void* mesh = nullptr;
			const void* partition = nullptr;
		};
		// The scene lane and the sampling jobs push, the main thread drains.
		RenderGraph::Frame::EventQueue<Holder, 256> holders;
		// Main thread only: the partition each geometry was last captured again with. Emptied when no copy is watched.
		ankerl::unordered_dense::map<const void*, const void*> recaptured;

		/** @brief Logs only the first few: a RaceMenu slider drag makes one per shape per step. */
		void LogReplaced(const char* a_what, const RE::BSGeometry& a_geometry, const void* a_before, const void* a_now)
		{
			static std::uint64_t s_captured = 0;
			if (s_captured++ < 16)
				logger::info("[DCLF] {} of {} replaced outside the engine's writers ({:p} -> {:p}): captured again", a_what, a_geometry.name.c_str(), a_before, a_now);
		}

		void CheckMesh(const RE::BSGeometry& a_geometry, const void* a_known)
		{
			const void* now = a_geometry.GetGeometryRuntimeData().rendererData;
			// One that left the world is captured whole at its next attach.
			if (!a_known || now == a_known || !SceneCapture::InWorld(&a_geometry))
				return;
			LogReplaced("mesh", a_geometry, a_known, now);
			Scene::PushGeometryUpdate(&a_geometry, SceneCapture::GeometryRecord::kRenderer);
			// XPMF changes the shape's alpha property with its mesh, and that is not reported either.
			Scene::PushLeafUpdate(a_geometry);
		}

		void CheckPartition(const RE::BSGeometry& a_geometry, const void* a_known)
		{
			if (!a_known)
				return;
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			const void* now = skin ? skin->skinPartition.get() : nullptr;
			if (!now || now == a_known) {
				recaptured.erase(&a_geometry);
				return;
			}
			// Once per new partition: the plan takes the new one a few frames later, and the sampling names the geometry until then.
			if (std::exchange(recaptured[&a_geometry], now) == now)
				return;
			LogReplaced("skin partition", a_geometry, a_known, now);
			using G = SceneCapture::GeometryRecord;
			Scene::PushGeometryUpdate(&a_geometry, G::kSkin | G::kRenderer);
		}

		// The last reference to a geometry goes back through the engine lane, as every other DCLF reference does.
		void Release(Holder&& a_holder)
		{
			Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(a_holder.geometry)));
		}

		namespace H = ::Snapshot::Holders;
		[[maybe_unused]] const bool g_holders = H::Register({ .name = "DCLF.MeshReleaseWatch.Holders",
			.bound = H::Bound::World,
			.side = H::Side::Any,
			.count = [] { return H::Count{ .items = holders.Count() }; },
			.holds = "a geometry whose mesh or skin partition the main thread's next check compares",
			.end = &CheckHolders,
			.endSide = H::Side::Game });
		// Shapes are still named out of the world, and no frame checks them then. A plugin may replace a mesh of the player
		// during a loading screen.
		[[maybe_unused]] const bool g_outOfWorldDrain = H::AddOutOfWorldDrain(H::Side::Game, &CheckHolders);

		/** @brief On the plugin's thread, before the engine's release. a_mesh is a key from here on. */
		void OnPluginRelease(const void* a_mesh, const void* a_caller)
		{
			static std::atomic_flag logged;
			if (!logged.test_and_set(std::memory_order_relaxed))
				logger::info("[DCLF] {} releases meshes itself: the shapes that drew them are compared", Util::CodeAddress::ModuleNameAt(a_caller));
			// The mark on the mesh refuses a capture from a load that has it.
			SceneTracker::Get().PushWritten(a_mesh, [&] {
				SceneCapture::Update update;
				update.releasedMesh = a_mesh;
				return update;
			});
		}
	}

	void Install()
	{
		::RenderGraph::Engine::Buffers::SetPluginReleaseHandler(&OnPluginRelease);
	}

	void NoteHolder(RE::NiPointer<RE::BSGeometry> a_geometry, const void* a_mesh, const void* a_partition)
	{
		if (a_geometry && (a_mesh || a_partition))
			holders.Push({ std::move(a_geometry), a_mesh, a_partition });
	}

	void CheckHolders()
	{
		if (!::FrameAnchors::IsMainThread())
			return;
		if (!recaptured.empty() && !SkinPartitionWatch::Any())
			recaptured.clear();
		if (holders.Empty())
			return;
		// A geometry may have been named several times since the last check. The newest entry has the newest record's pointer.
		ankerl::unordered_dense::map<const void*, Holder> named;
		holders.Drain([&](Holder&& a_holder) {
			auto& entry = named[a_holder.geometry.get()];
			if (!a_holder.mesh)
				a_holder.mesh = entry.mesh;
			if (!a_holder.partition)
				a_holder.partition = entry.partition;
			Release(std::exchange(entry, std::move(a_holder)));
		});
		for (auto& [key, holder] : named) {
			CheckMesh(*holder.geometry, holder.mesh);
			CheckPartition(*holder.geometry, holder.partition);
			Release(std::move(holder));
		}
	}
}
