#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace org
{
	struct IResourceVersions;
}

/**
* @brief The CS stages' recordings for one frame revision. Each member stage records every frame slot that has a schedule against the
* revision's versions and staged builds, and adoption installs them all in one frame. Render owner, at a frame's Begin.
*/
namespace FrameAnchors
{
	/** @brief Opaque outside FrameAnchorsRevision.cpp. */
	struct RevisionRecordings;

	struct RevisionProgress
	{
		bool ready = false;            // every member slot with a schedule has a current recording
		std::uint32_t recordings = 0;  // what adoption installs
		std::uint32_t askedAgain = 0;  // dropped, or recorded on a build replaced since
		std::uint32_t missing = 0;     // a member stage without its recording (a SegmentId value), unless ready
		std::uint32_t builds = 0;      // members recorded on their staged build
		std::uint32_t newBuilds = 0;   // staged builds this call found first: new inputs of the revision
		std::string waiting;
		std::string dropReasons;  // for askedAgain
	};

	/** @brief The members are the CS stages among a_epochs. The other epochs go to a_others, for the fragment sources. */
	std::shared_ptr<RevisionRecordings> MakeRevisionRecordings(std::span<const std::uint32_t> a_epochs, std::shared_ptr<const org::IResourceVersions> a_versions,
		std::uint64_t a_serial, std::vector<std::uint32_t>& a_others);

	/**
	* @brief A client registered or removed for a revision needs this: every declared segment in segments (a bit per SegmentId) takes a
	* build made from the anchors' snapshot serial or a newer one.
	*/
	struct StageBuildNeed
	{
		std::uint64_t segments = 0;
		std::uint64_t serial = 0;
		std::string what;  // for the logs, as "client 'cs.exp-height-fog'"
	};

	/** @brief The declared segments that hold client a_id now, a bit each. */
	std::uint64_t ClientSegments(std::string_view a_id);

	/** @brief The serial of the anchors' newest snapshot, which holds every registration so far. */
	std::uint64_t ClientsSerial();

	/** @brief Replaces the needs given before. */
	void RequireBuilds(RevisionRecordings& a_revision, std::vector<StageBuildNeed> a_needs);

	/** @brief Whether a CS stage has a staged build, which only a frame revision attaches. */
	bool StagedStages();

	/** @brief Adds the CS stages of a_epochs that are not members yet. */
	void AddRevisionMembers(RevisionRecordings& a_revision, std::span<const std::uint32_t> a_epochs, std::vector<std::uint32_t>& a_others);

	/**
	* @brief Asks for what is missing and says whether the revision can be adopted now. Every CS stage with a staged build joins and
	* records on that, since its attached graph takes no new recording meanwhile.
	*/
	RevisionProgress AdvanceRevisionRecordings(RevisionRecordings& a_revision, std::uint64_t a_frame);

	/** @brief Of the members recorded on a staged build, for GraphHost::AttachStagedEpochGraphs. */
	std::vector<std::uint32_t> RevisionStagedEpochs(const RevisionRecordings& a_revision);

	/** @brief For the logs. */
	std::vector<std::string> RevisionMembers(const RevisionRecordings& a_revision);

	/**
	* @brief Inside the adoption point of the Begin that reported ready, after the versions were adopted and the staged builds attached. Fatal
	* on a mismatch.
	*/
	void InstallRevisionSchedules(const RevisionRecordings& a_revision, std::uint64_t a_frame);

	/**
	* @brief Inside the adoption point, when no revision is in preparation: drops the kept recordings that bind versions no frame selects
	* again, since each would hold its versions' memory. Schedules keep their own references. Returns how many went.
	*/
	std::size_t DropStaleVersionRecordings();

	/** @brief After the seal's relocation commit: drops the kept recordings that bound memory a move left behind, which they would hold. */
	void DropSupersededRecordings();
}
