#pragma once

// What DCLF's hooks cost when the engine attaches 3D, with CS_DCLF_ATTACH_TIMES: attach-times.csv and hook-times.csv in the run folder.

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"

#include <cstdint>

namespace DCLF::AttachTimes
{
	namespace Detail
	{
		inline bool on = false;
	}
	inline bool On() { return Detail::on; }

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
		/** @brief Around the scene index's part of the hook. */
		void IndexBegins() { indexAt = child ? Now() : 0; }
		void IndexEnds() { indexNs = child ? Now() - indexAt : 0; }

	private:
		static std::uint64_t Now();
		void End();

		const RE::NiAVObject* child = nullptr;
		const RE::NiAVObject* parent = nullptr;
		std::uint64_t start = 0, capturedAt = 0, indexAt = 0, indexNs = 0;
		std::uint32_t geometries = 0;
		bool inWorld = false, used = false;
	};
}
