// Frame anchors: the stages' recordings for a frame revision, and their install when the revision is adopted.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsInternal.h"
#include "RenderGraph/FrameClock.h"

#include "EngineZones.h"
#include "Globals.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/DeclareRegistration.h"
#include "RenderGraph/Frame/EpochRecordings.h"
#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/RecipeTable.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/RevisionRecordings.h"
#include "EnginePorts/LoadingScreen/LoadingScreen.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxvkImageImport.h"
#include "RenderGraph/ExternalWork.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageRegistry.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/SharedConstants.h"
#include "Snapshot/EngineReads.h"
#include "RenderGraph/Testing/GraphFrames.h"
#include "Utils/Hash.h"

#include <DirectXTex.h>
#include <OpenRenderGraph/Host/EpochRecording.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Render/LatchBlock.h>
#include <Render/PassExecutionContext.h>
#include <Render/PreparedPass.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/RenderGraphPass.h>

#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>
#include <unordered_set>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <map>
#include <set>
#include <mutex>
#include <optional>
#include <source_location>
#include <typeindex>

namespace FrameAnchors
{
	using namespace detail;

	/** @brief A revision's member stages, each with one recording request per frame slot that has a schedule. */
	struct RevisionRecordings
	{
		struct Slot
		{
			RenderGraph::Frame::SegmentFields fields;  // the slot's schedule the recording was asked for
			std::shared_ptr<SegmentRecording> entry;
		};
		struct Member
		{
			std::uint32_t declared = kDeclared;
			std::array<Slot, RenderGraphRuntime::kGameFramesInFlight> slots{};
			// The staged build the slots are recorded on (0: the attached one), with what describes it.
			std::uint64_t staged = 0;
			std::uint64_t stagedSince = 0;  // the frame the revision first saw that build
			RenderGraph::Frame::SegmentFields stagedFields;
			std::shared_ptr<const Snapshot> stagedBuilt;
			std::shared_ptr<const BuildKey> stagedKey;
		};
		RecordVersions versions;
		std::vector<Member> members;
		std::vector<StageBuildNeed> needs;
	};

	std::shared_ptr<RevisionRecordings> MakeRevisionRecordings(std::span<const std::uint32_t> a_epochs, std::shared_ptr<const org::IResourceVersions> a_versions,
		std::uint64_t a_serial, std::vector<std::uint32_t>& a_others)
	{
		auto revision = std::make_shared<RevisionRecordings>();
		revision->versions = { std::move(a_versions), a_serial };
		AddRevisionMembers(*revision, a_epochs, a_others);
		return revision;
	}

	std::uint64_t ClientSegments(std::string_view a_id)
	{
		auto lock = Guard();
		auto& state = Anchors();
		auto* client = FindClient(state, a_id);
		if (!client)
			return 0;
		std::uint64_t segments = 0;
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.declaredEpochs[d] && ClientHolds(*client, d))
				segments |= std::uint64_t{ 1 } << d;
		return segments;
	}

	std::uint64_t ClientsSerial()
	{
		auto lock = Guard();
		return Anchors().serial;
	}

	void RequireBuilds(RevisionRecordings& a_revision, std::vector<StageBuildNeed> a_needs)
	{
		a_revision.needs = std::move(a_needs);
	}

	bool StagedStages()
	{
		auto& state = Anchors();
		if (!state.host)
			return false;
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.declaredEpochs[d] && state.host->StagedGeneration(EpochOfDeclared(d)) && state.stagedSnapshots[d].load(std::memory_order_acquire))
				return true;
		return false;
	}

	std::uint32_t AddRevisionMembers(RevisionRecordings& a_revision, std::span<const std::uint32_t> a_epochs, std::vector<std::uint32_t>& a_others)
	{
		std::uint32_t added = 0;
		for (const auto epoch : a_epochs) {
			const auto declared = DeclaredOfEpoch(epoch);
			if (declared == kDeclared) {
				if (std::ranges::find(a_others, epoch) == a_others.end())
					a_others.push_back(epoch);
				continue;
			}
			if (std::ranges::any_of(a_revision.members, [&](const RevisionRecordings::Member& a_member) { return a_member.declared == declared; }))
				continue;
			a_revision.members.push_back({ declared });
			++added;
		}
		return added;
	}

	RevisionProgress AdvanceRevisionRecordings(RevisionRecordings& a_revision, std::uint64_t a_frame)
	{
		RevisionProgress progress;
		auto& state = Anchors();
		progress.ready = true;
		if (!state.host)
			return progress;
		auto lock = Guard();
		auto& host = *state.host;
		const auto note = [](std::string& a_line, std::string_view a_what) {
			a_line += fmt::format("{}{}", a_line.empty() ? "" : ", ", a_what);
		};
		const auto missing = [&](std::uint32_t a_declared, std::uint32_t a_slot) {
			if (progress.ready)
				progress.missing = a_declared;
			progress.ready = false;
			note(progress.waiting, fmt::format("{} slot {}", declaredInfo[a_declared].names.label, a_slot));
		};
		// Every staged stage build joins the revision. Its attached graph takes no new recording until the build is attached.
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (state.declaredEpochs[d] && host.StagedGeneration(EpochOfDeclared(d)) && state.stagedSnapshots[d].load(std::memory_order_acquire) &&
				std::ranges::none_of(a_revision.members, [&](const RevisionRecordings::Member& a_member) { return a_member.declared == d; }))
				a_revision.members.push_back({ d });
		// Stages a needed build lands in are members, whether it is staged yet or not.
		for (const auto& need : a_revision.needs)
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if ((need.segments >> d & 1u) && state.declaredEpochs[d] &&
					std::ranges::none_of(a_revision.members, [&](const RevisionRecordings::Member& a_member) { return a_member.declared == d; }))
					a_revision.members.push_back({ d });
		// The need a member still waits for, or null. A needed build must be the one the member installs: staged, or already attached.
		const auto lacking = [&](const RevisionRecordings::Member& a_member) -> const StageBuildNeed* {
			const auto built = a_member.staged ? a_member.stagedBuilt : state.declaredSnapshots[a_member.declared].load(std::memory_order_acquire);
			for (const auto& need : a_revision.needs)
				if ((need.segments >> a_member.declared & 1u) && !(built && built->serial >= need.serial))
					return &need;
			return nullptr;
		};
		for (auto& member : a_revision.members) {
			const auto declared = member.declared;
			const auto& label = declaredInfo[declared].names.label;
			auto& recordings = state.declaredRecordings[declared];
			const std::uint64_t staged = host.StagedGeneration(EpochOfDeclared(declared));
			auto stagedBuilt = staged ? state.stagedSnapshots[declared].load(std::memory_order_acquire) : nullptr;
			const std::uint64_t target = stagedBuilt ? staged : 0;
			// A new staged build replaces what was recorded for the member. It is a new input, not a drop.
			if (member.staged != target) {
				member.slots = {};
				member.staged = target;
				member.stagedSince = target ? a_frame : 0;
				member.stagedBuilt = std::move(stagedBuilt);
				member.stagedKey = target ? state.stagedKeys[declared].load(std::memory_order_acquire) : nullptr;
				member.stagedFields = {};
				if (target)
					++progress.newBuilds;
			}
			if (member.staged) {
				++progress.builds;
				member.stagedFields = DescribeDeclaredFrom(state, declared, true, member.stagedBuilt, state.stagedPasses[declared].load(std::memory_order_acquire),
					member.staged, member.stagedKey.get(), true);
			}
			// Nothing is recorded on a build the member will not install. Its passes were made for the clients' old keys, so with this
			// revision's versions they can be wrong: a copy at the old size does not fit a smaller texture.
			if (const auto* need = lacking(member)) {
				if (progress.ready)
					progress.missing = declared;
				progress.ready = false;
				note(progress.waiting, fmt::format("{} build holding {}", label, need->what));
				continue;
			}
			const auto usable = [&](const std::shared_ptr<const org::EpochRecording>& a_recording) {
				return a_recording && (member.staged ? a_recording->buildGeneration == member.staged : host.EpochRecordingCurrent(*a_recording));
			};
			for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight; ++s) {
				auto& slot = member.slots[s];
				// On a staged build every slot is recorded, unless the build leaves the stage absent. On the attached one, a slot
				// without a current schedule binds nothing yet; after adoption Schedule records it against the adopted versions.
				const RenderGraph::Frame::SegmentFields* wanted = nullptr;
				if (member.staged) {
					if (member.stagedFields.graph)
						wanted = &member.stagedFields;
				} else if (const auto& scheduled = state.schedule[declared][s]; scheduled.recording && host.EpochRecordingCurrent(*scheduled.recording)) {
					wanted = &scheduled.fields;
				}
				if (!wanted) {
					slot = {};
					continue;
				}
				if (slot.entry && slot.fields == *wanted) {
					const auto status = recordings.cache.Read(*slot.entry);
					const auto recorded = status.Ready() ? status.recordings.front() : nullptr;
					const bool dropped = status.dropped;
					const auto& error = status.error;
					if (!status.settled) {
						missing(declared, s);
						continue;
					}
					if (usable(recorded)) {
						++progress.recordings;
						continue;
					}
					// A failed segment recording stops the game in every build. Drawing the frame another way would hide the defect.
					if (!recorded && !dropped)
						RenderGraph::Fatal("frame segments",
							fmt::format("the {} could not be recorded, so the frame cannot be drawn. Description: graph build {}, clients on {:#x} of {}, "
										"pass revisions {:#x}, frame slot {}. Cause: {}",
								label, slot.fields.graph, slot.fields.clientsOn, slot.fields.clients, slot.fields.passes, s, error.empty() ? std::string("no recording") : error));
					// Dropped by a build, or recorded on a build replaced since: asked for again.
					++progress.askedAgain;
					note(progress.dropReasons, fmt::format("{} slot {}{}: {}", label, s, member.staged ? " (staged build)" : "",
												   recorded ? std::string("a build attached since it was recorded") : error));
				}
				slot.fields = *wanted;
				slot.entry = RequestDeclared(state, declared, slot.fields, s, a_frame, member.staged ? " (frame revision, staged build)" : " (frame revision)",
					nullptr, a_revision.versions);
				if (usable(recordings.cache.RecordingOf(*slot.entry)))
					++progress.recordings;
				else
					missing(declared, s);
			}
		}
		return progress;
	}

	std::vector<std::uint32_t> RevisionStagedEpochs(const RevisionRecordings& a_revision)
	{
		std::vector<std::uint32_t> epochs;
		for (const auto& member : a_revision.members)
			if (member.staged)
				epochs.push_back(EpochOfDeclared(member.declared));
		return epochs;
	}

	std::vector<std::string> RevisionMembers(const RevisionRecordings& a_revision)
	{
		std::vector<std::string> labels;
		for (const auto& member : a_revision.members)
			labels.emplace_back(member.staged ? fmt::format("{} (build {})", declaredInfo[member.declared].names.label, member.staged) :
			                                    std::string(declaredInfo[member.declared].names.label));
		return labels;
	}

	void InstallRevisionSchedules(const RevisionRecordings& a_revision, std::uint64_t a_frame)
	{
		auto& state = Anchors();
		if (!state.host)
			return;
		auto lock = Guard();
		auto& host = *state.host;
		const auto fail = [](std::uint32_t a_declared, std::uint32_t a_slot, std::string_view a_what) {
			RenderGraph::Fatal("frame revision", fmt::format("the {}'s frame slot {} {} between its frame revision's last check and its adoption",
													 declaredInfo[a_declared].names.label, a_slot, a_what));
		};
		for (const auto& member : a_revision.members) {
			const auto declared = member.declared;
			auto& recordings = state.declaredRecordings[declared];
			const auto segment = static_cast<SegmentId>(declared);
			if (member.staged) {
				// The staged build was attached with the revision. Every slot takes its description, or none when the stage is absent on it.
				if (host.BuildGeneration(EpochOfDeclared(declared)) != member.staged)
					fail(declared, 0, fmt::format("lost its staged build {}", member.staged));
				std::array<State::Scheduled, RenderGraphRuntime::kGameFramesInFlight> next{};
				for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight && member.stagedFields.graph; ++s) {
					const auto& slot = member.slots[s];
					auto recorded = slot.entry ? recordings.cache.RecordingOf(*slot.entry) : nullptr;
					if (!recorded || !host.EpochRecordingCurrent(*recorded) || !(slot.fields == member.stagedFields))
						fail(declared, s, "lost its staged build's recording");
					next[s] = { member.stagedFields, std::move(recorded), member.stagedBuilt };
				}
				// For a build asked for by a new key, how many frames its passes took to arrive.
				std::string keyNote;
				if (auto& use = state.keyUse[declared]; member.stagedKey && !member.stagedKey->all && member.stagedKey->serial >= use.requestedSerial &&
														use.switchedSerial < use.requestedSerial) {
					keyNote = fmt::format("; its key was asked for at frame {}, {} frames before", use.requestedFrame, a_frame - use.requestedFrame);
					use.switchedSerial = use.requestedSerial;
				}
				const auto& before = state.schedule[declared][0];
				const auto what = fmt::format("build {} attached with its frame revision and its recordings for every frame slot{}{}", member.staged,
					before.recording ? fmt::format(" ({})", RenderGraph::Frame::DiffFields(before.fields, member.stagedFields)) : std::string(), keyNote);
				state.schedule[declared] = next;
				// The replaced build's recordings are never used again. Each keeps that build's graph and alias pools alive.
				recordings.cache.EraseIf([&](const SegmentRecording& a_kept) {
					const auto& status = a_kept.LockedStatus();
					return status.Ready() && status.recordings.front()->buildGeneration != member.staged;
				});
				Driver::NoteSwitch(segment, a_frame, 0, a_frame - member.stagedSince, what);
				state.stagedSnapshots[declared].store(nullptr, std::memory_order_release);
				state.stagedPasses[declared].store(nullptr, std::memory_order_release);
				state.stagedKeys[declared].store(nullptr, std::memory_order_release);
				continue;
			}
			for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight; ++s) {
				const auto& slot = member.slots[s];
				if (!slot.entry)
					continue;
				auto recorded = recordings.cache.RecordingOf(*slot.entry);
				auto& scheduled = state.schedule[declared][s];
				// The revision was found ready in this Begin, so nothing may have moved since.
				if (!recorded || !scheduled.recording || !(scheduled.fields == slot.fields))
					fail(declared, s, "changed");
				// The description and its build stay. Only what the slot binds moves to the adopted versions.
				scheduled.recording = std::move(recorded);
			}
		}
	}

	std::size_t DropStaleVersionRecordings()
	{
		auto& state = Anchors();
		if (!state.host)
			return 0;
		auto lock = Guard();
		auto& host = *state.host;
		std::size_t dropped = 0;
		for (std::uint32_t d = 0; d < kDeclared; ++d) {
			if (!state.declaredEpochs[d])
				continue;
			// A frame slot's schedule holds its own reference, and a retiring revision holds its entries until the GPU is past it.
			// So only the cache's reference goes here.
			dropped += state.declaredRecordings[d].cache.EraseIf([&](const SegmentRecording& a_kept) {
				// Named versions belong to one revision. Once it is adopted or superseded, no lookup asks for its serial again.
				if (a_kept.key.versionsSerial != 0)
					return true;
				// A recording of the versions current when it was made, which an adoption replaced since, never runs again.
				const auto& status = a_kept.LockedStatus();
				return status.Ready() && !status.recordings.empty() && status.recordings.front() &&
				       !host.EpochRecordingVersionsCurrent(*status.recordings.front(), a_kept.key.slot);
			});
		}
		return dropped;
	}

	void DropSupersededRecordings()
	{
		auto& state = Anchors();
		if (!state.host)
			return;
		// One epoch with recordings a frame: a check walks everything a recording bound, and nothing waits for the memory.
		static std::uint64_t checkedAt = 0;
		static std::uint32_t next = 0, left = 0;
		const auto serial = org::BackingVersion::SupersededSerial();
		if (std::exchange(checkedAt, serial) != serial)
			left = kDeclared;
		if (!left)
			return;
		auto lock = Guard();
		auto& host = *state.host;
		bool recording = false;
		for (bool checked = false; left && !checked; --left) {
			const auto d = next;
			next = (next + 1) % kDeclared;
			if (state.declaredEpochs[d])
				state.declaredRecordings[d].cache.EraseIf([&](const SegmentRecording& a_kept) {
					checked = true;
					const auto& status = a_kept.LockedStatus();
					recording |= !status.settled;
					return status.Ready() && !status.recordings.empty() && status.recordings.front() &&
					       !host.EpochRecordingBackingsCurrent(*status.recordings.front(), a_kept.key.slot);
				});
		}
		// One still under way may have bound what a move left behind, and the next move may be far off. So its stage is checked again.
		if (recording)
			left = kDeclared;
	}
}
