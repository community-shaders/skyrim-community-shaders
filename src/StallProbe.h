#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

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
* The latency chain: each render record also carries the drawn snapshot's input poll (the one its
* Main::UpdatePlayer consumed), that call, its camera capture and angles, the render's adoption, camera and record marks and the
* newest published snapshot at its camera and Present. The "look" test command's steps go to stall-looks.csv.
*
* Release builds (CS_RELEASE_PROFILE) compile the probe out: the definitions at the end of this file do nothing, and the clocks stay.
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

	/** @brief A frame-anchor segment switched to a new recording (Driver::NoteSwitch). Any thread. */
	void OnStageSwitch() noexcept;

	/**
	* @brief The serving thread's input poll (CS's dispatch hook in BSInputDeviceManager::PollInputDevices): the devices were just
	* read. The next Main::UpdatePlayer turns this poll into the player's angle and camera. Any thread.
	*/
	void OnInputPoll() noexcept;

	/**
	* @brief Game thread, right after a game update's camera capture: the latency chain of snapshot a_snapshot (the poll its
	* Main::UpdatePlayer consumed, that call's start and end, the capture) and the captured camera's rotation.
	*/
	void OnCapture(std::uint64_t a_snapshot, const RE::NiMatrix3& a_rotation) noexcept;

	/** @brief Game thread, at a snapshot's publish: its publish time (steady_clock, ns), the newest published from now on. */
	void OnPublish(std::int64_t a_publishedNs) noexcept;

	/** @brief What one frame boundary's relocation commit cost, in microseconds, and the moves it queued and switched. */
	struct RelocationCommit
	{
		float sealUs = 0.0f;  // the host's whole frame boundary, the commit included
		float commitUs = 0.0f, pollUs = 0.0f, waitUs = 0.0f, queueUs = 0.0f, switchUs = 0.0f;
		float submitUs = 0.0f;  // a batch's submission on the submitting thread, where that is another one
		std::uint32_t queued = 0, switched = 0, waits = 0;
	};

	/** @brief The thread that renders, after the frame's seal: the next Present's record takes it (stall-renders.csv's reloc columns). */
	void OnRelocations(const RelocationCommit& a_commit) noexcept;

	/** @brief The thread that submits: its time goes to stall-renders.csv's submit_cpu_us. */
	void OnSubmitThread() noexcept;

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

	/** @brief The thread that renders: the camera this render draws (late look may have turned the snapshot's), and its eye. */
	void OnDrawnCamera(const RE::NiMatrix3& a_rotation, const RE::NiPoint3& a_position) noexcept;

	/**
	* @brief The thread that renders: the presentation clock's blend factors this render drew with: a_main for the main-pass sources (player, camera position), a_lane for the lane's. Each in [0, 1], 1 = the newest
	* sample. Not called while nothing blends: the columns stay blank.
	*/
	void OnPresentationAlpha(float a_main, float a_lane) noexcept;

	/** @brief The rows the measurement watches in each render's drawn rows (stall-renders.csv's player_* and npc_* columns). */
	enum class WatchedRow : std::uint8_t
	{
		Player,
		Npc,
		PlayerPhysics,  // the player's skin whose bones HDT-SMP moved (OnPhysicsSkin)
		NpcPhysics,     // the watched NPC's
		kCount
	};

	/** @brief The "watch" test command: the NPC whose drawn row the renders record, by form id (0 for none). Any thread. */
	void SetWatchedNpc(std::uint32_t a_formID) noexcept;

	/** @brief The watched NPC's form id (0 for none). Any thread. */
	std::uint32_t WatchedNpc() noexcept;

	/**
	* @brief Points on the watched actors each render records beside their bodies: a light the
	* actor carries and the centre of its grass collision bodies, each as drawn and as its newest sample. Then third person's
	* camera: the pivot the drawn camera orbits, and the newest snapshot's pivot and eye.
	*/
	enum class WatchedPoint : std::uint8_t
	{
		PlayerLight,
		PlayerLightNewest,
		NpcLight,
		NpcLightNewest,
		PlayerGrass,
		PlayerGrassNewest,
		NpcGrass,
		NpcGrassNewest,
		CameraPivot,
		CameraPivotNewest,
		CameraEyeNewest,
		kCount
	};

	/** @brief The thread that renders: a_point this render (stall-renders.csv's point columns). */
	void OnDrawnPoint(WatchedPoint a_point, const RE::NiPoint3& a_position) noexcept;

	/**
	* @brief DCLF's sampling job, with the stall probe on: a skinned geometry of actor a_formID sampled with its palette block at
	* a_boneOffset (a_boneRows rows). The player's (0x14) and the watched NPC's geometry with the most bones names the block each render's
	* drawn body is read from. Any thread.
	*/
	void OnActorPalette(std::uint32_t a_formID, const void* a_geometry, std::uint32_t a_boneOffset, std::uint32_t a_boneRows) noexcept;

	/**
	* @brief Main thread, at the capture's HDT-SMP republish, with the stall probe on: a_geometry is a skin of actor a_formID whose bones
	* HDT-SMP moved after the actor's own publish. For the player and the watched NPC, OnActorPalette then names its block for
	* WatchedRow::PlayerPhysics or NpcPhysics.
	*/
	void OnPhysicsSkin(std::uint32_t a_formID, const void* a_geometry) noexcept;

	/**
	* @brief One render's draw of the watched texture transform (stall-texture.csv): the first animated entry DCLF's texture transforms
	* lerped. Times are lane source seconds: the render's presentation time, its pair's and the newest read's.
	*/
	struct TextureWatch
	{
		std::int64_t ns = 0;  // steady ns at the upload
		double present = 0.0, fromTime = 0.0, toTime = 0.0, newestTime = 0.0;
		float alpha = 1.0f;
		float u = 0.0f, v = 0.0f, newestU = 0.0f, newestV = 0.0f;  // the drawn offset and the newest read's
		bool blend = false;                                       // the render lerped a pair
		bool jump = false;                                        // the pair's step was too large to lerp
		std::uintptr_t key = 0;                                   // the entry's material, a key
		std::uint32_t jumps = 0, lerps = 0;                       // the render's entries whose pair jumped, and those lerped
	};

	/** @brief DCLF's texture transforms upload, with the stall probe on: one render's draw of the watched entry. Any thread. */
	void OnTextureWatch(const TextureWatch& a_watch) noexcept;

	/** @brief Every palette block (bone offset, rows) of the player's skins sampled in the last second. Any thread. */
	std::vector<std::pair<std::uint32_t, std::uint32_t>> PlayerBlocks() noexcept;
	/** @brief The palette block (bone offset, rows) OnActorPalette named for a_row; rows 0 for none. Any thread. */
	std::pair<std::uint32_t, std::uint32_t> WatchedBlock(WatchedRow a_row) noexcept;

	/** @brief The thread that renders, at DCLF's frame values Kick: the upload job a_seq makes this render's rows. */
	void OnValuesKick(std::uint64_t a_seq) noexcept;

	/**
	* @brief DCLF's upload job a_seq, once its drawn rows are final: the watched bodies' positions, and their headings in radians as
	* drawn and in their newest blend samples (a_have false for a body with no block). The report joins them to the render that
	* kicked a_seq. Any thread.
	*/
	void OnDrawnRows(std::uint64_t a_seq, const std::array<RE::NiPoint3, static_cast<std::size_t>(WatchedRow::kCount)>& a_at,
		const std::array<float, static_cast<std::size_t>(WatchedRow::kCount)>& a_heading,
		const std::array<float, static_cast<std::size_t>(WatchedRow::kCount)>& a_newestHeading,
		const std::array<bool, static_cast<std::size_t>(WatchedRow::kCount)>& a_have) noexcept;

	/** @brief The "look" test command's step: a_counts mouse counts went into the poll now. Any thread. */
	void OnLookStep(std::int32_t a_counts, std::int32_t a_countsY = 0) noexcept;

	/** @brief The engine points the look hops mark. */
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

	/** @brief The copy group's parts: what the time from the render-safe barrier to the seal is made of. */
	enum class GroupPart : std::uint8_t
	{
		Open,              // the update's group opened (value: the barrier round it waits for, 0 for none; value2: the group's id)
		Barrier,           // the render-safe barrier fired (value: its round); id 0
		Start,             // the group started (value: 1 at the barrier, 0 at once; value2: its members then)
		Seal,              // the update's game-side end sealed it
		End,               // its completion: begin to end is the release of the engine (value2: its members)
		Member,            // a Submit member's job, name set (value: dispatch to start, us)
		Kick,              // FrameValues::KickSample on the main thread
		SampleJob,         // the sampling job from its dispatch to its end (value: dispatch to start, us)
		SampleTurn,        // the job's wait for its chain turn
		SampleBegin,       // the sampled builds and MarkDue
		SampleList,        // listing the items (value: items, value2: items with a palette)
		SampleRootViews,   // roots marked and the root views applied
		SampleItems,       // the items' parallel loop (value: chunks, value2: chunks run by other threads)
		SampleItemsWork,   // that loop's chunks: end - begin is their summed time, the cycles their summed CPU (value: chunks)
		SampleRoots,       // the roots' loop (value: due roots)
		SampleMark,        // the sampled rows marked
		SampleShading,     // the shading rows (value: items)
		SampleRegistered,  // the registered game-side pools
		SamplePalettes,    // the items loop's palettes, summed: begin is the engine's palette update, end - begin the copy (value: rows, value2: copy us)
		KickStep,          // a step of the kick (value: 0 frame start of the registered pools, 1 plans and job, 2 registered kicks, 3 palette kicks, 4 dispatch; 100 one pool's frame start, named)
		kCount
	};

	/**
	* @brief Records one copy-group part for stall-group.csv: steady-clock times (ClockNs), a snapshot id, two values, a name for
	* members and the part's CPU cycles on its thread (ThreadCycles at both ends; -1 for none). Any thread. Only with the stall probe on.
	*/
	void OnGroupPart(GroupPart a_part, std::int64_t a_beginNs, std::int64_t a_endNs, std::uint64_t a_id, std::uint32_t a_value = 0, std::uint32_t a_value2 = 0,
		const char* a_name = nullptr, std::int64_t a_cycles = -1) noexcept;

	/** @brief The steps of a frame values upload job, in the order they run. */
	enum class ValuesStep : std::uint8_t
	{
		Turn,       // the wait for its turn on the chain
		Open,       // the versions confirmed and the drawn builds opened
		Apply,      // the staged tickets applied
		Still,      // the late rows marked and the still rows drawn
		BlendRows,  // the presentation blend: the placement rows
		Blend,      // the palette blocks and the billboards' turns
		Billboards, // the rows under billboards turned
		Held,       // the held class blocks expanded, once the culls started
		Probe,      // the diagnostics' own measurements
		Live,       // the live sphere columns
		Forward,    // the forward sort's rows
		Spheres,    // the snapshot's sphere tables
		Pools,      // the render-side row sets
		Late,       // the late poses' rows
		Gather,     // the runs each version lacks
		Write,      // the runs copied into staging
		Publish,    // the cull frame settled, the signal and the shared views
		kCount
	};

	/** @brief The render-side row sets whose samples a job times one by one. */
	inline constexpr std::size_t kValuesPools = 4;

	/** @brief One frame values upload job: its times (ClockNs), its steps and what it handled. */
	struct ValuesJob
	{
		std::uint64_t seq = 0;
		std::int64_t kickNs = 0, dispatchNs = 0, startNs = 0, endNs = 0;
		std::int64_t cycles = 0;  // of its thread (ThreadCycles)
		std::array<std::int64_t, static_cast<std::size_t>(ValuesStep::kCount)> stepNs{};
		std::array<std::int64_t, kValuesPools> poolNs{};  // the first render-side row sets, in the order they are sampled
		std::uint32_t tickets = 0, stagedRows = 0, stagedPaletteRows = 0;    // applied
		std::uint32_t blendRows = 0, blendBlocks = 0, blendPaletteRows = 0;  // blended
		std::uint32_t copiedKb = 0;                                          // arrays copied whole because a view held them
		std::uint32_t runs = 0, sentKb = 0;
		std::uint32_t cpu = 0;  // the logical processor it ended on
	};

	/** @brief Records one upload job for stall-values.csv. The chain's jobs only, one at a time. Only with the stall probe on. */
	void OnValuesJob(const ValuesJob& a_job) noexcept;
	/** @brief Names ValuesJob::poolNs's entry a_index. a_name lives as long as the process. The chain's jobs only. */
	void NameValuesPool(std::size_t a_index, const char* a_name) noexcept;

	/** @brief The render's wait for the previous present to be submitted (CS.Native.PresentPace). The thread that renders. */
	void OnQueuedPresentWait(std::int64_t a_ns) noexcept;

	/** @brief steady_clock in nanoseconds. */
	std::int64_t ClockNs() noexcept;

	/** @brief The calling thread's CPU cycles (QueryThreadCycleTime). The report turns them into time. */
	std::int64_t ThreadCycles() noexcept;

	/** @brief Times one part on this thread when the stall probe is on and a_id is not 0. */
	class GroupPartScope
	{
	public:
		GroupPartScope(GroupPart a_part, std::uint64_t a_id) noexcept;
		~GroupPartScope();
		GroupPartScope(const GroupPartScope&) = delete;
		GroupPartScope& operator=(const GroupPartScope&) = delete;
		void Values(std::uint32_t a_value, std::uint32_t a_value2 = 0) noexcept
		{
			value = a_value;
			value2 = a_value2;
		}

	private:
		GroupPart part;
		std::uint64_t id;
		std::int64_t begin = 0, cycles = 0;
		std::uint32_t value = 0, value2 = 0;
	};

	/** @brief QueryPerformanceCounter. */
	std::int64_t Now() noexcept;

	/** @brief The most timed sites and jobs EngineZones may number. */
	inline constexpr std::uint32_t kMaxSlots = 160;
}

#if defined(CS_RELEASE_PROFILE)
namespace StallProbe
{
	inline bool On() noexcept { return false; }
	inline Scope::Scope(CsPart a_part) noexcept : part(a_part) {}
	inline Scope::~Scope() = default;
	inline RenderScope::RenderScope(RenderPart a_part) noexcept : on(false), part(a_part) {}
	inline RenderScope::~RenderScope() = default;
	inline SlowScope::SlowScope(const char* a_what, const void* a_fn, std::uint32_t a_minUs) noexcept : what(a_what), fn(a_fn), minUs(a_minUs) {}
	inline SlowScope::~SlowScope() = default;
	inline void NoteSlow(std::string_view) {}
	inline void NameSlot(std::uint32_t, const char*, bool) noexcept {}
	inline void SiteTime(std::uint32_t, std::int64_t) noexcept {}
	inline void UpdateEnd(std::int64_t, std::int64_t) noexcept {}
	inline void Mark(const std::string&) {}
	inline void OnPresent() noexcept {}
	inline void OnStageSwitch() noexcept {}
	inline void OnRelocations(const RelocationCommit&) noexcept {}
	inline void OnSubmitThread() noexcept {}
	inline void OnInputPoll() noexcept {}
	inline void OnCapture(std::uint64_t, const RE::NiMatrix3&) noexcept {}
	inline void OnPublish(std::int64_t) noexcept {}
	inline void MarkRender(RenderMark) noexcept {}
	inline void OnDrawnCamera(const RE::NiMatrix3&, const RE::NiPoint3&) noexcept {}
	inline void OnPresentationAlpha(float, float) noexcept {}
	inline void SetWatchedNpc(std::uint32_t) noexcept {}
	inline std::uint32_t WatchedNpc() noexcept { return 0; }
	inline void OnDrawnPoint(WatchedPoint, const RE::NiPoint3&) noexcept {}
	inline void OnActorPalette(std::uint32_t, const void*, std::uint32_t, std::uint32_t) noexcept {}
	inline void OnPhysicsSkin(std::uint32_t, const void*) noexcept {}
	inline void OnTextureWatch(const TextureWatch&) noexcept {}
	inline std::pair<std::uint32_t, std::uint32_t> WatchedBlock(WatchedRow) noexcept { return {}; }
	inline std::vector<std::pair<std::uint32_t, std::uint32_t>> PlayerBlocks() noexcept { return {}; }
	inline void OnValuesKick(std::uint64_t) noexcept {}
	inline void OnDrawnRows(std::uint64_t, const std::array<RE::NiPoint3, static_cast<std::size_t>(WatchedRow::kCount)>&,
		const std::array<float, static_cast<std::size_t>(WatchedRow::kCount)>&, const std::array<float, static_cast<std::size_t>(WatchedRow::kCount)>&,
		const std::array<bool, static_cast<std::size_t>(WatchedRow::kCount)>&) noexcept {}
	inline void OnValuesJob(const ValuesJob&) noexcept {}
	inline void NameValuesPool(std::size_t, const char*) noexcept {}
	inline void OnQueuedPresentWait(std::int64_t) noexcept {}
	inline void OnLookStep(std::int32_t, std::int32_t) noexcept {}
	inline void InstallLookHops() {}
	inline void OnLookHop(LookHop, float, float, std::uint64_t) noexcept {}
	inline void OnGroupPart(GroupPart, std::int64_t, std::int64_t, std::uint64_t, std::uint32_t, std::uint32_t, const char*, std::int64_t) noexcept {}
	inline std::int64_t ClockNs() noexcept
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
	inline std::int64_t ThreadCycles() noexcept
	{
		ULONG64 cycles = 0;
		::QueryThreadCycleTime(::GetCurrentThread(), &cycles);
		return static_cast<std::int64_t>(cycles);
	}
	inline GroupPartScope::GroupPartScope(GroupPart a_part, std::uint64_t) noexcept : part(a_part), id(0) {}
	inline GroupPartScope::~GroupPartScope() = default;
	inline std::int64_t Now() noexcept
	{
		LARGE_INTEGER t{};
		::QueryPerformanceCounter(&t);
		return t.QuadPart;
	}
}
#endif
