// Frame anchors: the stages' recordings for a frame revision, and their install at its adoption.

#include "RenderGraph/FrameAnchorsInternal.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/SlotParity.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <Resources/BackedResource.h>

#include <algorithm>

namespace FrameAnchors
{
	using namespace detail;

	/** @brief A revision's member stages, each with one recording request per frame slot that has a schedule. */
	struct RevisionRecordings
	{
		struct Slot
		{
			RenderGraph::Frame::SegmentFields fields;
			std::shared_ptr<SegmentRecording> entry;
		};
		struct Member
		{
			std::uint32_t declared = kDeclared;
			std::array<Slot, RenderGraphRuntime::kGameFramesInFlight> slots{};
			std::uint64_t staged = 0;                                       // the staged build the slots are recorded on, 0 for the attached one
			std::uint64_t stagedSince = 0;                                  // the frame the revision first saw it
			std::array<RenderGraph::Frame::SegmentFields, 2> stagedFields;  // by the slots' parity
			std::shared_ptr<const StageBuilt> stagedBuilt;
		};
		RecordVersions versions;
		std::vector<Member> members;
		std::vector<StageBuildNeed> needs;
	};

	namespace
	{
		void JoinRevision(RevisionRecordings& a_revision, std::uint32_t a_declared)
		{
			if (!std::ranges::contains(a_revision.members, a_declared, &RevisionRecordings::Member::declared))
				a_revision.members.push_back({ a_declared });
		}
	}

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
			if (ClientHolds(*client, d))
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
			if (state.host->StagedGeneration(EpochOfDeclared(d)) && state.stagedBuilds[d].load(std::memory_order_acquire))
				return true;
		return false;
	}

	void AddRevisionMembers(RevisionRecordings& a_revision, std::span<const std::uint32_t> a_epochs, std::vector<std::uint32_t>& a_others)
	{
		for (const auto epoch : a_epochs) {
			if (const auto declared = DeclaredOfEpoch(epoch); declared != kDeclared)
				JoinRevision(a_revision, declared);
			else if (!std::ranges::contains(a_others, epoch))
				a_others.push_back(epoch);
		}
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
		const auto waitFor = [&](std::uint32_t a_declared, std::string_view a_what) {
			if (progress.ready)
				progress.missing = a_declared;
			progress.ready = false;
			note(progress.waiting, a_what);
		};
		// Every staged build joins: its attached graph takes no new recording until the build is attached.
		for (std::uint32_t d = 0; d < kDeclared; ++d)
			if (host.StagedGeneration(EpochOfDeclared(d)) && state.stagedBuilds[d].load(std::memory_order_acquire))
				JoinRevision(a_revision, d);
		// So does every stage a needed build lands in, staged yet or not.
		for (const auto& need : a_revision.needs)
			for (std::uint32_t d = 0; d < kDeclared; ++d)
				if (need.segments >> d & 1u)
					JoinRevision(a_revision, d);
		// The need a member still waits for: the build it installs must hold it.
		const auto lacking = [&](const RevisionRecordings::Member& a_member) -> const StageBuildNeed* {
			const auto built = a_member.staged ? a_member.stagedBuilt : state.attachedBuilds[a_member.declared].load(std::memory_order_acquire);
			for (const auto& need : a_revision.needs)
				if ((need.segments >> a_member.declared & 1u) && !(built && built->snapshot->serial >= need.serial))
					return &need;
			return nullptr;
		};
		for (auto& member : a_revision.members) {
			const auto declared = member.declared;
			const auto& label = declaredInfo[declared].names.label;
			auto& recordings = state.declaredRecordings[declared];
			const std::uint64_t staged = host.StagedGeneration(EpochOfDeclared(declared));
			auto stagedBuilt = staged ? state.stagedBuilds[declared].load(std::memory_order_acquire) : nullptr;
			const std::uint64_t target = stagedBuilt ? staged : 0;
			// A new staged build replaces what was recorded.
			if (member.staged != target) {
				member.slots = {};
				member.staged = target;
				member.stagedSince = target ? a_frame : 0;
				member.stagedBuilt = std::move(stagedBuilt);
				member.stagedFields = {};
				if (target)
					++progress.newBuilds;
			}
			if (member.staged) {
				++progress.builds;
				for (std::uint32_t parity = 0; parity < 2; ++parity)
					member.stagedFields[parity] = DescribeDeclaredFrom(state, declared, true, member.stagedBuilt.get(), member.staged, true, parity);
			}
			// Nothing is recorded on a build the member will not install: its passes were made for the clients' old keys, and a copy at the
			// old size does not fit a smaller texture.
			if (const auto* need = lacking(member)) {
				waitFor(declared, fmt::format("{} build holding {}", label, need->what));
				continue;
			}
			const auto usable = [&](const std::shared_ptr<const org::EpochRecording>& a_recording) {
				return a_recording && (member.staged ? a_recording->buildGeneration == member.staged : host.EpochRecordingCurrent(*a_recording));
			};
			for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight; ++s) {
				auto& slot = member.slots[s];
				// On a staged build every slot is recorded, unless the stage is absent. On the attached one, Schedule records a slot without
				// a current schedule after adoption.
				const RenderGraph::Frame::SegmentFields* wanted = nullptr;
				if (member.staged) {
					if (const auto& staged = member.stagedFields[RenderGraph::Frame::ParityOfSlot(s)]; staged.graph)
						wanted = &staged;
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
					if (!status.settled) {
						waitFor(declared, fmt::format("{} slot {}", label, s));
						continue;
					}
					if (usable(recorded)) {
						++progress.recordings;
						continue;
					}
					// Fatal in every build: drawing the frame another way would hide the defect.
					if (!recorded && !status.dropped)
						RenderGraph::Fatal("frame segments",
							fmt::format("the {} could not be recorded, so the frame cannot be drawn. Description: graph build {}, clients on {:#x} of {}, "
										"pass revisions {:#x}, frame slot {}. Cause: {}",
								label, slot.fields.graph, slot.fields.clientsOn, slot.fields.clients, slot.fields.passes, s, status.error.empty() ? std::string("no recording") : status.error));
					// Dropped by a build, or recorded on one replaced since.
					++progress.askedAgain;
					note(progress.dropReasons, fmt::format("{} slot {}{}: {}", label, s, member.staged ? " (staged build)" : "",
												   recorded ? std::string("a build attached since it was recorded") : status.error));
				}
				slot.fields = *wanted;
				slot.entry = RequestDeclared(state, declared, slot.fields, s, a_frame, member.staged ? " (frame revision, staged build)" : " (frame revision)",
					nullptr, a_revision.versions);
				if (usable(recordings.cache.RecordingOf(*slot.entry)))
					++progress.recordings;
				else
					waitFor(declared, fmt::format("{} slot {}", label, s));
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
				if (host.BuildGeneration(EpochOfDeclared(declared)) != member.staged)
					fail(declared, 0, fmt::format("lost its staged build {}", member.staged));
				std::array<State::Scheduled, RenderGraphRuntime::kGameFramesInFlight> next{};
				for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight; ++s) {
					const auto& fields = member.stagedFields[RenderGraph::Frame::ParityOfSlot(s)];
					if (!fields.graph)
						continue;
					const auto& slot = member.slots[s];
					auto recorded = slot.entry ? recordings.cache.RecordingOf(*slot.entry) : nullptr;
					if (!recorded || !host.EpochRecordingCurrent(*recorded) || !(slot.fields == fields))
						fail(declared, s, "lost its staged build's recording");
					next[s] = { fields, std::move(recorded), member.stagedBuilt->snapshot };
				}
				// How many frames a new key's passes took to arrive.
				std::string keyNote;
				const auto& key = member.stagedBuilt->key;
				if (auto& use = state.keyUse[declared]; key && !key->all && key->serial >= use.requestedSerial && use.switchedSerial < use.requestedSerial) {
					keyNote = fmt::format("; its key was asked for at frame {}, {} frames before", use.requestedFrame, a_frame - use.requestedFrame);
					use.switchedSerial = use.requestedSerial;
				}
				const auto& before = state.schedule[declared][0];
				const auto what = fmt::format("build {} attached with its frame revision and its recordings for every frame slot{}{}", member.staged,
					before.recording ? fmt::format(" ({})", RenderGraph::Frame::DiffFields(before.fields, member.stagedFields[RenderGraph::Frame::ParityOfSlot(0)])) : std::string(), keyNote);
				state.schedule[declared] = next;
				// Each recording of the replaced build keeps its graph and alias pools alive.
				recordings.cache.EraseIf([&](const SegmentRecording& a_kept) {
					const auto& status = a_kept.LockedStatus();
					return status.Ready() && status.recordings.front()->buildGeneration != member.staged;
				});
				Driver::NoteSwitch(segment, a_frame, 0, a_frame - member.stagedSince, what);
				state.stagedBuilds[declared].store(nullptr, std::memory_order_release);
				continue;
			}
			for (std::uint32_t s = 0; s < RenderGraphRuntime::kGameFramesInFlight; ++s) {
				const auto& slot = member.slots[s];
				if (!slot.entry)
					continue;
				auto recorded = recordings.cache.RecordingOf(*slot.entry);
				auto& scheduled = state.schedule[declared][s];
				if (!recorded || !scheduled.recording || !(scheduled.fields == slot.fields))
					fail(declared, s, "changed");
				scheduled.recording = std::move(recorded);  // the description and its build stay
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
			// Only the cache's references go: a slot's schedule holds its own.
			dropped += state.declaredRecordings[d].cache.EraseIf([&](const SegmentRecording& a_kept) {
				if (a_kept.key.versionsSerial != 0)  // no lookup asks for a past revision's serial
					return true;
				// Made with versions an adoption replaced since.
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
			state.declaredRecordings[d].cache.EraseIf([&](const SegmentRecording& a_kept) {
				checked = true;
				const auto& status = a_kept.LockedStatus();
				recording |= !status.settled;
				return status.Ready() && !status.recordings.empty() && status.recordings.front() &&
				       !host.EpochRecordingBackingsCurrent(*status.recordings.front(), a_kept.key.slot);
			});
		}
		// One still under way may have bound what a move left behind, so check again.
		if (recording)
			left = kDeclared;
	}
}
