// The game half captures a slice of tracked objects live, and the next pass compares it with the mirror after its events. A differing
// field that the next batch does not write either is an offender: no hook sees its writer.

#if !defined(CS_NO_DCLF_DIAGNOSTICS)

#	include "SceneObservers.h"
#	include "SceneRenderer/EngineAccess/SceneClock.h"
#	include "Utils/Zones.h"

#	include <ORGModuleServices/Async/LatestSlot.h>

#	include "Features/DrawcallLimitFix/Diagnostics/PlayerParity.h"
#	include "Features/DrawcallLimitFix/Diagnostics/Scene/SceneView.h"
#	include "Features/DrawcallLimitFix/SceneRendererNames.h"
#	include "SceneRenderer/Extensions/ObjectContributors.h"
#	include "SceneRenderer/Extensions/Views.h"
#	include "SceneRenderer/Observe/Hooks.h"
#	include "SceneRenderer/Observe/Observation.h"
#	include "SceneRenderer/Scene/Coordinator/Internal.h"

#	include <fmt/ranges.h>

namespace DCLF::Diagnostics
{
	namespace
	{
		using V = SceneView;

		/** @brief A slice for the game half to capture. It drops the held geometries. */
		struct MirrorProbeRequest
		{
			std::vector<RE::NiPointer<RE::BSGeometry>> geometries;
			std::uint32_t session = 0;
		};

		/** @brief A slice captured live, with each record's owning reference form ID, 0 above any reference's root. */
		struct MirrorProbe
		{
			SceneCapture::Records records;
			ankerl::unordered_dense::map<const void*, std::uint32_t> owners;
			// Sorted. The engine hides and shows these nodes around views within a frame, so their hidden bit is not compared.
			std::vector<const void*> frameLocalHidden;
			std::size_t left = 0;  // the slice's geometries the time budget left out
			std::uint32_t session = 0;
		};

		/** @brief The coordinator's, but for what passes to and from the game half. */
		struct MirrorParityState
		{
			// The next slice's position and the frame it was asked in, then the fields that updates wrote since the last check.
			std::size_t probeCursor = 0;
			std::uint32_t probeFrame = ~0u;
			std::unique_ptr<MirrorProbe> batchProbe, probe;
			SceneMirror::FieldMap eventFields;
			// To the game half, one slice at a time, and back.
			RenderGraph::Frame::EventQueue<std::shared_ptr<MirrorProbeRequest>, 16> probeRequests;
			org::async::LatestSlot<MirrorProbe> probePosted;
			bool probeAwaited = false;  // from the request until its probe is compared
			// Counts the times the monitor was turned on. A probe asked for before the last one may be older than events that are forgotten.
			std::uint32_t session = 0;
			struct Pending
			{
				std::uint8_t type = 0;
				std::uint32_t fields = 0;
				std::string what;
				std::uint32_t owner = 0;  // MirrorProbe::owners
			};
			ankerl::unordered_dense::map<std::uintptr_t, Pending> pending;  // by SceneMirror::Key
			// Since the last report.
			std::uint64_t probes = 0, checked = 0, absent = 0, missed = 0;
			std::string firstAbsent;
		};

		MirrorParityState& MirrorState()
		{
			static MirrorParityState state;
			return state;
		}

		/**
		 * @brief a_live with a_mirror's number of quads. For a type that sizes its own palette block, such as particle shader geometry: the engine
		 * changes the number at each update, its feature snapshots the quads, and the record is captured again only when they outgrow the block.
		 */
		SceneCapture::GeometryRecord WithQuadsOf(const SceneCapture::GeometryRecord& a_live, const SceneCapture::GeometryRecord& a_mirror)
		{
			auto live = a_live;
			live.vertexCount = a_mirror.vertexCount;
			live.triangleCount = a_mirror.triangleCount;
			live.particles.capacity = a_mirror.particles.capacity;
			return live;
		}

		/**
		 * @brief a_property's record for the probe, its material read under a reference, since another thread may swap and free it meanwhile.
		 * A property whose material gave no reference is left out: its record would lack the material's values.
		 */
		void CaptureLiveProperty(const RE::BSShaderProperty& a_property, SceneCapture::Records& a_out)
		{
			using Property = SceneCapture::PropertyRecord;
			constexpr std::uint32_t kAll = ~0u;
			auto update = SceneCapture::CapturePropertyFields(a_property, kAll);
			if (update.fields == kAll)
				a_out.properties.push_back(std::move(std::get<Property>(update.record)));
		}

		/** @brief a_geometry's records, without what its type's feature copies. Main thread. */
		void CaptureLive(const RE::BSGeometry& a_geometry, SceneCapture::Records& a_out)
		{
			a_out.nodes.push_back(SceneCapture::CaptureNode(a_geometry));
			a_out.geometries.push_back(SceneCapture::CaptureGeometry(a_geometry, false));
			const auto& g = a_out.geometries.back();
			const auto hold = [](const void* a_object) { return RE::NiPointer<RE::NiRefObject>(static_cast<RE::NiRefObject*>(const_cast<void*>(a_object))); };  // lifetime-ok: the live geometry holds it until this takes its own
			const auto property = hold(g.property), layer = hold(g.layerProperty), alpha = hold(g.alpha);
			if (property)
				CaptureLiveProperty(*static_cast<const RE::BSShaderProperty*>(g.property), a_out);  // lifetime-ok: held above
			if (layer)
				CaptureLiveProperty(*static_cast<const RE::BSShaderProperty*>(g.layerProperty), a_out);  // lifetime-ok: held above
			if (alpha)
				a_out.alphas.push_back(SceneCapture::CaptureAlpha(*static_cast<const RE::NiAlphaProperty*>(g.alpha)));  // lifetime-ok: held above
		}

		/** @brief Settles the last probe's pending differences first. */
		void Check(const SceneMirror& a_mirror, const MirrorProbe& a_probe)
		{
			auto& m = MirrorState();
			auto& pending = m.pending;
			for (const auto& [pendingKey, p] : pending) {
				const auto fields = m.eventFields.find(pendingKey);
				if (fields != m.eventFields.end() && (fields->second & p.fields) == p.fields)
					continue;  // an event came late
				++m.missed;
				PlayerParity::NoteMissed(reinterpret_cast<const void*>(pendingKey & ~std::uintptr_t(7)), p.owner, p.type, p.fields, p.what);
			}
			pending.clear();
			++m.probes;
			auto compare = [&](std::uint8_t a_type, const auto& a_live, const auto* a_mirror, auto a_fields, const char* a_name) {
				++m.checked;
				if (!a_mirror) {
					if (m.absent++ == 0)
						m.firstAbsent = fmt::format("{} {} '{}'", SceneMirror::kTypeNames[a_type], a_live.key, a_name ? a_name : "");
					return;
				}
				std::uint32_t differ = a_mirror->Differ(a_live);
				if (a_type == 0 && std::ranges::binary_search(a_probe.frameLocalHidden, a_live.key))
					differ &= ~SceneCapture::NodeRecord::kHidden;
				if constexpr (std::is_same_v<std::decay_t<decltype(a_live)>, SceneCapture::GeometryRecord>) {
					if ((differ & SceneCapture::GeometryRecord::kRenderer) && Extensions::GeometryTypeContributionOf(a_live.type).paletteUnits)
						differ = a_mirror->Differ(WithQuadsOf(a_live, *a_mirror));
				}
				// An update since the last check may be newer than the probe, and the mirror right. The next probe of the object compares these again.
				const auto key = reinterpret_cast<std::uintptr_t>(a_live.key) | a_type;
				if (const auto written = m.eventFields.find(key); written != m.eventFields.end())
					differ &= ~written->second;
				if (!differ)
					return;
				std::string what = fmt::format("{} {} '{}': {}", SceneMirror::kTypeNames[a_type], a_live.key, a_name ? a_name : "", a_fields(differ));
				if constexpr (std::is_same_v<std::decay_t<decltype(a_live)>, SceneCapture::NodeRecord>) {
					if (differ & (SceneCapture::NodeRecord::kFadeNear | SceneCapture::NodeRecord::kFadeFar | SceneCapture::NodeRecord::kFadeType))
						what += fmt::format(" (near {} -> {}, far {} -> {}, type {} -> {}; capture {})", a_mirror->fadeNear,
							a_live.fadeNear, a_mirror->fadeFar, a_live.fadeFar, a_mirror->fadeType, a_live.fadeType, a_mirror->sequence);
					if (differ & SceneCapture::NodeRecord::kFlags)
						what += fmt::format(" (flags {:#x} -> {:#x})", a_mirror->flags, a_live.flags);
					if (differ & (SceneCapture::NodeRecord::kFadeCurrent | SceneCapture::NodeRecord::kFadeLevel | SceneCapture::NodeRecord::kFadeDoor))
						what += fmt::format(" (current fade {} -> {}, LOD level {} -> {}, screen door {} -> {}; capture {})",
							a_mirror->currentFade, a_live.currentFade, a_mirror->fadeLevel, a_live.fadeLevel, a_mirror->fadeDoor, a_live.fadeDoor, a_mirror->sequence);
					if (differ & (SceneCapture::NodeRecord::kBody | SceneCapture::NodeRecord::kFade109))
						what += fmt::format(" (body {} -> {}, +0x109 {:#x} -> {:#x}; capture {})", a_mirror->body, a_live.body, a_mirror->fade109,
							a_live.fade109, a_mirror->sequence);
				}
				if constexpr (std::is_same_v<std::decay_t<decltype(a_live)>, SceneCapture::GeometryRecord>) {
					if (differ & SceneCapture::GeometryRecord::kRenderer)
						what += fmt::format(" (type {}, renderer data {} -> {}, vertices {} -> {}, triangles {} -> {}, layout {:#x} -> {:#x}, particles {} -> {})",
							a_live.type, a_mirror->rendererData, a_live.rendererData, a_mirror->vertexCount, a_live.vertexCount, a_mirror->triangleCount,
							a_live.triangleCount, a_mirror->vertexDesc, a_live.vertexDesc, a_mirror->particles.capacity, a_live.particles.capacity);
				}
				if constexpr (std::is_same_v<std::decay_t<decltype(a_live)>, SceneCapture::AlphaRecord>)
					what += fmt::format(" (flags {:#x} -> {:#x}, threshold {} -> {})", a_mirror->flags, a_live.flags, a_mirror->threshold, a_live.threshold);
				if constexpr (std::is_same_v<std::decay_t<decltype(a_live)>, SceneCapture::PropertyRecord>) {
					const char* writer = a_mirror->writer == 1 ? "a capture" : a_mirror->writer == 2 ? "an update" :
					                                                                                   "?";
					const auto* rtti = static_cast<const RE::NiRTTI*>(a_live.rtti);  // lifetime-ok: RTTI is static data
					what += fmt::format(" (a {})", rtti ? rtti->GetName() : "?");
					if (differ & SceneCapture::PropertyRecord::kMaterial)
						what += fmt::format(" (material {} -> {}, feature {} -> {}; captured frame {} thread {}, last written by {} at frame {}; now frame {})",
							a_mirror->material, a_live.material, a_mirror->feature, a_live.feature, a_mirror->capturedFrame, a_mirror->thread, writer,
							a_mirror->writtenFrame, SceneRenderer::SceneClock::Step());
					if (differ & SceneCapture::PropertyRecord::kFlags)
						what += fmt::format(" (flags {:#x} -> {:#x}, bits {:#x}; captured frame {} thread {} sequence {}, last written by {} at frame {}; now frame {} sequence {})",
							a_mirror->flags, a_live.flags, a_mirror->flags ^ a_live.flags, a_mirror->capturedFrame, a_mirror->thread, a_mirror->sequence,
							writer,
							a_mirror->writtenFrame, SceneRenderer::SceneClock::Step(),
							SceneCapture::NextSequence());
					if (differ & (SceneCapture::PropertyRecord::kProjected | SceneCapture::PropertyRecord::kLandBlend))
						what += fmt::format(" (projected [{}] -> [{}], land blend [{}] -> [{}]; captured frame {} thread {}, last written by {} at frame {}; now frame {})",
							fmt::join(a_mirror->projected, " "), fmt::join(a_live.projected, " "), fmt::join(a_mirror->landBlend, " "),
							fmt::join(a_live.landBlend, " "), a_mirror->capturedFrame, a_mirror->thread, writer,
							a_mirror->writtenFrame, SceneRenderer::SceneClock::Step());
				}
				auto& p = pending[key];
				p.type = a_type;
				p.fields |= differ;
				if (const auto owner = a_probe.owners.find(a_live.key); owner != a_probe.owners.end())
					p.owner = owner->second;
				if (p.what.empty())
					p.what = what;
			};
			for (const auto& n : a_probe.records.nodes)
				compare(0, n, a_mirror.Node(n.key), SceneMirror::Fields<SceneCapture::NodeRecord>, n.name.c_str());
			for (const auto& g : a_probe.records.geometries) {
				const auto* node = a_mirror.Node(g.key);
				compare(1, g, a_mirror.Geometry(g.key), SceneMirror::Fields<SceneCapture::GeometryRecord>, node ? node->name.c_str() : nullptr);
			}
			for (const auto& p : a_probe.records.properties)
				compare(2, p, a_mirror.Property(p.key), SceneMirror::Fields<SceneCapture::PropertyRecord>, nullptr);
			for (const auto& a : a_probe.records.alphas)
				compare(3, a, a_mirror.Alpha(a.key), SceneMirror::Fields<SceneCapture::AlphaRecord>, nullptr);
		}

		void OnUpdateApplied(const MirrorUpdateApplied& a_event)
		{
			if (a_event.key)
				MirrorState().eventFields[SceneMirror::Key(a_event.key, a_event.type)] |= a_event.fields;
		}

		void OnEventsCollecting(const EventsCollecting&)
		{
			// Taken before the drains, so every event older than its capture is in this batch or an earlier one.
			auto& m = MirrorState();
			if (auto posted = m.probePosted.Take(); posted && posted->session == m.session)
				m.batchProbe = std::move(posted);
		}

		void OnEventsApplied(const MirrorEventsApplied&)
		{
			auto& m = MirrorState();
			if (m.batchProbe)
				m.probe = std::move(m.batchProbe);
		}

		void PostProbeRequest(const Scene::Coordinator& a_store)
		{
			// The request holds each geometry, since its entry may let go before the capture.
			auto& m = MirrorState();
			const auto& tracked = V::tracked(a_store);
			const std::uint32_t sceneFrame = V::sceneFrame(a_store);
			if (tracked.empty() || m.probeFrame == sceneFrame || m.probeAwaited)
				return;
			m.probeFrame = sceneFrame;
			constexpr std::size_t kSlice = 256;
			auto request = std::make_shared<MirrorProbeRequest>();
			request->session = m.session;
			request->geometries.reserve(std::min(kSlice, tracked.size()));
			auto it = tracked.begin() + static_cast<std::ptrdiff_t>(std::min(m.probeCursor, tracked.size()));
			for (std::size_t n = 0; n < std::min(kSlice, tracked.size()); ++n, ++it) {
				if (it == tracked.end())
					it = tracked.begin();
				if (it->second.geometry)
					request->geometries.push_back(it->second.geometry);
			}
			m.probeCursor = static_cast<std::size_t>(it - tracked.begin());
			m.probeAwaited = true;
			m.probeRequests.Push(std::move(request));
		}

		void OnCheckPoint(const On<ScenePoint::MirrorCheckPoint>&)
		{
			auto& m = MirrorState();
			// The monitor just turned on, so what was kept is stale.
			if (PlayerParity::TakeReset()) {
				m.pending.clear();
				m.probe.reset();
				m.batchProbe.reset();
				(void)m.probePosted.Take();
				m.probeAwaited = false;
				++m.session;
				m.eventFields.clear();
				return;
			}
			if (m.probe) {
				DCLF_ZONE("CS.DCLF.Scene.MirrorParity");
				Check(V::mirror(Scene::Coordinator::Get()), *m.probe);
				m.eventFields.clear();
				// The next slice starts with what this one left out.
				const auto count = V::tracked(Scene::Coordinator::Get()).size();
				if (const auto left = m.probe->left; left && count)
					m.probeCursor = (m.probeCursor % count + count - left % count) % count;
				m.probe.reset();
				m.probeAwaited = false;
				PlayerParity::NoteCheck();
			}
			// Most passes bring no probe. Their events still explain a difference that waits for the next check, and may be newer than a probe on its way.
			if (m.pending.empty() && !m.probeAwaited)
				m.eventFields.clear();
			PostProbeRequest(Scene::Coordinator::Get());
		}

		void OnProbePoint(const On<ScenePoint::MirrorProbePoint>&)
		{
			PlayerParity::TakeRequest();
			PlayerParity::NameOffenders();
			auto& m = MirrorState();
			// The newest slice alone.
			std::shared_ptr<MirrorProbeRequest> request;
			m.probeRequests.Drain([&request](std::shared_ptr<MirrorProbeRequest>&& a_request) { request = std::move(a_request); });
			if (!request)
				return;
			DCLF_ZONE("CS.DCLF.Ingest.ProbeMirror");
			// Each geometry's records and its ancestors' up to the world root, once each. The owner is the nearest reference above.
			auto probe = std::make_unique<MirrorProbe>();
			probe->session = request->session;
			auto& records = probe->records;
			{
				std::vector<std::pair<const RE::NiAVObject*, bool>> cullHidden;
				Extensions::CollectCullHidden(cullHidden);
				for (const auto& [node, bit] : cullHidden)
					probe->frameLocalHidden.push_back(node);
				std::ranges::sort(probe->frameLocalHidden);
			}
			// An update that takes longer than its neighbours shows as uneven motion, so the rest is left to the next slice.
			constexpr auto kBudget = std::chrono::microseconds(500);
			const auto until = std::chrono::steady_clock::now() + kBudget;
			ankerl::unordered_dense::set<const void*> taken;
			for (std::size_t next = 0; next < request->geometries.size(); ++next) {
				if (next && std::chrono::steady_clock::now() >= until) {
					probe->left = request->geometries.size() - next;
					break;
				}
				const auto* geometry = request->geometries[next].get();
				if (!geometry || !SceneCapture::InWorld(geometry) || !taken.insert(geometry).second)
					continue;
				std::uint32_t owner = 0;
				const RE::NiAVObject* root = nullptr;
				for (const RE::NiAVObject* at = geometry; at && !owner; at = at->parent)
					if (const auto* reference = at->GetUserData()) {
						owner = reference->GetFormID();
						root = at;
					}
				const auto properties = records.properties.size(), alphas = records.alphas.size();
				CaptureLive(*geometry, records);
				if (owner) {
					probe->owners.emplace(geometry, owner);
					for (auto i = properties; i < records.properties.size(); ++i)
						probe->owners.emplace(records.properties[i].key, owner);
					for (auto i = alphas; i < records.alphas.size(); ++i)
						probe->owners.emplace(records.alphas[i].key, owner);
				}
				bool owned = owner != 0 && root != geometry;
				for (const auto* ancestor = geometry->parent; ancestor && taken.insert(ancestor).second; ancestor = ancestor->parent) {
					records.nodes.push_back(SceneCapture::CaptureNode(*ancestor));
					if (owned)
						probe->owners.emplace(ancestor, owner);
					owned = owned && ancestor != root;
				}
			}
			m.probePosted.Post(std::move(probe));
			WakeScenePass(SceneWake::Capture);
		}
	}

	std::string TakeMirrorParityLines()
	{
		auto& m = MirrorState();
		if (!Observe().parity || !m.probes)
			return {};
		const auto probes = std::exchange(m.probes, 0), checked = std::exchange(m.checked, 0), absent = std::exchange(m.absent, 0), missed = std::exchange(m.missed, 0);
		const auto first = std::exchange(m.firstAbsent, {});
		return fmt::format("[DCLF] mirror parity: {} probes, {} records compared; {} absent from the mirror{}{}; {} changes with no event, by the {} offenders logged so far{}\n",
			probes, checked, absent, absent ? ", first " : "", first, missed, PlayerParity::Current()->entries.size(), absent || missed ? " <- MIRROR" : " <- OK");
	}

	void InstallMirrorParity()
	{
		Arm* const arm = &PlayerParity::Monitor();
		Subscribe(OnUpdateApplied, arm);
		Subscribe(OnEventsCollecting, arm);
		Subscribe(OnEventsApplied, arm);
		Subscribe<On<ScenePoint::MirrorCheckPoint>>(OnCheckPoint, arm);
		// Always on, so a slice asked for just before the monitor went off still lets go of its geometries.
		Subscribe<On<ScenePoint::MirrorProbePoint>>(OnProbePoint);
	}
}

#endif
