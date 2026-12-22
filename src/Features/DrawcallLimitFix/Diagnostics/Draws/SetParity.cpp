// Set parity. The frame's set against what the GPU drew. Each colour epoch's visibility words are copied with the CPU's side
// and read three frames later. It reports members drawn by nobody, double draws, segment disagreements, claim mismatches and gaps.

#include "DrawsState.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "Features/DrawcallLimitFix/Features/Portals/DrawnView.h"
#include "Features/DrawcallLimitFix/Features/Portals/Portals.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "Observers.h"
#include "Snapshot/EngineReads.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics
{
	namespace
	{
		// What happened to one object in a read-back frame, for the actor census.
		enum CensusFate : std::uint8_t
		{
			kFateDrawn,          // in the set, the colour segment drew it
			kFateNobody,         // in the set, GPU culling kept it, nothing drew it
			kFateFrustum,        // in the set, culled by the frustum
			kFateFade,           // in the set, culled by the fade test
			kFateOccluded,       // in the set, culled past the frustum and fade (HZB, portals)
			kFateOutsideDrawn,   // not in the set, drawn by DCLF anyway
			kFateClaimedOutside, // not in the set, claimed: drawn by nobody
			kFateOutside,        // not in the set, not claimed
			kFateUnread,         // no word of this frame (the forward family on the CPU)
			kFateCount
		};
		constexpr const char* kFateNames[kFateCount] = { "drawn", "nobody", "frustum", "fade", "occluded", "outside-drawn", "claimed-outside", "outside",
			"unread" };

		void CollectGeometry(RE::NiAVObject* a_node, std::vector<RE::BSGeometry*>& a_out, std::uint32_t a_depth = 0)
		{
			if (!a_node || a_depth > 64)
				return;
			if (auto* geometry = a_node->AsGeometry()) {
				a_out.push_back(geometry);
				return;
			}
			if (auto* node = a_node->AsNode())
				for (auto& child : node->GetChildren())
					CollectGeometry(child.get(), a_out, a_depth + 1);
		}

		// Bones whose world transform could collapse or scatter a skinned mesh.
		std::uint32_t BadBones(const RE::BSGeometry* a_geometry, std::uint32_t& a_total)
		{
			const auto* skin = a_geometry->GetGeometryRuntimeData().skinInstance.get();
			if (!skin || !skin->skinData || !skin->boneWorldTransforms)
				return 0;
			const std::uint32_t count = skin->skinData->GetBoneCount();
			a_total += count;
			std::uint32_t bad = 0;
			for (std::uint32_t b = 0; b < count; ++b) {
				const auto* t = skin->boneWorldTransforms[b];
				if (!t) {
					++bad;
					continue;
				}
				const auto& p = t->translate;
				const bool finite = std::isfinite(t->scale) && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
				if (!finite || t->scale <= 1e-4f || t->scale > 1e3f || std::abs(p.x) > 1e7f || std::abs(p.y) > 1e7f || std::abs(p.z) > 1e7f)
					++bad;
			}
			return bad;
		}

		/** @brief The root bound the fade stage tested a_root with in a_frame, against the live root node. */
		std::string RootBoundText(const Direct::CullFrame& a_frame, std::uint32_t a_root, std::uint32_t a_generation, const RE::NiAVObject* a_node)
		{
			if (a_root >= a_frame.rootBounds.size())
				return "no sampled bound";
			const auto& b = a_frame.rootBounds[a_root];
			std::string live;
			if (a_node) {
				const auto& bound = a_node->worldBound;
				const float dx = b.centre[0] - bound.center.x, dy = b.centre[1] - bound.center.y, dz = b.centre[2] - bound.center.z;
				live = fmt::format(", live node bound ({:.0f} {:.0f} {:.0f} r {:.0f}), centre off {:.0f}, radius off {:.0f}", bound.center.x, bound.center.y, bound.center.z,
					bound.radius, std::sqrt(dx * dx + dy * dy + dz * dz), b.radius - bound.radius);
			}
			return fmt::format("root bound ({:.0f} {:.0f} {:.0f} r {:.0f}), generation {}{}", b.centre[0], b.centre[1], b.centre[2], b.radius,
				b.generation == a_generation ? "current" : fmt::format("{} (stale, the row's is {})", b.generation, a_generation), live);
		}

		/** @brief The fade root test's inputs for an actor, from the newest CPU cull frame, against the live root node. */
		std::string SampledRootRows(const std::vector<RE::BSGeometry*>& a_shapes)
		{
			const auto frame = Direct::LatestCullFrame();
			if (!frame || !frame->tables)
				return "; no CPU cull frame";
			const auto& tables = *frame->tables;
			const auto roots = Extensions::RootListOf(tables);
			for (auto* shape : a_shapes) {
				const auto it = std::find(tables.objectGeometry.begin(), tables.objectGeometry.end(), shape);
				if (it == tables.objectGeometry.end())
					continue;
				const auto slot = static_cast<std::uint32_t>(it - tables.objectGeometry.begin());
				const std::uint32_t root = roots.RootOf(slot);
				if (root == kNoFadeRoot || root >= roots.Size())
					return fmt::format("; '{}' (slot {}): no fade root", shape->name.c_str() ? shape->name.c_str() : "", slot);
				const auto& row = roots.rows[root];
				const auto* node = static_cast<const RE::NiAVObject*>(roots.NodeOf(root));
				return fmt::format("; fade root {} '{}' (bits {:#x}{}{}), cull frame {}: {}", root, node && node->name.c_str() ? node->name.c_str() : "", row.bits,
					(row.bits & kFadeRootPreprocessed) ? ", preprocessed" : "", (row.bits & kFadeRootPreprocessHidden) ? ", not visible" : "", frame->sceneFrame,
					RootBoundText(*frame, root, row.generation, node));
			}
			return "; no shape in the CPU cull frame";
		}

		/**
		 * @brief The actor census: for the player and each actor near it, what happened to each of its shapes in this read-back frame.
		 * Logs every 300 scene steps, and at once when an actor that had shapes drawn has none drawn while it still has tracked shapes.
		 */
		void CensusActors(std::uint32_t a_frame, const std::vector<const RE::BSGeometry*>& a_geometry, const std::vector<std::uint8_t>& a_fates,
			const std::function<std::string(std::size_t)>& a_colourState)
		{
			struct ActorHistory
			{
				std::uint32_t drawn = 0;
				std::uint32_t frame = 0;
			};
			static std::unordered_map<RE::FormID, ActorHistory> history;
			static std::uint32_t transitionsLogged = 0, transitionWindow = 0;
			auto* player = CS_ENGINE_READ(Player, RecordTime, RE::PlayerCharacter::GetSingleton());
			auto* lists = CS_ENGINE_READ(Data, RecordTime, RE::ProcessLists::GetSingleton());
			if (!player || !lists)
				return;
			const bool periodic = a_frame % 300 == 0;
			if (a_frame / 300 != transitionWindow) {
				transitionWindow = a_frame / 300;
				transitionsLogged = 0;
			}
			std::unordered_map<const RE::BSGeometry*, std::uint32_t> index;
			index.reserve(a_geometry.size());
			for (std::size_t o = 0; o < a_geometry.size(); ++o)
				if (a_geometry[o])
					index.emplace(a_geometry[o], static_cast<std::uint32_t>(o));
			const auto playerPos = player->GetPosition();
			// The player first: its third-person 3D is drawn like any actor's.
			std::vector<RE::Actor*> actors{ player };
			for (auto& handle : lists->highActorHandles)
				if (auto actor = handle.get(); actor && actor.get() != player)
					actors.push_back(actor.get());
			std::vector<RE::BSGeometry*> shapes;
			for (auto* actor : actors) {
				const float distance = actor->GetPosition().GetDistance(playerPos);
				if (distance > 6000.0f)
					continue;
				auto* root = actor->Get3D(false);
				shapes.clear();
				CollectGeometry(root, shapes);
				std::array<std::uint32_t, kFateCount> fates{};
				std::uint32_t untracked = 0, hidden = 0, boneTotal = 0, badBones = 0;
				std::string undrawn;
				std::uint32_t undrawnListed = 0;
				for (auto* shape : shapes) {
					badBones += BadBones(shape, boneTotal);
					if (shape->GetAppCulled())
						++hidden;
					const auto it = index.find(shape);
					if (it == index.end()) {
						++untracked;
						if (undrawnListed++ < 8)
							undrawn += fmt::format("{}'{}' untracked{}", undrawn.empty() ? "" : ", ", shape->name.c_str() ? shape->name.c_str() : "",
								shape->GetAppCulled() ? " (app-culled)" : "");
						continue;
					}
					const std::uint8_t fate = it->second < a_fates.size() ? a_fates[it->second] : kFateUnread;
					++fates[fate];
					if (fate != kFateDrawn && fate != kFateOutsideDrawn && undrawnListed++ < 8)
						undrawn += fmt::format("{}'{}' {} (object {}, colour build {}{})", undrawn.empty() ? "" : ", ", shape->name.c_str() ? shape->name.c_str() : "",
							kFateNames[fate], it->second, a_colourState(it->second), shape->GetGeometryRuntimeData().skinInstance ? ", skinned" : "");
				}
				const std::uint32_t drawn = fates[kFateDrawn] + fates[kFateOutsideDrawn];
				const std::uint32_t tracked = static_cast<std::uint32_t>(shapes.size()) - untracked;
				auto& seen = history[actor->GetFormID()];
				const bool vanished = seen.frame && seen.drawn > 0 && drawn == 0 && !shapes.empty();
				seen.drawn = drawn;
				seen.frame = a_frame;
				if (!periodic && !(vanished && transitionsLogged++ < 20))
					continue;
				const auto* fadeNode = root ? root->AsFadeNode() : nullptr;
				std::string counts;
				for (std::uint32_t f = 0; f < kFateCount; ++f)
					if (fates[f])
						counts += fmt::format("{}{} {}", counts.empty() ? "" : ", ", kFateNames[f], fates[f]);
				logger::info("[DCLF] actor census, frame {}{}: '{}' {:08X} dist {:.0f}{}{}, 3D '{}'{} fade {:.2f}: shapes {} (tracked {}, untracked {}, app-culled {}): {}; "
							 "bad bones {}/{}{}{}",
					a_frame, vanished ? " VANISHED" : "", actor->GetName() ? actor->GetName() : "", actor->GetFormID(), distance, actor->IsDead() ? ", dead" : "",
					actor->IsDisabled() ? ", disabled" : "", root && root->name.c_str() ? root->name.c_str() : "(none)", root && root->GetAppCulled() ? " (app-culled)" : "",
					fadeNode ? fadeNode->GetRuntimeData().currentFade : -1.0f, shapes.size(), tracked, untracked, hidden, counts.empty() ? "none" : counts, badBones,
					boneTotal, undrawn.empty() ? "" : "; not drawn: ", undrawn);
				logger::info("[DCLF] actor census, frame {}:   '{}' {:08X}{}", a_frame, actor->GetName() ? actor->GetName() : "", actor->GetFormID(), SampledRootRows(shapes));
			}
			// Forget actors gone for a while.
			if (periodic)
				std::erase_if(history, [&](const auto& a_entry) { return a_frame - a_entry.second.frame > 600; });
		}
	}

	void CheckSetParity(const MainEpochDone& a_epoch)
	{
		if (a_epoch.depthOnly || !a_epoch.depth)
			return;
		const auto& a_resources = a_epoch.resources;
		const MainPayload& a_depth = *a_epoch.depth;
		const MainPayload& a_colour = a_epoch.payload;
		auto& diagnostics = DrawsState::Get();
		auto& setParityFrames = diagnostics.setParityFrames;
		auto& setParityStaging = diagnostics.setParityStaging;
		auto& gapHistory = diagnostics.gapHistory;
		using SetParityFrame = DrawsState::SetParityFrame;
		// A gap's first frame, by what rejected it.
		static constexpr const char* kGapClasses[] = { "?", "the frustum", "an owned fade root", "the resident fade test",
			"past the frustum and fade (HZB or tree height)", "no frustum stamp", "no verdict this frame" };
		auto* context = globals::d3d::context;
		auto& counts = diagnostics.setParity;
		auto stateName = [](std::uint8_t a_state) -> std::string {
			if (a_state == kObjectStateDrawable)
				return "drawable";
			if (a_state == kObjectStateDecal)
				return "decal";
			if (a_state == kObjectStateAbsent)
				return "absent";
			return a_state < kSkipNames.size() ? std::string("skipped: ") + kSkipNames[a_state] : fmt::format("state {}", a_state);
		};

		// The oldest snapshot, once its copy has had time to land.
		for (auto& waiting : setParityFrames)
			if (waiting.framesLeft)
				--waiting.framesLeft;
		while (!setParityFrames.empty() && setParityFrames.front().framesLeft == 0) {
			auto snapshot = std::move(setParityFrames.front());
			setParityFrames.pop_front();
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context->Map(snapshot.staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
				++counts.skipped;
				continue;
			}
			const auto* words = static_cast<const std::uint32_t*>(mapped.pData);
			const std::uint32_t stamp = snapshot.frame & 0x0FFFFFFFu;
			D3D11_MAPPED_SUBRESOURCE frustumMapped{};
			const std::uint32_t* frustum = nullptr;
			std::size_t frustumWords = 0;
			if (snapshot.frustumStaging && SUCCEEDED(context->Map(snapshot.frustumStaging.get(), 0, D3D11_MAP_READ, 0, &frustumMapped))) {
				D3D11_BUFFER_DESC frustumDesc{};
				snapshot.frustumStaging->GetDesc(&frustumDesc);
				frustum = static_cast<const std::uint32_t*>(frustumMapped.pData);
				frustumWords = frustumDesc.ByteWidth / sizeof(std::uint32_t);
				// No stamp of this frame at all means phase 1 wrote no feedback yet.
				if (std::none_of(frustum, frustum + std::min(frustumWords, snapshot.flags.size()), [&](std::uint32_t a_word) { return (a_word & 0x0FFFFFFFu) == stamp; })) {
					context->Unmap(snapshot.frustumStaging.get(), 0);
					frustum = nullptr;
				}
			}
			bool damaged = false;
			const Api::RootListView roots = snapshot.tables ? Extensions::RootListOf(*snapshot.tables) : Api::RootListView{};
			std::vector<std::uint8_t> fates(snapshot.flags.size(), kFateUnread);
			for (std::size_t o = 0; o < snapshot.flags.size(); ++o) {
				const std::uint32_t word = words[o];
				const bool current = (word >> 4) == stamp;
				const std::uint32_t verdict = current ? (word & 3) : ~0u;
				const bool depthDrawn = current && (word & 4);
				const bool colourDrawn = current && (word & 8);
				const std::uint8_t flags = snapshot.flags[o];
				const bool member = flags & 1;
				const bool alpha = flags & 4;
				{
					// The census's view of this object.
					const std::uint32_t frustumWord = frustum && o < frustumWords ? frustum[o] : 0u;
					const bool passed = (frustumWord & 0x0FFFFFFFu) == stamp;
					const bool claimedMain = o < snapshot.claims.size() && (snapshot.claims[o] & kSetMain);
					if (!current)
						fates[o] = member ? kFateUnread : claimedMain ? kFateClaimedOutside : kFateOutside;
					else if (member)
						fates[o] = colourDrawn            ? kFateDrawn :
						           verdict == 0 || verdict == 2 ? (!frustum ? kFateOccluded : !passed ? kFateFrustum : (frustumWord & 0x80000000u) ? kFateFade : kFateOccluded) :
						                                   kFateNobody;
					else
						fates[o] = depthDrawn || colourDrawn ? kFateOutsideDrawn : claimedMain ? kFateClaimedOutside : kFateOutside;
				}
				counts.judged += current && verdict != 3;
				counts.depthDrawnTotal += depthDrawn;
				counts.colourDrawnTotal += colourDrawn;
				const char* kind = nullptr;
				// A forward object is colour-only like a decal, with no depth input and no frustum stamp.
				const bool forward = snapshot.tables && o < snapshot.tables->objects.size() && (snapshot.tables->objects[o].flags & kObjectForward);
				const bool decal = (o < snapshot.colourState.size() && snapshot.colourState[o] == kObjectStateDecal) || forward;
				// With the forward family on the CPU the GPU builds none of them, so its words say nothing.
				const bool forwardOnCpu = forward && !Draws::AttachedGraphConditions().cpuPipeline;
				counts.recordDisagrees += (flags & 8) ? 1 : 0;
				if (!member && (depthDrawn || colourDrawn)) {
					++counts.outsideDrawn;
					if (counts.samples++ < 40) {
						const auto* geometry = o < snapshot.geometry.size() ? snapshot.geometry[o] : nullptr;
						logger::info("[DCLF] set parity, frame {}: drawn outside the set - object {} '{}' ({}{})", snapshot.frame, o,
							geometry && geometry->name.c_str() ? geometry->name.c_str() : "?", depthDrawn ? "depth" : "", colourDrawn ? " colour" : "");
					}
				}
				// Only the colour segment's decal pass draws a decal, so a decal is only checked for being in the set and undrawn.
				if (!decal && depthDrawn && !colourDrawn) {
					kind = "depth without colour";
					++counts.depthOnly;
					counts.alphaDepthOnly += alpha;
				} else if (!decal && colourDrawn && !depthDrawn) {
					kind = verdict == 3 ? "colour without depth (no verdict this frame)" : "colour without depth";
					++counts.colourOnly;
					counts.colourUnpublished += verdict == 3;
					counts.alphaColourOnly += alpha;
				} else if (member && !colourDrawn && !forwardOnCpu) {
					// The frustum stamp is set for objects phase 1 found inside, with the fade drop in the top bit. Without the stamp the frustum
					// rejected it. With it and no drop, the HZB did.
					const std::uint32_t frustumWord = frustum && o < frustumWords ? frustum[o] : 0u;
					const bool passedFrustum = (frustumWord & 0x0FFFFFFFu) == stamp;
					const bool fadeHidden = passedFrustum && (frustumWord & 0x80000000u);
					if (verdict == 2 && frustum && !decal && (fadeHidden || !passedFrustum) && o < snapshot.inView.size() && snapshot.inView[o]) {
						// Rejected with its live bound in view. By the frustum means culling read a stale bound. By fade it is counted, and flagged
						// only where the engine's node has it fully faded in.
						++(fadeHidden ? counts.fadeHiddenInView : counts.rejectedInView);
						const auto* geometry = o < snapshot.geometry.size() ? snapshot.geometry[o] : nullptr;
						const bool alive = geometry != nullptr;  // held by snapshot.tables
						if (fadeHidden && alive) {
							// Where the engine still runs the root's OnVisible, a fully faded-in node draws the members. Dropping them then is a missed
							// input or a port difference.
							const std::uint32_t root = roots.RootOf(static_cast<std::uint32_t>(o));
							const auto* rootNode = static_cast<const RE::NiAVObject*>(roots.NodeOf(root));
							const auto* fadeNode = rootNode ? const_cast<RE::NiAVObject*>(rootNode)->AsFadeNode() : nullptr;
							if (fadeNode && root < roots.Size() && !(roots.rows[root].bits & kFadeRootWritten) &&
								fadeNode->GetRuntimeData().currentFade == 1.0f && Engine::At<float>(rootNode, 0x100) == 1.0f) {
								counts.fadeContradictedLast = snapshot.frame;
								if (counts.fadeContradicted++ == 0)
									counts.fadeContradictedFirst = fmt::format("frame {}: object {} '{}' under root {} '{}' (bits {:#x}, the row's fadeAmount {})", snapshot.frame, o,
										geometry->name.c_str() ? geometry->name.c_str() : "", root, rootNode->name.c_str() ? rootNode->name.c_str() : "", roots.rows[root].bits,
										roots.rows[root].fadeAmount);
							}
						}
						const bool skinned = alive && geometry->GetGeometryRuntimeData().skinInstance;
						counts.skinnedInView += skinned;
						// Judge a frustum rejection again on the CPU, running the root's program on the frame's words as PreparePortalQueries does.
						// The program also culls behind occluders and outside portals. In view there means the GPU's cull was wrong.
						int cpuVerdict = -2;
						std::uint32_t cpuProgram = ~0u;
						std::string cpuWhy;
						if (!fadeHidden) {
							const std::uint32_t root = roots.RootOf(static_cast<std::uint32_t>(o));
							const auto* rootNode = static_cast<const RE::NiAVObject*>(roots.NodeOf(root));
							const auto* input = Extensions::MainCullInput();
							if (alive && rootNode && input && input->contribution.test && !snapshot.programWords.empty()) {
								cpuProgram = input->contribution.noProgram;
								if (input->contribution.judge && root < roots.Size()) {
									std::vector<std::uint32_t> one{ root }, asked{ 0u }, answer{ cpuProgram };
									Api::RootProgramsJudge judge;
									judge.nodes = roots.nodes;
									judge.roots = one;
									judge.asked = asked;
									judge.programs = answer;
									input->contribution.judge(judge);
									cpuProgram = answer[0];
								}
								const auto& b = snapshot.bound[o];
								const float centre[3]{ b[0], b[1], b[2] };
								cpuVerdict = input->contribution.test(snapshot.programWords, cpuProgram, centre, b[3], rootNode->GetFlags().underlying(), cpuWhy);
							}
							if (cpuVerdict == 0)
								++counts.programCulled;
							else if (cpuVerdict == -2)
								++counts.programUnjudged;
							else if (cpuWhy == "preprocessed")
								++counts.programPreprocessed;
							else
								++counts.programInView;  // in view by the program, or by the frustum when there is no program
						}
						if (alive && (fadeHidden ? counts.fadeSamples++ < 24 : counts.inViewSamples++ < 24)) {
							const RE::TESObjectREFR* owner = nullptr;
							for (const RE::NiAVObject* node = geometry; node && !owner; node = node->parent)
								owner = node->GetUserData();
							const auto* base = owner ? owner->GetBaseObject() : nullptr;
							const std::uint32_t root = roots.RootOf(static_cast<std::uint32_t>(o));
							const auto* rootNode = static_cast<const RE::NiAVObject*>(roots.NodeOf(root));
							const auto* fadeNode = rootNode ? const_cast<RE::NiAVObject*>(rootNode)->AsFadeNode() : nullptr;
							const auto& b = snapshot.bound[o];
							const auto& live = geometry->worldBound;
							logger::info(
								"[DCLF] set parity, frame {}: rejected in view ({}) - object {} '{}'{} of {} '{}': bound at the snapshot ({:.0f} {:.0f} {:.0f}) r {:.0f}, "
								"now ({:.0f} {:.0f} {:.0f}) r {:.0f}; fade root {} '{}' (bits {:#x}, currentFade {:.3f}); colour build {}",
								snapshot.frame, fadeHidden ? "the fade test" : "the frustum", o, geometry->name.c_str() ? geometry->name.c_str() : "", skinned ? " (skinned)" : "",
								base ? RE::FormTypeToString(base->GetFormType()) : "no ref", base && base->GetName() ? base->GetName() : "", b[0], b[1], b[2], b[3], live.center.x,
								live.center.y, live.center.z, live.radius, root == kNoFadeRoot ? -1 : static_cast<std::int64_t>(root),
								rootNode && rootNode->name.c_str() ? rootNode->name.c_str() : "", root < roots.Size() ? roots.rows[root].bits : 0u,
								fadeNode ? fadeNode->GetRuntimeData().currentFade : -1.0f,
								stateName(o < snapshot.colourState.size() ? snapshot.colourState[o] : kObjectStateAbsent));
							if (!fadeHidden && cpuVerdict != -2) {
								const auto* input = Extensions::MainCullInput();
								logger::info("[DCLF] set parity, frame {}:   the CPU's program verdict: {} (program {}{}){}", snapshot.frame,
									cpuVerdict == 1 ? "in view" : cpuVerdict == 0 ? "culled" : "no program", cpuProgram == ~0u ? -1 : static_cast<std::int64_t>(cpuProgram),
									input && cpuProgram == input->contribution.noProgram ? ", none" : "", cpuWhy.empty() ? "" : "; " + cpuWhy);
							}
							// The fade stage tests the root against its node's sampled bound.
							if (fadeHidden && root < roots.Size()) {
								const auto frame = Direct::LatestCullFrame();
								logger::info("[DCLF] set parity, frame {}:   its root's test input: {}; listed near {:.0f} far {:.0f}", snapshot.frame,
									frame ? RootBoundText(*frame, root, roots.rows[root].generation, rootNode) : std::string("no CPU cull frame"), roots.rows[root].nearDistance,
									roots.rows[root].farDistance);
							}
						}
					}
					if (verdict == 0 || verdict == 2) {
						++counts.memberCulled;  // GPU culling rejected it, as intended
					} else {
						kind = "in the set, drawn by nobody";
						++counts.memberUndrawn;
						counts.alphaMemberUndrawn += alpha;
					}
				}
				// A claim outside the set means nobody draws the object, since the water's and the menus' passes skip what is claimed.
				if (o < snapshot.claims.size() && ((snapshot.claims[o] & kSetMain) != 0) != member) {
					const bool claimed = (snapshot.claims[o] & kSetMain) != 0;
					++(claimed ? counts.claimedOutside : counts.unclaimedMembers);
					const auto* geometry = o < snapshot.geometry.size() ? snapshot.geometry[o] : nullptr;
					if (geometry && counts.claimSamples++ < 12)
					{
						const auto& tables = *snapshot.tables;
						const std::uint32_t partner = tables.IsLayer(static_cast<std::uint32_t>(o)) ? tables.layerBase[o] : o < tables.layerOf.size() ? tables.layerOf[o] : kNoObjectSlot;
						logger::info("[DCLF] set parity, frame {}: {} - object {} '{}' (claims {:#x}{}){}", snapshot.frame,
							claimed ? "claimed, not in the set: drawn by nobody" : "in the set, not claimed", o,
							geometry->name.c_str() ? geometry->name.c_str() : "", snapshot.claims[o],
							partner == kNoObjectSlot ? std::string() :
													 fmt::format(", {} {} {}", tables.IsLayer(static_cast<std::uint32_t>(o)) ? "layer of" : "base of", partner,
														 partner < snapshot.flags.size() && (snapshot.flags[partner] & 1) ? "in the set" : "not in the set"),
							depthDrawn || colourDrawn ? ", drawn by DCLF" : "");
					}
				}
				// Gap detector by geometry, since object indices are rebuilt every frame. A gap is 1 to 8 frames in the set and GPU-culled.
				if (const auto* geometry = o < snapshot.geometry.size() ? snapshot.geometry[o] : nullptr) {
					const bool kept = flags & 2;
					const std::uint8_t state = !kept ? 0 : (member && !colourDrawn) ? 2 : 1;
					auto& history = gapHistory[geometry];
					const bool contiguous = history.frame + 1 == snapshot.frame;
					if (!contiguous || !(history.last & 3))
						history.first = kept ? snapshot.frame : 0;
					if (state == 1 && contiguous && history.last == 2 && history.run && history.run <= 8 && history.runDrawnBy) {
						++counts.gaps;
						++counts.gapsByLength[history.run == 1 ? 0 : history.run == 2 ? 1 : 2];
						++counts.gapsByClass[std::min<std::uint8_t>(history.runClass, 6)];
						counts.gapsRetest += history.runVerdict == 0;
						counts.gapsRejected += history.runVerdict == 2;
						counts.gapsInView += history.runInView;
						const std::uint32_t age = snapshot.frame - history.run - history.first;
						counts.gapsNew += age <= 60;
						counts.gapsBeforeOutside += history.runDrawnBy == 1;
						counts.gapsAfterOutside += !member;
						const RE::TESObjectREFR* owner = nullptr;
						for (const RE::NiAVObject* node = geometry; node && !owner; node = node->parent)
							owner = node->GetUserData();
						const auto* base = owner ? owner->GetBaseObject() : nullptr;
						const bool tree = base && base->GetFormType() == RE::FormType::Tree;
						counts.gapsTree += tree;
						if (counts.gapSamples++ < 12)
							logger::info("[DCLF] set parity, frame {}: {}-frame gap - '{}' ({}{}), culled from frame {} by {} (verdict {}{}), {} frames after it was first resident; "
										 "before it {}, after it {}",
								snapshot.frame, history.run, geometry->name.c_str() ? geometry->name.c_str() : "?", base ? RE::FormTypeToString(base->GetFormType()) : "no ref",
								geometry->GetGeometryRuntimeData().skinInstance ? ", skinned" : "", snapshot.frame - history.run,
								kGapClasses[std::min<std::uint8_t>(history.runClass, 6)], history.runVerdict, history.runInView ? ", live bound in view" : "", age,
								history.runDrawnBy == 1 ? "outside the set" : "drawn by DCLF", member ? "drawn by DCLF" : "outside the set");
					}
					if (state == 2) {
						if (contiguous && history.last == 2) {
							history.run = static_cast<std::uint8_t>(std::min(history.run + 1, 255));
						} else {
							// What rejected the run's first frame.
							const std::uint32_t frustumWord = frustum && o < frustumWords ? frustum[o] : 0u;
							const bool passedFrustum = (frustumWord & 0x0FFFFFFFu) == stamp;
							std::uint8_t cls = !current ? 6 : !frustum ? 5 : !passedFrustum ? 1 : 4;
							if (passedFrustum && (frustumWord & 0x80000000u)) {
								const std::uint32_t root = roots.RootOf(static_cast<std::uint32_t>(o));
								cls = root < roots.Size() && (roots.rows[root].bits & kFadeRootOwned) ? 2 : 3;
							}
							history.run = 1;
							history.runClass = cls;
							history.runVerdict = static_cast<std::uint8_t>(verdict & 3);
							history.runInView = o < snapshot.inView.size() && snapshot.inView[o];
							history.runDrawnBy = contiguous && history.last == 1 ? history.drawnBy : 0;
						}
					} else {
						history.run = 0;
					}
					if (state == 1)
						history.drawnBy = member ? 2 : 1;
					history.last = state;
					history.frame = snapshot.frame;
				}
				if (!kind)
					continue;
				damaged = true;
				if (counts.samples++ < 40) {
					const auto* geometry = o < snapshot.geometry.size() ? snapshot.geometry[o] : nullptr;
					const bool alive = geometry != nullptr;  // held by snapshot.tables
					static constexpr const char* kVerdicts[] = { "occluded (retest)", "visible", "rejected", "no verdict" };
					logger::info("[DCLF] set parity, frame {}: {} - object {} '{}'{}: verdict {}, depth build {}, colour build {}, {}{}{}", snapshot.frame, kind, o,
						alive ? geometry->name.c_str() : "?", alpha ? " (alpha tested)" : "", current ? kVerdicts[verdict] : "not this frame's",
						stateName(o < snapshot.depthState.size() ? snapshot.depthState[o] : kObjectStateAbsent),
						stateName(o < snapshot.colourState.size() ? snapshot.colourState[o] : kObjectStateAbsent),
						(flags & 2) ? "bound" : "not bound", member ? ", in the set" : "", (flags & 8) ? ", RECORD DISAGREES" : "");
				}
			}
			CensusActors(snapshot.frame, snapshot.geometry, fates,
				[&](std::size_t a_object) { return stateName(a_object < snapshot.colourState.size() ? snapshot.colourState[a_object] : kObjectStateAbsent); });
			context->Unmap(snapshot.staging.get(), 0);
			setParityStaging.push_back(std::move(snapshot.staging));
			if (frustum)
				context->Unmap(snapshot.frustumStaging.get(), 0);
			if (snapshot.frustumStaging)
				setParityStaging.push_back(std::move(snapshot.frustumStaging));
			++counts.frames;
			counts.framesWithDamage += damaged;
			if (counts.frames == 300) {
				// No verdict at all: the CPU culls the view, or the frame wrote none to the buffer read here. Nothing below was tested then.
				static constexpr const char* kNothingJudged = " <- NOTHING JUDGED: no GPU verdict was read";
				logger::info("[DCLF] set parity over {} frames ({} with damage, {} unread): depth without colour {} ({} alpha tested), colour without depth {} ({} alpha tested, {} with no verdict), in the set and drawn by nobody {} ({} alpha tested); in the set and GPU-culled {}; drawn outside the set {}; records disagreeing with the set {}; per frame {:.0f} depth draws, {:.0f} colour draws{}",
					counts.frames, counts.framesWithDamage, counts.skipped, counts.depthOnly, counts.alphaDepthOnly, counts.colourOnly, counts.alphaColourOnly,
					counts.colourUnpublished, counts.memberUndrawn, counts.alphaMemberUndrawn, counts.memberCulled, counts.outsideDrawn, counts.recordDisagrees,
					double(counts.depthDrawnTotal) / counts.frames, double(counts.colourDrawnTotal) / counts.frames,
					!counts.judged ? kNothingJudged :
					counts.depthOnly || counts.colourOnly || counts.memberUndrawn || counts.outsideDrawn || counts.recordDisagrees ? " <- SET PARITY" : " <- OK");
				// Counted only are fade rejections and frustum rejections the CPU program also culls or reads from later flags.
				// Flagged are frustum rejections the CPU has in view, and fade rejections the engine's own node contradicts.
				logger::info("[DCLF] set parity over {} frames: members rejected with their live bound in view: {} by the frustum (the CPU's program: {} culled "
							 "too, {} in view{}, {} in view by the preprocessed flags, {} not judged), {} by the fade test (roots faded out), {} of all of them skinned; "
							 "{} fade rejections the engine's node contradicts (the last at frame {}){}{}",
					counts.frames, counts.rejectedInView, counts.programCulled, counts.programInView, counts.programInView ? " <- WRONG CULLS" : "",
					counts.programPreprocessed, counts.programUnjudged, counts.fadeHiddenInView, counts.skinnedInView, counts.fadeContradicted,
					counts.fadeContradictedLast, !counts.judged ? kNothingJudged : counts.fadeContradicted ? " <- FADE" : counts.programInView ? "" : " <- OK",
					counts.fadeContradictedFirst.empty() ? "" : "; first: " + counts.fadeContradictedFirst);
				logger::info("[DCLF] set parity over {} frames: the main claims against the set: {} claimed outside it (drawn by nobody), {} members "
							 "not claimed{}",
					counts.frames, counts.claimedOutside, counts.unclaimedMembers, counts.claimedOutside || counts.unclaimedMembers ? " <- CLAIMS" : " <- OK");
				if (counts.gaps)
					logger::info("[DCLF] set parity over {} frames: {} gaps (resident, drawn, in the set and GPU-culled for 1-8 frames, drawn again; counted, not flagged: an "
								 "occlusion rejection is against this frame's depth): {} of one frame, {} of two, {} longer; {} occluded (retest), {} rejected; by the first gap "
								 "frame's rejection: frustum {}, owned fade root {}, resident fade test {}, HZB or tree height {}, no frustum stamp {}, no verdict {}; {} with the live "
								 "bound in view, {} within 60 frames of first resident, {} outside the set before, {} after; {} of them trees",
						counts.frames, counts.gaps, counts.gapsByLength[0], counts.gapsByLength[1], counts.gapsByLength[2], counts.gapsRetest, counts.gapsRejected,
						counts.gapsByClass[1], counts.gapsByClass[2], counts.gapsByClass[3], counts.gapsByClass[4], counts.gapsByClass[5], counts.gapsByClass[6],
						counts.gapsInView, counts.gapsNew, counts.gapsBeforeOutside, counts.gapsAfterOutside, counts.gapsTree);
				counts = {};
				// Forget geometries not seen for a while, so the history stays bounded.
				std::erase_if(gapHistory, [&](const auto& a_entry) { return a_entry.second.frame + 8 < snapshot.frame; });
			}
		}

		// Copy this frame's words and the CPU side, only when the depth build is this frame's too.
		if (&a_depth == &a_colour || setParityFrames.size() >= 8)
			return;
		auto* const visibilityView = diagnostics.setParityVisibility.Of(a_resources->visibility);
		if (!visibilityView)
			return;
		auto* const frustumView = diagnostics.setParityFrustum.Of(a_resources->frustum);
		SetParityFrame snapshot;
		D3D11_BUFFER_DESC desc{};
		visibilityView->GetDesc(&desc);
		// Drop released stagings of another size, since the visibility buffer grew.
		while (!setParityStaging.empty() && !snapshot.staging) {
			D3D11_BUFFER_DESC held{};
			setParityStaging.back()->GetDesc(&held);
			if (held.ByteWidth == desc.ByteWidth)
				snapshot.staging = std::move(setParityStaging.back());
			setParityStaging.pop_back();
		}
		if (!snapshot.staging) {
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.MiscFlags = 0;
			desc.StructureByteStride = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, snapshot.staging.put())))
				return;
		}
		context->CopyResource(snapshot.staging.get(), visibilityView);
		if (frustumView) {
			while (!setParityStaging.empty() && !snapshot.frustumStaging) {
				D3D11_BUFFER_DESC held{};
				setParityStaging.back()->GetDesc(&held);
				if (held.ByteWidth == desc.ByteWidth)
					snapshot.frustumStaging = std::move(setParityStaging.back());
				setParityStaging.pop_back();
			}
			D3D11_BUFFER_DESC staging = desc;
			staging.Usage = D3D11_USAGE_STAGING;
			staging.BindFlags = 0;
			staging.MiscFlags = 0;
			staging.StructureByteStride = 0;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (snapshot.frustumStaging || SUCCEEDED(globals::d3d::device->CreateBuffer(&staging, nullptr, snapshot.frustumStaging.put())))
				context->CopyResource(snapshot.frustumStaging.get(), frustumView);
		}
		// The frame the epochs drew, not the one the payloads were built in ahead.
		snapshot.frame = Scene::FrameView::Get().SceneStep();
		snapshot.framesLeft = 3;
		snapshot.depthState = a_depth.body->objectState;
		snapshot.colourState = a_colour.body->objectState;
		// Only a publication's tables. The coordinator's own are not the render thread's to hold.
		snapshot.tables = Scene::FrameView::Get().AcceptedTables();
		if (!snapshot.tables) {
			setParityStaging.push_back(std::move(snapshot.staging));
			if (snapshot.frustumStaging)
				setParityStaging.push_back(std::move(snapshot.frustumStaging));
			return;
		}
		const auto& tables = Scene::FrameView::Get().GetTables();
		const std::size_t objects = tables.objects.size();
		// A member that GPU culling kept and neither segment drew is drawn by nobody.
		snapshot.flags.assign(objects, 0);
		snapshot.geometry.assign(objects, nullptr);
		for (std::size_t o = 0; o < objects && o < tables.objectGeometry.size(); ++o) {
			const auto* geometry = tables.objectGeometry[o];
			snapshot.geometry[o] = geometry;
			const auto objectFlags = tables.objects[o].flags;
			std::uint8_t flags = 0;
			if (Scene::FrameView::Get().SetPhasesOf(static_cast<std::int32_t>(o)) & kSetMain)
				flags |= 1;
			if (Scene::FrameView::Get().IsMember(static_cast<std::int32_t>(o)))
				flags |= 2;
			if (objectFlags & kObjectAlphaTest)
				flags |= 4;
			// The record the builds read must agree, since kObjectMember is the set's bit.
			if (((objectFlags & kObjectMember) != 0) != ((flags & 1) != 0))
				flags |= 8;
			snapshot.flags[o] = flags;
		}
		// The engine's frustum verdict per member, using the same corner test as BuildDrawsCS's Culled.
		if (a_depth.culled) {
			const auto& m = a_depth.cullViewProj;
			snapshot.inView.assign(objects, 0);
			if (const auto* cull = Extensions::MainCullInput(); cull && cull->contribution.programWords) {
				const auto words = cull->contribution.programWords();
				snapshot.programWords.assign(words.begin(), words.end());
				::DCLF::Portals::UseDrawnPrograms(snapshot.programWords);
			}
			snapshot.bound.assign(objects, {});
			for (std::size_t o = 0; o < objects; ++o) {
				const auto* geometry = snapshot.geometry[o];
				if (!(snapshot.flags[o] & 1) || !geometry)
					continue;
				const auto& b = geometry->worldBound;
				snapshot.bound[o] = { b.center.x, b.center.y, b.center.z, b.radius };
				std::uint32_t outside = 0x3F;  // -x, +x, -y, +y, near, far, every corner outside
				for (std::uint32_t corner = 0; corner < 8; ++corner) {
					const float p[3] = { b.center.x + ((corner & 1) ? b.radius : -b.radius), b.center.y + ((corner & 2) ? b.radius : -b.radius),
						b.center.z + ((corner & 4) ? b.radius : -b.radius) };
					float clip[4];
					for (std::uint32_t row = 0; row < 4; ++row)
						clip[row] = m[row * 4] * p[0] + m[row * 4 + 1] * p[1] + m[row * 4 + 2] * p[2] + m[row * 4 + 3];
					std::uint32_t corners = 0;
					corners |= clip[0] < -clip[3] ? 1u : 0u;
					corners |= clip[0] > clip[3] ? 2u : 0u;
					corners |= clip[1] < -clip[3] ? 4u : 0u;
					corners |= clip[1] > clip[3] ? 8u : 0u;
					corners |= clip[2] < 0.0f ? 16u : 0u;
					corners |= clip[2] > clip[3] ? 32u : 0u;
					outside &= corners;
				}
				snapshot.inView[o] = outside == 0;
			}
		}
		{
			// The claims this frame draws from, by geometry.
			if (const auto set = Scene::FrameView::Get().FrameClaims()) {
				snapshot.claims.assign(objects, 0);
				for (std::size_t o = 0; o < objects; ++o)
					if (snapshot.geometry[o])
						snapshot.claims[o] = set->PhasesOf(snapshot.geometry[o]);
			}
		}
		setParityFrames.push_back(std::move(snapshot));
	}
}
