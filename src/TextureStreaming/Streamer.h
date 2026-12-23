#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

struct ID3D11ShaderResourceView;

/**
 * @brief Texture streaming's core: the game's file textures as shells with mip windows (docs/development/texture-streaming.md).
 *
 * The engine holds a shell: a texture and view with the file's description and no storage. A bind of the shell reads its window, an
 * ordinary texture holding mips [top, last]. Windows are built on background threads, through whatever scheduler the renderer installed,
 * which is how its graph gates its objects on them. One low-priority worker decides the windows from the demand the renderer gives it.
 * Nothing here knows about the renderer, and nothing here iterates objects or materials on a game thread.
 */
namespace TextureStreaming
{
	/** @brief Whether streaming is on: the menu feature, unless CS_DCLF_TEX_STREAM says otherwise, and not on VR. Read once, after the settings load: shells only exist from the first texture load on. */
	bool Enabled();

	/** @brief Whether new loads become shells: on, with a renderer to schedule their windows. */
	bool Active();

	/** @brief What the menu feature sets. A CS_DCLF_TEX_* switch that is set wins over its value here. */
	struct Settings
	{
		bool distance = true;          // estimates from distance
		bool feedback = true;          // shaders report the resolution their surfaces want
		float distanceScale = 1.0f;    // the distance estimate's sharpness: above 1 finer mips
		std::uint32_t baseSize = 128;  // the base window's largest side; read at the first texture load
		std::uint32_t rateMB = 256;    // upgrades started per second
		std::uint32_t budgetMB = 0;    // a limit on the process's memory use below the shared target (Vram/Target.h); 0 for none
		float visibleOffset = 1.0f;    // over the budget, what is on screen may step down this many mips; 0 loads what it asks for
	};

	/** @brief Any thread: applies from the worker's next tick. */
	void SetSettings(const Settings& a_settings);

	/** @brief Any thread: what applies now, switches included. */
	Settings GetSettings();

	/** @brief Whether every window is the full chain, made as the texture loads (CS_DCLF_TEX_STREAM_FULL=1): the baseline to compare with. */
	bool FullMode();

	/** @brief Hooks the game's DDS loader. Main thread, at plugin load. */
	void InstallGameHooks();

	using TextureId = std::uint64_t;

	/** @brief The streamed texture of a view, or 0 if a_view is not a shell. Any thread; only compares a_view's address. */
	TextureId IdOf(const ID3D11ShaderResourceView* a_view);

	/** @brief The shell's current window with a reference, or null. The caller releases it. Any thread; a_shell must be alive. */
	ID3D11ShaderResourceView* CurrentWindow(ID3D11ShaderResourceView* a_shell);

	/** @brief A window the render graph owns (CS_ORG_TEXTURE_STREAMING=1): read by index, kept alive by owner. */
	struct GraphWindow
	{
		std::uint32_t index = 0;            // its descriptor in ORG's resource heap: the whole chain
		std::shared_ptr<const void> owner;  // keeps the window, its descriptor and its memory
	};

	/**
	 * @brief CurrentWindow, with a_graph filled when the render graph owns that window (no owner in it otherwise). Read as one, so a window
	 * replaced meanwhile is not taken for a D3D11 one. The caller releases the view. Any thread; a_shell must be alive.
	 */
	ID3D11ShaderResourceView* CurrentWindow(ID3D11ShaderResourceView* a_shell, GraphWindow& a_graph);

	/**
	 * @brief Whether a_window (what CurrentWindow returned for a_shell) is a window the render graph owns, and if so its index. Any
	 * thread; a_shell must be alive. False for a D3D11 window, or one replaced since.
	 */
	bool GraphWindowOf(ID3D11ShaderResourceView* a_shell, const ID3D11ShaderResourceView* a_window, GraphWindow& a_out);

	/** @brief Whether a view needs nothing more to be drawn: not a shell, or it has its base window, or its load failed (TriesAgain). Any thread. */
	bool BaseReady(const ID3D11ShaderResourceView* a_view);

	/**
	 * @brief Whether a view is a shell whose window, if it has none, may still come: a failed load is tried again until it failed several
	 * times in a row. The window listener hears of the window that ends such a wait. Any thread.
	 */
	bool TriesAgain(const ID3D11ShaderResourceView* a_view);

	/** @brief Asks for a view's base window, once. Any thread, never blocks; nothing for a view that is not a shell. */
	void RequestBase(const ID3D11ShaderResourceView* a_view);

	/** @brief What FileTexel knows. */
	enum class TexelState : std::uint8_t
	{
		NotStreamed,  // not a shell, or its file could not be read: the view itself has mip 0, or nothing better comes
		Pending,      // asked for, a later call has it
		Ready
	};

	/**
	 * @brief The first texel of the last row of the file's mip 0, as a shader reads it, whatever window is there. Grass textures mark
	 * their layout in it, and a coarser mip holds an average instead. Any thread, never blocks: the worker reads it once per texture.
	 */
	TexelState FileTexel(const ID3D11ShaderResourceView* a_view, std::array<float, 4>& a_out);

	/**
	 * @brief A holder keeps this view's first import rather than follow swaps (tree LOD, the engine draw families): its texture stays at full resolution,
	 * from the first call on, and whether or not the full window is there already.
	 * @param a_holder A literal that names the code asking, for the reports, which show the first.
	 * @return whether the full window is there, or its load was given up; if not, it was asked for (again every second while it is missing, since the
	 * controller's later requests replace the ask), and the holder asks again later. A pinned texture's upgrade counts as on screen.
	 */
	bool PinFull(const ID3D11ShaderResourceView* a_view, const char* a_holder);

	/** @brief For a request's gate. The first revision of a texture's window is its base. */
	inline constexpr std::uint64_t kBaseRevision = 1;

	/** @brief The window to build at the base's top. */
	inline constexpr std::uint32_t kBaseTop = ~0u;

	/** @brief Builds a window: a blocking read and upload, for a background thread. a_top is limited to what the texture allows. */
	void BuildWindow(TextureId a_id, std::uint32_t a_top);

	/**
	 * @brief A window build that ends after its call: with graph windows (CS_ORG_TEXTURE_STREAMING=1, TextureStreaming/ORGWindows.h)
	 * the window is in place only once the render thread installed it (after the next Present). Whoever waits for the window gates on this
	 * rather than on the call, so no frame waits for it.
	 */
	class PendingWindow
	{
	public:
		virtual ~PendingWindow() = default;
		/** @brief Whether the window is in place, or the build gave up. Any thread. */
		virtual bool Done() const = 0;
		/** @brief a_wake runs once, when Done turns true: on the render thread, or at once on this thread if it already is. Any thread. */
		virtual void Subscribe(std::function<void()> a_wake) = 0;
	};

	/**
	 * @brief BuildWindow for a scheduled build: the file is read on this thread, and the window may be made later on the render thread.
	 * @return What to wait for, or null when the window is in place on return (built on D3D11, or the build failed).
	 */
	std::shared_ptr<PendingWindow> BuildWindowAsync(TextureId a_id, std::uint32_t a_top);

	/** @brief Where window builds run. Without one, the worker runs them itself, and new loads stay the engine's (FullMode aside). Empty to stop. */
	struct Scheduler
	{
		std::function<void(TextureId a_id, std::uint64_t a_revision, std::uint32_t a_top)> post;  // any thread, never blocks; later runs BuildWindowAsync
		std::function<void(TextureId a_id)> retire;                                               // the worker's: the texture is gone
	};
	void SetScheduler(Scheduler a_scheduler);

	/** @brief A shell's window changed, or its first one came after a failed load. a_shell is an identity: it may not be dereferenced. On the building thread, outside every lock here. */
	void SetWindowListener(std::function<void(const ID3D11ShaderResourceView* a_shell)> a_listener);

	/** @brief Where a demand comes from: what is on screen is the last to lose detail when VRAM is short. */
	enum class DemandKind : std::uint8_t
	{
		Distance,  // only by distance, whichever way the camera faces
		Visible    // on screen: shaders reported it, or it is in view and its shaders cannot report
	};

	/** @brief What a demand source reports to, on the worker's thread. A footprint is log2 of the UV one screen pixel covers (Policy.h). */
	class DemandSink
	{
	public:
		virtual ~DemandSink() = default;
		virtual void Note(const ID3D11ShaderResourceView* a_view, float a_footprintLog2, DemandKind a_kind) = 0;
	};
	/** @brief Called on each tick on the worker's thread: reports the current demand. It may keep nothing from a_sink. */
	void SetDemandSource(std::function<void(DemandSink& a_sink)> a_source);

	/** @brief For the reports: the materials feedback reported on since the last tick, and how many of those asked finer than the estimate. */
	void NoteFeedback(std::uint64_t a_reported, std::uint64_t a_finer);

	/** @brief Counts each change of worldspace the worker has seen. A demand source drops what it remembers of the last place when this moves. */
	std::uint64_t WorldChanges();

	/** @brief For a report: a streamed view's file, and its resident and wanted tops. False if a_view is not a shell. Any thread. */
	bool Describe(const ID3D11ShaderResourceView* a_view, std::string& a_path, std::uint32_t& a_residentTop, std::uint32_t& a_wantedTop);

	/**
	 * @brief For a report: what a streamed view has loaded, what its window is, and how its last build and last failed load ended. Empty if
	 * a_view is not a shell. Any thread that holds a_view.
	 */
	std::string DescribeState(ID3D11ShaderResourceView* a_view);

	/**
	 * @brief For a report: the worker writes every streamed texture's state to a_path on its next tick, one tab-separated line each, then
	 * calls a_done with their count on its thread. Any thread. False when nothing streams this session: nothing is written or called.
	 * @param a_report A literal: the memory report (Report.h) goes to the log too, before a_done, as written for this. Null: it does not.
	 */
	bool RequestDump(std::filesystem::path a_path, std::function<void(std::size_t a_textures)> a_done = {}, const char* a_report = nullptr);

	/** @brief A test's override: every window at this top (clamped per texture), or negative for the policy's choice. */
	void ForceTop(int a_top);

	/** @brief Totals for the reports. */
	struct Stats
	{
		std::uint64_t textures = 0;       // live shells
		std::uint64_t withWindow = 0;     // of which have a window
		std::uint64_t residentBytes = 0;  // the windows' bytes
		std::uint64_t wantedBytes = 0;    // what the worker last wanted of them
		std::uint64_t fullBytes = 0;      // what the shells would take in full
		std::uint64_t windowsBuilt = 0;
		std::uint64_t upgrades = 0, downgrades = 0, pressureDowngrades = 0;  // what the worker asked for
		std::uint64_t bytesRead = 0;
		std::uint64_t loadFailures = 0;
		std::uint64_t safetyNetLoads = 0;  // base windows a bind had to wait for
		std::uint64_t storageFills = 0;    // shells something needed the storage of
		std::uint64_t passedThrough = 0;   // loads left to the engine
		std::uint64_t engineFailures = 0;  // of which the engine's load failed
		std::uint64_t noted = 0;           // demand notes the last tick took
		std::uint64_t pinned = 0;
		std::uint64_t nativeFull = 0;                                                           // textures full because native draws read them
		std::uint64_t feedbackReported = 0, feedbackFiner = 0;                                  // since the start
		std::uint64_t baseBuilds = 0, baseReadMicroseconds = 0, baseCreateMicroseconds = 0;     // the first window of each texture
		std::uint64_t otherBuilds = 0, otherReadMicroseconds = 0, otherCreateMicroseconds = 0;  // later ones
		std::uint64_t graphWindows = 0, graphInstallFrames = 0;                                 // windows the render graph made, and the frames that installed them

		// The budget's controller, from its last tick. All zero until it has measured.
		std::uint64_t cardBytes = 0;          // the card's own VRAM
		std::uint64_t driverBudgetBytes = 0;  // what the driver offers this process of it
		std::uint64_t budgetBytes = 0;        // the budget the target is a share of: the driver's, or a test's
		std::uint64_t targetBytes = 0;        // the shared target (Vram/Target.h), or the setting's own limit where that is lower
		std::uint64_t usedBytes = 0;          // DXVK's memory wherever it lies, and the rest of the process's VRAM, free space in memory blocks included
		std::uint64_t overflowBytes = 0;      // of which in system memory
		std::uint64_t otherBytes = 0;         // of which not windows, smoothed
		std::uint64_t outsideBytes = 0;       // of the rest, what is not DXVK's: ORG, the swap chain, the driver
		std::uint64_t allowanceBytes = 0;     // what the windows are fitted to
		std::uint64_t visibleBytes = 0;       // of the wanted bytes, what is on screen asked for
		float distancePullback = 0.0f;        // in mips
		float visiblePullback = 0.0f;
		std::uint64_t behind = 0;  // textures on screen whose window is coarser than the one asked for
	};
	Stats GetStats();

	/** @brief Any thread, lock-free. The base windows (each texture's first) built since the start. */
	std::uint64_t BaseWindowsBuilt();
}
