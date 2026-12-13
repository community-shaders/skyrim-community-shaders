#pragma once

// What DCLF's hooks cost when the engine attaches 3D, with CS_DCLF_ATTACH_TIMES: attach-times.csv and hook-times.csv in the run folder.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"

#include <array>
#include <cstdint>
#include <intrin.h>

namespace DCLF::AttachTimes
{
	namespace Detail
	{
		inline bool on = false;
	}
	inline bool On() { return Detail::on; }

	/** @brief The parts of ScenePublish's work in an attach's hook. */
	enum class Part : std::uint8_t
	{
		kLights,      // the lights below it keyed again
		kWalk,        // the nodes of one without a capture
		kObjects,     // its objects' list and their keys
		kPlaced,      // whether the world update has placed a geometry
		kSample,      // its placement
		kPalette,     // its skin's bones
		kPointers,    // its properties' pointers
		kProperties,  // the properties' values
		kKept,        // what its thread keeps until the lane has it
		kMessage,     // the message
		kCount
	};
	using Parts = std::array<std::uint64_t, static_cast<std::size_t>(Part::kCount)>;
	namespace Detail
	{
		inline thread_local Parts t_ticks{};
	}
	/** @brief A part, from here to the end of its block. Parts don't nest. In the clock's ticks: it is read several times for each geometry. */
	class PartTime
	{
	public:
		explicit PartTime(Part a_part) :
			part(a_part), start(On() ? __rdtsc() : 0) {}
		~PartTime()
		{
			if (start)
				Detail::t_ticks[static_cast<std::size_t>(part)] += __rdtsc() - start;
		}
		PartTime(const PartTime&) = delete;
		PartTime& operator=(const PartTime&) = delete;

	private:
		const Part part;
		const std::uint64_t start;
	};

	/** @brief Before DCLF's first subscription. Reads the switch. */
	void Init();
	void Install();

	/** @brief One attach's hook, from its start to its end. A row of the file when the attach was in the world. */
	class Scope
	{
	public:
		Scope(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent) :
			child(On() ? a_child : nullptr), parent(a_parent), start(child ? Now() : 0) {}
		~Scope()
		{
			if (child)
				End();
		}
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

		/** @brief The attach's capture, taken just now, or null out of the world. */
		void Captured(const SceneCapture::Records* a_records)
		{
			if (!child)
				return;
			capturedAt = Now();
			inWorld = a_records != nullptr;
			used = a_records && a_records->loaded;
			geometries = a_records ? static_cast<std::uint32_t>(a_records->geometries.size()) : 0u;
		}
		/** @brief Around ScenePublish's part of the hook. */
		void IndexBegins()
		{
			if (!child)
				return;
			Detail::t_ticks = {};
			indexAt = Now();
			indexTicks = __rdtsc();
		}
		void IndexEnds()
		{
			if (!child)
				return;
			indexTicks = __rdtsc() - indexTicks;
			indexNs = Now() - indexAt;
			parts = Detail::t_ticks;
		}

	private:
		static std::uint64_t Now();
		void End();

		const RE::NiAVObject* child = nullptr;
		const RE::NiAVObject* parent = nullptr;
		std::uint64_t start = 0, capturedAt = 0, indexAt = 0, indexNs = 0, indexTicks = 0;
		Parts parts{};
		std::uint32_t geometries = 0;
		bool inWorld = false, used = false;
	};
}
