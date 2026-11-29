#pragma once

#include <cstdint>
#include <string>
#include <string_view>

/**
* @brief The stall probe (CS_STALL_PROBE=1): times each game update and its parts, and each Present, so a test run can tell what
* stalls the game thread and how stale the drawn frame is. Off by default; with the switch off every call returns at once.
*
* The engine's parts are timed call sites in Main::Update, TES's grid update and the serving thread's frame jobs (EngineZones'
* stubs, AE 1.6.1170 only). CS's parts are scopes in its game half. Each update's times go to one record when Main::Update returns
* (serving-thread jobs joined at WaitForFrameJobs land in the update that joined them). Each Present adds a render record. At exit
* the records go to stall-updates.csv and stall-renders.csv in the run folder (the log folder outside a test run), with a summary
* in the log and the status report ("stall"). tools/cs-test/stall.py reads them.
*
* The latency chain (rel-latency.md): each render record also carries the drawn snapshot's input poll (the one its
* Main::UpdatePlayer consumed), that call, its camera capture and angles, the render's adoption, camera and record marks and the
* newest published snapshot at its camera and Present. The "look" test command's steps go to stall-looks.csv.
*/
namespace StallProbe
{
	/** @brief Whether CS_STALL_PROBE=1. Any thread. */
	bool On() noexcept;

	/** @brief CS's own parts of a game update, timed on the game thread. */
	enum class CsPart : std::uint8_t
	{
		Capture,   // the snapshot's build at Main::DrawFrame's call
		GameFrame, // native: CS's game frame for a routed update (the game half)
		PaceWait,  // native: the update-rate cap's wait
		MainTick,  // CS's callbacks after the frame-job wait (retire queue, game-thread tasks)
		kCount
	};

	/** @brief Times a CS part from construction to destruction. Game thread. */
	class Scope
	{
	public:
		explicit Scope(CsPart a_part) noexcept;
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		std::int64_t start = 0;
		CsPart part;
	};

	/** @brief The parts of a native render half, timed on the thread that renders it. */
	enum class RenderPart : std::uint8_t
	{
		Park,	   // the render thread parked by a producer
		Reflex,	 // Reflex's sleep before the adoption
		Adopt,	  // CS's frame start: claim, adoption, revision installs, OnBegin
		Begin,	  // Renderer::Begin's body, the face tint bakes
		Record,	 // the scene's record
		Pace,	   // the present's pacing wait for the GPU
		Interface,  // the interface replay or draw
		End,		// Renderer::End up to the Present
		kCount
	};

	/**
	* @brief Times a render part from construction to destruction. The Present's record takes the time of the parts still open (End's
	* up to the Present), so each render record holds its own render's parts. The thread that renders.
	*/
	class RenderScope
	{
	public:
		explicit RenderScope(RenderPart a_part) noexcept;
		~RenderScope();
		RenderScope(const RenderScope&) = delete;
		RenderScope& operator=(const RenderScope&) = delete;

	private:
		bool on;
		RenderPart part;
	};

	/**
	* @brief Logs a step of CS's game half that took 8 ms or more, by name, or by its function's address in the plugin (a_fn) for
	* the steps a list runs (the snapshot's feature captures). Steps of a_minUs (4 ms) or more also go to their update's record
	* (cs_slow). Game thread.
	*/
	class SlowScope
	{
	public:
		explicit SlowScope(const char* a_what, const void* a_fn = nullptr, std::uint32_t a_minUs = 4000) noexcept;
		~SlowScope();
		SlowScope(const SlowScope&) = delete;
		SlowScope& operator=(const SlowScope&) = delete;

	private:
		std::int64_t start = 0;
		const char* what;
		const void* fn;
		std::uint32_t minUs;
	};

	/** @brief Adds a_text to this update's record (cs_slow), as a step. Game thread; does nothing with the switch off. */
	void NoteSlow(std::string_view a_text);

	/**
	* @brief EngineZones' timed sites and frame jobs: one slot each, numbered at install. a_name lives as long as the process. A counted
	* slot also gets its calls per update (a per-cell part).
	*/
	void NameSlot(std::uint32_t a_slot, const char* a_name, bool a_counted) noexcept;

	/** @brief Any thread: a timed site's call took a_ticks (QPC ticks). */
	void SiteTime(std::uint32_t a_slot, std::int64_t a_ticks) noexcept;

	/** @brief Main thread: Main::Update returned at a_end after a_ticks. Closes the update's record. */
	void UpdateEnd(std::int64_t a_end, std::int64_t a_ticks) noexcept;

	/** @brief A test step's mark (the "mark" command): the next update's record carries a_name (its mark column). Any thread. */
	void Mark(const std::string& a_name);

	/** @brief The thread that presented, right after each Present: a render record. */
	void OnPresent() noexcept;

	/**
	* @brief The serving thread's input poll (CS's dispatch hook in BSInputDeviceManager::PollInputDevices): the devices were just
	* read. The next Main::UpdatePlayer turns this poll into the player's angle and camera. Any thread.
	*/
	void OnInputPoll() noexcept;

	/**
	* @brief Game thread, right after a game update's camera capture: the latency chain of snapshot a_snapshot (the poll its
	* Main::UpdatePlayer consumed, that call's start and end, the capture) and the drawn camera's yaw and pitch in radians.
	*/
	void OnCapture(std::uint64_t a_snapshot, float a_yaw, float a_pitch) noexcept;

	/** @brief Game thread, at a snapshot's publish: its publish time (steady_clock, ns), the newest published from now on. */
	void OnPublish(std::int64_t a_publishedNs) noexcept;

	/** @brief The points of a native render the latency chain marks, on the thread that renders. */
	enum class RenderMark : std::uint8_t
	{
		Adopted,   // CS's frame start adopted the snapshot (or kept it: a repeat)
		Camera,    // the frame camera's per-frame block was built (FrameCamera::BeginRender)
		Recorded,  // the scene's record ended, before the present's pacing
		kCount
	};

	/** @brief The thread that renders: a_mark happened now. The Camera mark also notes the newest published snapshot. */
	void MarkRender(RenderMark a_mark) noexcept;

	/** @brief The thread that renders: the camera this render draws (late look may have turned the snapshot's). */
	void OnDrawnCamera(float a_yaw, float a_pitch) noexcept;

	/** @brief The "look" test command's step: a_counts mouse counts went into the poll now. Any thread. */
	void OnLookStep(std::int32_t a_counts, std::int32_t a_countsY = 0) noexcept;

	/** @brief The engine points the look hops (rel-enginelat.md) mark. */
	enum class LookHop : std::uint8_t
	{
		Poll,         // the input poll's dispatch ended (look vector x)
		AgentIn,      // MovementHandlerAgentPlayerControls read the look vector (its x)
		AgentOut,     // the agent wrote the player's rotation speed (that speed)
		DeltaIn,      // the player's BSTransformDeltaEvent sink started (the delta's yaw input is not read)
		DeltaOut,     // the sink ended
		PlayerIn,     // PlayerCharacter::Update started (frame delta)
		PlayerOut,    // PlayerCharacter::Update ended
		CameraState,  // the third- or first-person camera state's Update started (1 third, 2 first)
		Capture,      // CS captured the update's camera (camera yaw)
		CameraOut,    // the camera state's Update ended (third person: currentYaw, and the collision blend as the second value)
		SampleIn,     // DCLF's sampling job for a ticket started (the ticket's snapshot as the id)
		SampleOut,    // that job ended: the rows it read are the ticket's
		DrawIn,       // an unrouted Main::DrawFrame started (the engine draws there in plain D3D11)
		DrawOut,      // it ended
		UpdateEnd,    // Main::Update returned (the frame jobs are joined)
		JobEnd,       // a timed frame job ended, on its thread (its slot as the value)
		PlayerMoved,  // the Non render-safe AI job updated the player's third-person 3D (AE 40522): the drawn body moves here
		Stage,        // a render stage event 5-9 was set (its number as the value): 6 after the world view, 7 after the first-person view
		Barrier,      // the render-safe barrier fired (Scheduling::EngineJobs; its round as the value), on the host thread that ran list 4's last entry before it
		GroupIn,      // the update's copy group started: its members may read the engine from here (the snapshot as the id)
		GroupOut,     // the copy group's last member ended and its completion ran (the snapshot as the id)
		kCount
	};

	/**
	* @brief Diagnostic: hooks the engine points LookHop names (AE and SE, not VR). Each logs its time, thread, the player's yaw
	* (data.angle.z), the world camera's yaw and up to two values to stall-hops.csv. Only with the stall probe on.
	*/
	void InstallLookHops();

	/**
	* @brief Logs one look hop with the world camera's yaw, and the positions the movement table needs (the player's data.location,
	* third-person root, root bone and character controller, and the world camera): stall-moves.csv. a_id names a snapshot when the
	* hop belongs to one. Records the pitches too. Any thread.
	*/
	void OnLookHop(LookHop a_hop, float a_value, float a_value2 = 0.0f, std::uint64_t a_id = 0) noexcept;

	/** @brief QueryPerformanceCounter. */
	std::int64_t Now() noexcept;

	/** @brief The most timed sites and jobs EngineZones may number. */
	inline constexpr std::uint32_t kMaxSlots = 160;
}
