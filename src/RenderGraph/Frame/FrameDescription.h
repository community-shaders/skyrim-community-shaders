#pragma once

#include "RenderGraph/Frame/SegmentId.h"

#include <array>
#include <cstdint>
#include <string>

/** @brief What CS decides a frame contains, at Renderer::Begin. Keep this header free of ORG includes. */
namespace RenderGraph::Frame
{
	/** @brief Decided from the menu stack, the loading screen and Bink events. */
	enum class Kind : std::uint8_t
	{
		World,        // no menu freezes the background and the player has 3D
		FrozenWorld,  // a menu freezes the background: the world is captured once and then composited
		MainMenu,     // or any frame before the player has 3D
		Loading,      // on the loading loop's thread
		Bink,         // begun by BSMoviePlayer::Tick, such as the startup logo
		Count
	};

	const char* KindName(Kind a_kind);

	inline constexpr std::uint32_t kSegmentClients = 64;

	/** @brief What a segment's recording depends on. Frames with equal fields submit the same kept recording. */
	struct SegmentFields
	{
		bool declared = false;  // the frame contains the segment, so its end tap is expected
		std::uint64_t graph = 0;
		std::uint32_t clients = 0;
		std::uint64_t clientsOn = 0;  // a bit per client in the graph's client order
		// How many instances of each client's passes run this frame. 0 for a client without instances.
		std::array<std::uint8_t, kSegmentClients> instances{};
		// A hash of the pass revisions.
		std::uint64_t passes = 0;
		// A bit per declared row of the clients. A pass whose bit is clear records only its barriers.
		std::array<std::uint64_t, 4> rows{};

		friend bool operator==(const SegmentFields&, const SegmentFields&) = default;
	};

	struct Description
	{
		Kind kind = Kind::MainMenu;
		bool capture = false;  // of a FrozenWorld: the frame that draws the world once
		// A fragment source draws the world, which never stops once started. Before that every clear keeps its own ticket.
		bool sceneDraws = false;
		std::uint64_t frame = 0;  // the frame clock's beginFrame
		std::uint32_t slot = 0;   // the frame clock's: selects the published copy and latch regions
		std::uint32_t parity = 0;
		std::array<SegmentFields, kSegments> segments{};

		/** @brief A world frame, or a frozen world's capture frame. */
		bool DrawsWorld() const { return kind == Kind::World || (kind == Kind::FrozenWorld && capture); }
		/** @brief A frame that draws the world has every stage, any other the UI stage alone. */
		bool Holds(SegmentId a_segment) const { return a_segment == SegmentId::Ui || DrawsWorld(); }

		const SegmentFields& Segment(SegmentId a_segment) const { return segments[static_cast<std::size_t>(a_segment)]; }
		SegmentFields& Segment(SegmentId a_segment) { return segments[static_cast<std::size_t>(a_segment)]; }
	};

	/** @brief Never 0. */
	std::uint64_t FieldsHash(const SegmentFields& a_fields);

	/** @brief "name old -> new"; empty when equal. */
	std::string DiffFields(const SegmentFields& a_before, const SegmentFields& a_after);

	/** @brief Leaves out the frame number, slot and parity. */
	std::string DiffFrame(const Description& a_before, const Description& a_after);
}
