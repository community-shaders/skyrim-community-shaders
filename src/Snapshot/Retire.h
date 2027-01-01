#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace RE
{
	class NiRefObject;
	template <class T>
	class NiPointer;
}

/**
 * @brief Snapshot lifetimes, by lane:
 * - Engine: an engine object's last reference runs destructors that touch scene graph, renderer and texture database state with no lock. So the main thread
 * drains it right after the frame-job wait. Any thread may drop a reference that is not the last. Nothing waits for the GPU here: the engine's GPU objects
 * are Tripwire handles, which give what they stand for to RenderGraphRuntime::ReleaseAfterGpu.
 * - Frame: the few big things each frame lets go, and whatever else the GPU may still read. They stay alive until the GPU finished the render frame they
 * name (0: the next drain). Drained before the engine lane and without a budget, so thousands of released objects never keep a frame's state alive.
 * CS objects without engine references go through RenderGraphRuntime::ReleaseAtFrameEnd instead.
 *
 * The queues are never cleaned up, since nothing may release engine objects while the process is torn down.
 */
namespace Snapshot
{
	struct FrameSnapshot;

	namespace Retire
	{
		enum class Lane : std::uint8_t
		{
			Engine,  // on the main thread, after the update's frame jobs
			Frame,   // on the main thread, before the engine lane
		};

		std::uint64_t NewestFrame();

		/** @brief Any thread. Lets a_object go once the GPU finished render frame a_afterFrame (0: none). */
		void Push(Lane a_lane, std::shared_ptr<const void> a_object, std::uint64_t a_afterFrame);

		/** @brief Any thread. Push, for the newest render frame begun. */
		inline void AfterThisFrame(Lane a_lane, std::shared_ptr<const void> a_object) { Push(a_lane, std::move(a_object), NewestFrame()); }

		/** @brief Any thread. An owner whose destructor may let go of engine objects, and of nothing the GPU reads that is not a Tripwire handle. */
		inline void PushOwner(std::shared_ptr<const void> a_owner) { Push(Lane::Engine, std::move(a_owner), 0); }

		/** @brief Any thread. Drops the reference now, or hands it to the engine lane when it is the object's last. */
		void Release(RE::NiPointer<RE::NiRefObject>&& a_reference);

		/** @brief Any thread. Release for each, in a background job when there are many. a_plain owns memory without engine references. */
		void ReleaseAll(std::vector<RE::NiPointer<RE::NiRefObject>>&& a_references, std::vector<std::shared_ptr<void>>&& a_plain = {});

		/** @brief Main thread, in the engine lane's drain. A node's children go back to the lane first, to spread the subtree. */
		void ReleaseEngine(RE::NiRefObject* a_object);

		/** @brief Render side, at adoption: retires the snapshot it rendered last in a_lastFrame. */
		void RenderedSnapshot(std::shared_ptr<const FrameSnapshot>&& a_snapshot, std::uint64_t a_lastFrame);

		/** @brief Any thread. A producer lets go of a snapshot at the frame lane's next drain. */
		void LetGo(std::shared_ptr<const FrameSnapshot>&& a_snapshot);

		/** @brief Main thread, after the update's frame jobs. Drains the frame lane first. */
		void DrainEngine();

		/** @brief Main thread. What waits in the main thread's lanes. */
		std::string StatsLine();
	}

	/**
	 * @brief Keeps an engine object's address its own while a snapshot names it. The render side only compares it. Made, copied and let go on the main
	 * thread, or it is fatal.
	 */
	class EngineRef
	{
	public:
		EngineRef() = default;
		explicit EngineRef(RE::NiRefObject* a_object);
		EngineRef(const EngineRef& a_other);
		EngineRef(EngineRef&& a_other) noexcept :
			object(std::exchange(a_other.object, nullptr)) {}
		EngineRef& operator=(const EngineRef& a_other);
		EngineRef& operator=(EngineRef&& a_other) noexcept;
		~EngineRef();

		std::uintptr_t Key() const { return reinterpret_cast<std::uintptr_t>(object); }
		bool Names(const void* a_object) const { return object && a_object == object; }
		explicit operator bool() const { return object != nullptr; }
		bool operator==(const EngineRef& a_other) const { return object == a_other.object; }

	private:
		void Let();
		RE::NiRefObject* object = nullptr;
	};
}
