// Mirror record parity. The render thread captures a slice of tracked objects live at frame start, and the next pass compares
// it with the mirror after its events. A differing field is "evented" when a value-less event named the object since its last
// capture, "late" when the next batch names it, and "missed" when nothing does, meaning a writer no hook sees.

#if !defined(CS_NO_DCLF_DIAGNOSTICS)

#include "SceneObservers.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "Utils/Zones.h"
#include "SceneState.h"

#include "Features/DrawcallLimitFix/Diagnostics/PlayerParity.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Scene/Coordinator/Internal.h"
#include "Features/DrawcallLimitFix/Diagnostics/Scene/SceneView.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <fmt/ranges.h>

namespace DCLF::Diagnostics
{
	namespace
	{
		using V = SceneView;

		/** @brief Resolves the last probe's pending differences as late or missed, then checks this probe against the mirror. */
		void Check(const SceneMirror& a_mirror, const MirrorProbe& a_probe, const SceneMirror::KeySet& a_eventKeys, const SceneMirror::FieldMap& a_eventFields)
		{
			auto& m = SceneDiagnostics().mirror;
			auto& t = m.tally;
			auto& pending = m.pending;
			auto& named = m.named;
			const auto& geometries = V::mirrorGeometries(a_mirror);
			for (auto& [pendingKey, p] : pending) {
				const void* key = reinterpret_cast<const void*>(pendingKey & ~std::uintptr_t(7));
				const auto fields = a_eventFields.find(pendingKey);
				const bool late = a_eventKeys.contains(key) || (fields != a_eventFields.end() && (fields->second & p.fields) == p.fields);
				auto& into = late ? t.late[p.type] : t.missed[p.type];
				for (std::uint32_t f = 0; f < SceneMirror::kMaxFields; ++f)
					if (p.fields & (1u << f)) {
						++into[f];
						if (!late && t.firstMissedBy[p.type][f].empty()) {
							t.firstMissedBy[p.type][f] = p.what;
							// A property or alpha has no name, so name a geometry that uses it, once per field and report.
							if (p.type == 2 || p.type == 3)
								for (const auto& [geometryKey, geometry] : geometries)
									if (p.type == 2 ? (geometry.property == key || geometry.layerProperty == key) : geometry.alpha == key) {
										const auto* node = a_mirror.Node(geometryKey);
										t.firstMissedBy[p.type][f] += fmt::format(" (geometry {} '{}')", geometryKey, node && node->name ? node->name : "");
										break;
									}
						}
					}
				if (!late)
					for (std::uint32_t b = 0; b < 32; ++b)
						t.flagBitsMissed[b] += (p.flagBits >> b) & 1u;
				// Missed writes feed the compatibility monitor's offenders, by owning reference.
				if (!late)
					PlayerParity::NoteMissed(key, p.owner, p.type, p.fields, p.what);
				if (!late && t.firstMissed.empty())
					t.firstMissed = std::move(p.what);
			}
			pending.clear();
			// Only what the mirror holds. An event names many objects outside the world.
			for (const void* key : a_eventKeys)
				if (V::mirrorHolds(a_mirror, key))
					named.insert(key);
			++t.probes;
			auto compare = [&](std::uint8_t a_type, const auto& a_live, const auto* a_mirror, auto a_fields, const char* a_name, std::uint32_t a_flagBits) {
				++t.checked;
				if (!a_mirror) {
					if (t.absent++ == 0)
						t.firstAbsent = fmt::format("{} {} '{}'", SceneMirror::kTypeNames[a_type], a_live.key, a_name ? a_name : "");
					return;
				}
				std::uint32_t differ = a_mirror->Differ(a_live);
				// The engine hides frame-local nodes between its own hide and show.
				if (a_type == 0 && std::ranges::binary_search(a_probe.frameLocalHidden, a_live.key))
					differ &= ~SceneCapture::NodeRecord::kHidden;
				if (!differ)
					return;
				std::string what = fmt::format("{} {} '{}': {}", SceneMirror::kTypeNames[a_type], a_live.key, a_name ? a_name : "", a_fields(differ));
				// Mirror and live values of the fields worth seeing.
				if constexpr (std::is_same_v<std::decay_t<decltype(a_live)>, SceneCapture::NodeRecord>) {
					if (differ & (SceneCapture::NodeRecord::kFadeNear | SceneCapture::NodeRecord::kFadeFar | SceneCapture::NodeRecord::kFadeType))
						what += fmt::format(" (near {} -> {}, far {} -> {}, type {} -> {}; captured frame {} thread {}, updated frame {}, probed frame {})", a_mirror->fadeNear,
							a_live.fadeNear, a_mirror->fadeFar, a_live.fadeFar, a_mirror->fadeType, a_live.fadeType, a_mirror->capturedFrame, a_mirror->thread,
							a_mirror->updatedFrame, a_live.capturedFrame);
					if (differ & SceneCapture::NodeRecord::kFlags)
						what += fmt::format(" (flags {:#x} -> {:#x})", a_mirror->flags, a_live.flags);
					if (differ & (SceneCapture::NodeRecord::kFadeCurrent | SceneCapture::NodeRecord::kFadeLevel | SceneCapture::NodeRecord::kFadeDoor))
						what += fmt::format(" (current fade {} -> {}, LOD level {} -> {}, screen door {} -> {}; captured frame {} thread {}, updated frame {}, probed frame {})",
							a_mirror->currentFade, a_live.currentFade, a_mirror->fadeLevel, a_live.fadeLevel, a_mirror->fadeDoor, a_live.fadeDoor, a_mirror->capturedFrame,
							a_mirror->thread, a_mirror->updatedFrame, a_live.capturedFrame);
					if (differ & SceneCapture::NodeRecord::kBody) {
						// The probe just read this key, so it is alive.
						const auto* node = static_cast<const RE::NiAVObject*>(a_live.key);
						const auto* collision = node->collisionObject.get();
						const auto* ni = collision ? const_cast<RE::NiCollisionObject*>(collision)->AsBhkNiCollisionObject() : nullptr;
						const auto* body = ni ? ni->body.get() : nullptr;
						const auto* rtti = body ? const_cast<RE::bhkWorldObject*>(body)->GetRTTI() : nullptr;
						const auto* entity = body ? reinterpret_cast<const std::byte*>(body->referencedObject.get()) : nullptr;
						what += fmt::format(" (live: collision {} body {} '{}' entity {} motion {})", static_cast<const void*>(collision), static_cast<const void*>(body),
							rtti && rtti->name ? rtti->name : "", static_cast<const void*>(entity), entity ? static_cast<int>(*reinterpret_cast<const std::uint8_t*>(entity + 0x160)) : -1);
					}
					if (differ & (SceneCapture::NodeRecord::kBody | SceneCapture::NodeRecord::kFade109))
						what += fmt::format(" (body {} -> {}, +0x109 {:#x} -> {:#x}; captured frame {} thread {}, updated frame {})", a_mirror->body, a_live.body, a_mirror->fade109,
							a_live.fade109, a_mirror->capturedFrame, a_mirror->thread, a_mirror->updatedFrame);
				}
				if constexpr (std::is_same_v<std::decay_t<decltype(a_live)>, SceneCapture::AlphaRecord>)
					what += fmt::format(" (flags {:#x} -> {:#x}, threshold {} -> {})", a_mirror->flags, a_live.flags, a_mirror->threshold, a_live.threshold);
				if constexpr (std::is_same_v<std::decay_t<decltype(a_live)>, SceneCapture::PropertyRecord>) {
					if (differ & SceneCapture::PropertyRecord::kFlags)
						what += fmt::format(" (flags {:#x} -> {:#x}, bits {:#x}; captured frame {} thread {} sequence {}, last written by {} at frame {}; now frame {} sequence {})",
							a_mirror->flags, a_live.flags, a_mirror->flags ^ a_live.flags, a_mirror->capturedFrame, a_mirror->thread, a_mirror->sequence,
							a_mirror->writer == 1 ? "a capture" : a_mirror->writer == 2 ? "an update" : "?", a_mirror->writtenFrame, SceneRenderer::SceneClock::Step(),
							SceneCapture::NextSequence());
					if (differ & (SceneCapture::PropertyRecord::kAlphaValue | SceneCapture::PropertyRecord::kProjected | SceneCapture::PropertyRecord::kLandBlend))
						what += fmt::format(" (alpha {} -> {}, projected [{}] -> [{}], land blend [{}] -> [{}]; captured frame {} thread {}, last written by {} at frame {}; now frame {})",
							a_mirror->alpha, a_live.alpha, fmt::join(a_mirror->projected, " "), fmt::join(a_live.projected, " "), fmt::join(a_mirror->landBlend, " "),
							fmt::join(a_live.landBlend, " "), a_mirror->capturedFrame, a_mirror->thread, a_mirror->writer == 1 ? "a capture" : a_mirror->writer == 2 ? "an update" : "?",
							a_mirror->writtenFrame, SceneRenderer::SceneClock::Step());
				}
				if (named.contains(a_live.key)) {
					for (std::uint32_t b = 0; b < 32; ++b)
						t.flagBitsEvented[b] += (a_flagBits >> b) & 1u;
					for (std::uint32_t f = 0; f < SceneMirror::kMaxFields; ++f)
						if (differ & (1u << f))
							++t.evented[a_type][f];
					if (t.firstEvented.empty())
						t.firstEvented = what;
					return;
				}
				auto& p = pending[reinterpret_cast<std::uintptr_t>(a_live.key) | a_type];
				p.type = a_type;
				p.fields |= differ;
				p.flagBits |= a_flagBits;
				if (const auto owner = a_probe.owners.find(a_live.key); owner != a_probe.owners.end())
					p.owner = owner->second;
				if (p.what.empty())
					p.what = what;
			};
			for (const auto& n : a_probe.records.nodes) {
				const auto* mirrored = a_mirror.Node(n.key);
				compare(0, n, mirrored, SceneMirror::Fields<SceneCapture::NodeRecord>, n.name, mirrored ? (mirrored->flags ^ n.flags) : 0u);
			}
			for (const auto& g : a_probe.records.geometries) {
				const auto* node = a_mirror.Node(g.key);
				compare(1, g, a_mirror.Geometry(g.key), SceneMirror::Fields<SceneCapture::GeometryRecord>, node ? node->name : nullptr, 0u);
			}
			for (const auto& p : a_probe.records.properties)
				compare(2, p, a_mirror.Property(p.key), SceneMirror::Fields<SceneCapture::PropertyRecord>, nullptr, 0u);
			for (const auto& a : a_probe.records.alphas)
				compare(3, a, a_mirror.Alpha(a.key), SceneMirror::Fields<SceneCapture::AlphaRecord>, nullptr, 0u);
		}

		/** @brief A tally line of counts by record type and field. */
		std::string TallyLine(const char* a_label, const std::array<std::array<std::uint64_t, SceneMirror::kMaxFields>, SceneMirror::kTypes>& a_counts)
		{
			std::string out;
			for (std::size_t type = 0; type < SceneMirror::kTypes; ++type) {
				for (std::uint32_t f = 0; f < SceneMirror::kMaxFields; ++f) {
					if (!a_counts[type][f])
						continue;
					const char* name = type == 0 ? (f < SceneCapture::NodeRecord::kFieldCount ? SceneCapture::NodeRecord::kFieldNames[f] : "?") :
					                   type == 1 ? (f < SceneCapture::GeometryRecord::kFieldCount ? SceneCapture::GeometryRecord::kFieldNames[f] : "?") :
					                   type == 2 ? (f < SceneCapture::PropertyRecord::kFieldCount ? SceneCapture::PropertyRecord::kFieldNames[f] : "?") :
					                               (f < SceneCapture::AlphaRecord::kFieldCount ? SceneCapture::AlphaRecord::kFieldNames[f] : "?");
					out += fmt::format("{}{} {} {}", out.empty() ? "" : ", ", SceneMirror::kTypeNames[type], name, a_counts[type][f]);
				}
			}
			return fmt::format("{} {}", a_label, out.empty() ? "0" : out);
		}

		void OnCaptureApplied(const MirrorCaptureApplied& a_event)
		{
			// A capture clears the names of the objects it took.
			auto& named = SceneDiagnostics().mirror.named;
			for (const auto& n : a_event.records.nodes)
				named.erase(n.key);
			for (const auto& g : a_event.records.geometries)
				named.erase(g.key);
			for (const auto& p : a_event.records.properties)
				named.erase(p.key);
			for (const auto& a : a_event.records.alphas)
				named.erase(a.key);
		}

		void OnDetached(const MirrorDetached& a_event)
		{
			auto& named = SceneDiagnostics().mirror.named;
			for (const auto* geometry : a_event.geometries)
				named.erase(geometry);
			for (const void* node : a_event.nodes)
				named.erase(node);
		}

		void OnCleared(const MirrorCleared&)
		{
			auto& m = SceneDiagnostics().mirror;
			m.pending.clear();
			m.named.clear();
		}

		void OnUpdateApplied(const MirrorUpdateApplied& a_event)
		{
			if (a_event.key)
				SceneDiagnostics().mirror.eventFields[SceneMirror::Key(a_event.key, a_event.type)] |= a_event.fields;
		}

		void OnEventsCollecting(const EventsCollecting&)
		{
			// Taken before the drains, so every event older than its capture is in this batch or an earlier one.
			auto& m = SceneDiagnostics().mirror;
			m.batchProbe = m.probePosted.Take();
		}

		void OnEventsApplied(const MirrorEventsApplied& a_event)
		{
			// A field differing on an object named by a value-less event has a hook that carries no value.
			// Fade, property, node and hidden events carry values, so they are updates.
			auto& m = SceneDiagnostics().mirror;
			const auto engineChannels = Extensions::RegisteredEngineChannels();
			for (std::size_t k = 0; k < a_event.channelKeys.size(); ++k)
				if (engineChannels[k].namesKeys)
					for (const void* key : a_event.channelKeys[k])
						m.eventKeys.insert(key);
			if (m.batchProbe)
				m.probe = std::move(m.batchProbe);
		}

		void PostProbeRequest(const Scene::Coordinator& a_store)
		{
			// The next slice of tracked objects, asked of the render thread once a frame, one at a time. The request holds each geometry,
			// since its entry may let go before the capture. The render thread drops the references.
			auto& m = SceneDiagnostics().mirror;
			const auto& tracked = V::tracked(a_store);
			const std::uint32_t sceneFrame = V::sceneFrame(a_store);
			if (tracked.empty() || m.probeFrame == sceneFrame || m.probeAsked.load(std::memory_order_acquire))
				return;
			m.probeFrame = sceneFrame;
			constexpr std::size_t kSlice = 256;
			auto request = std::make_shared<MirrorProbeRequest>();
			request->geometries.reserve(std::min(kSlice, tracked.size()));
			auto it = tracked.begin() + static_cast<std::ptrdiff_t>(std::min(m.probeCursor, tracked.size()));
			for (std::size_t n = 0; n < std::min(kSlice, tracked.size()); ++n, ++it) {
				if (it == tracked.end())
					it = tracked.begin();
				if (it->second.geometry)
					request->geometries.push_back(it->second.geometry);
			}
			m.probeCursor = static_cast<std::size_t>(it - tracked.begin());
			m.probeAsked.store(true, std::memory_order_release);
			m.probeRequests.Push(std::move(request));
		}

		void OnCheckPoint(const On<ScenePoint::MirrorCheckPoint>&)
		{
			// All events drained. Check the applied batch's probe and ask for the next.
			auto& m = SceneDiagnostics().mirror;
			// The monitor just turned on, so whatever its observers kept while off is stale.
			if (PlayerParity::TakeReset()) {
				m.pending.clear();
				m.named.clear();
				m.probe.reset();
				m.batchProbe.reset();
				(void)m.probePosted.Take();
				m.probeAsked.store(false, std::memory_order_release);
				m.eventKeys.clear();
				m.eventFields.clear();
				return;
			}
			if (m.probe) {
				DCLF_ZONE("CS.DCLF.Scene.MirrorParity");
				Check(V::mirror(Scene::Coordinator::Get()), *m.probe, m.eventKeys, m.eventFields);
				// The next slice starts with what this one left out.
				const auto count = V::tracked(Scene::Coordinator::Get()).size();
				if (const auto left = m.probe->left; left && count)
					m.probeCursor = (m.probeCursor % count + count - left % count) % count;
				m.probe.reset();
				PlayerParity::NoteCheck();
			}
			m.eventKeys.clear();
			m.eventFields.clear();
			PostProbeRequest(Scene::Coordinator::Get());
		}

		void OnProbePoint(const On<ScenePoint::MirrorProbePoint>&)
		{
			// Render thread, frame start.
			auto& m = SceneDiagnostics().mirror;
			// Take the newest slice and drop older ones with their references.
			std::shared_ptr<MirrorProbeRequest> request;
			m.probeRequests.Drain([&request](std::shared_ptr<MirrorProbeRequest>&& a_request) { request = std::move(a_request); });
			if (!request)
				return;
			DCLF_ZONE("CS.DCLF.Ingest.ProbeMirror");
			// Capture live after the update, before the culls. Each geometry's records and its ancestors' up to the world root, once each.
			// Each record also gets its owning reference, the nearest with user data, for the monitor's offenders.
			auto probe = std::make_unique<MirrorProbe>();
			auto& records = probe->records;
			{
				std::vector<std::pair<const RE::NiAVObject*, bool>> cullHidden;
				Extensions::CollectCullHidden(cullHidden);
				for (const auto& [node, bit] : cullHidden)
					probe->frameLocalHidden.push_back(node);
				std::ranges::sort(probe->frameLocalHidden);
			}
			// This runs inside the game update, so a slice past its budget stops and leaves the rest to the next one: an update that takes
			// longer than its neighbours shows as uneven motion.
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
				SceneCapture::CaptureLeaf(*geometry, records, nullptr, nullptr, false);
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
			// The next pass takes it before its drains.
			m.probePosted.Post(std::move(probe));
			m.probeAsked.store(false, std::memory_order_release);
			WakeScenePass(SceneWake::Capture);
		}
	}

	std::string TakeMirrorParityLines()
	{
		auto& t = SceneDiagnostics().mirror.tally;
		std::string text;
		if (t.probes) {
			std::uint64_t missed = 0;
			for (const auto& type : t.missed)
				for (const auto count : type)
					missed += count;
			text += fmt::format("[DCLF] mirror parity: {} probes, {} records compared, {} absent from the mirror; {}; {}; {}{}{}{}{}\n", t.probes, t.checked, t.absent,
				TallyLine("evented (an event without values):", t.evented), TallyLine("late:", t.late), TallyLine("missed (no event):", t.missed),
				t.absent || missed ? " <- MIRROR" : " <- OK", t.firstAbsent.empty() ? "" : "; first absent: " + t.firstAbsent,
				t.firstMissed.empty() ? "" : "; first missed: " + t.firstMissed, t.firstEvented.empty() ? "" : "; first evented: " + t.firstEvented);
			std::string bits;
			for (std::uint32_t b = 0; b < 32; ++b)
				if (t.flagBitsMissed[b] || t.flagBitsEvented[b])
					bits += fmt::format("{}bit {} {}/{}", bits.empty() ? "" : ", ", b, t.flagBitsMissed[b], t.flagBitsEvented[b]);
			if (!bits.empty())
				text += fmt::format("[DCLF] mirror parity, node flag bits that differed (missed/evented): {}\n", bits);
			for (std::size_t type = 0; type < SceneMirror::kTypes; ++type)
				for (std::uint32_t f = 0; f < SceneMirror::kMaxFields; ++f)
					if (!t.firstMissedBy[type][f].empty())
						text += fmt::format("[DCLF] mirror parity, first missed {} field {}: {}\n", SceneMirror::kTypeNames[type], f, t.firstMissedBy[type][f]);
			t = {};
		}
		return text;
	}

	void InstallMirrorParity(bool a_switchable)
	{
		// Switchable observers belong to the compatibility monitor and run only while the player has it on.
		const auto subscribe = [a_switchable]<class Event>(void (*a_observer)(const Event&)) {
			if (a_switchable)
				SubscribeSwitchable<Event>(a_observer);
			else
				Subscribe<Event>(a_observer);
		};
		subscribe(OnCaptureApplied);
		subscribe(OnDetached);
		subscribe(OnCleared);
		subscribe(OnUpdateApplied);
		subscribe(OnEventsCollecting);
		subscribe(OnEventsApplied);
		subscribe(OnCheckPoint);
		subscribe(OnProbePoint);
	}
}

#endif
