#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

struct D3D11_SHADER_RESOURCE_VIEW_DESC;
struct ID3D11Resource;
struct ID3D11ShaderResourceView;

/**
 * @brief The game's file textures as shells with mip windows.
 *
 * The engine holds a shell, a texture and view with the file's description and no storage. A bind of it reads its window, a texture holding
 * mips [top, last]. The renderer's scheduler builds windows on background threads, and a low-priority worker decides them from the demand the
 * renderer gives it. Nothing here iterates objects or materials on a game thread.
 */
namespace TextureStreaming
{
	/** @brief The menu feature, unless CS_DCLF_TEX_STREAM says otherwise. Read once, since shells exist from the first texture load on. */
	bool Enabled();

	/** @brief Whether new loads become shells, which needs a renderer to schedule their windows. */
	bool Active();

	struct Settings
	{
		bool distance = true;          // estimates from distance
		bool feedback = true;          // shaders report the resolution they want
		float distanceScale = 1.0f;    // above 1 finer mips
		std::uint32_t baseSize = 128;  // the base window's largest side, read at the first texture load
		std::uint32_t rateMB = 256;    // upgrades started per second
		std::uint32_t budgetMB = 0;    // a limit below the shared target (Vram/Target.h), or 0
		float visibleOffset = 1.0f;    // over the budget, what is on screen may step down this many mips
	};

	/** @brief Applies from the worker's next tick. Any thread. */
	void SetSettings(const Settings& a_settings);

	/** @brief Any thread. */
	Settings GetSettings();

	/** @brief The DDS loader's hook asks for a file as a shell. Null leaves it to the engine. a_plain: none of the loader's extra arguments. Loader threads. */
	RE::BSGraphics::Texture* LoadShell(RE::NiBinaryStream* a_stream, void* a_header, const std::string& a_name, bool a_plain);

	/** @brief After LoadShell gave null. a_texture is null if the engine made none. Loader threads. */
	void EngineLoaded(const std::string& a_name, HRESULT a_result, RE::BSGraphics::Texture* a_texture);

	using TextureId = std::uint64_t;

	/** @brief 0 if a_view is not a shell. It only compares the address. Any thread. */
	TextureId IdOf(const ID3D11ShaderResourceView* a_view);

	/** @brief A shell's window, or neither: read by index, kept alive by owner, whose address tells it from every other window that lives. */
	struct GraphWindow
	{
		std::uint32_t index = 0;  // of the whole chain's descriptor in ORG's resource heap
		std::shared_ptr<const void> owner;
	};
	/** @brief Without an owner if a_shell has no window yet or is no shell. It only compares the address. Any thread. */
	GraphWindow CurrentWindow(const ID3D11ShaderResourceView* a_shell);

	/**
	 * @brief Whether a_texture is a shell's, for another plugin that makes a view of it. a_out gets the shell's own view, which streams, with a
	 * reference, or null when a_desc is no view D3D11 allows of the texture. a_exact is false when a_desc asks for some mips or a related format:
	 * the windows only have the whole chain, so the plugin gets that. Any thread.
	 */
	bool ShellViewOf(const ID3D11Resource* a_texture, const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc, ID3D11ShaderResourceView** a_out, bool& a_exact);

	/** @brief False only for a shell that still waits for its base window. A failed load ends the wait too (TriesAgain). Any thread. */
	bool BaseReady(const ID3D11ShaderResourceView* a_view);

	/**
	 * @brief Whether a missing window is worth waiting for. False once the file counts as broken. That is still tried now and then, and the window
	 * listener hears of a window that comes after all. Any thread.
	 */
	bool TriesAgain(const ID3D11ShaderResourceView* a_view);

	/** @brief Asks for a shell's base window, once. Never blocks. Any thread. */
	void RequestBase(const ID3D11ShaderResourceView* a_view);

	enum class TexelState : std::uint8_t
	{
		NotStreamed,  // not a shell, or its file could not be read
		Pending,
		Ready
	};

	/**
	 * @brief The first texel of the last row of the file's mip 0, whatever window is there. Grass textures mark their layout in it, and a coarser
	 * mip holds an average instead. A job reads it once per texture. Never blocks. Any thread.
	 */
	TexelState FileTexel(const ID3D11ShaderResourceView* a_view, std::array<float, 4>& a_out);

	/**
	 * @brief For a holder that keeps this view's first import rather than follow swaps: the texture stays at full resolution from the first call on.
	 * @param a_holder A literal that names the code asking, for the reports.
	 * @return Whether the full window is there, or its load has failed too often to wait for. If not, it was asked for: ask again later.
	 */
	bool PinFull(const ID3D11ShaderResourceView* a_view, const char* a_holder);

	/** @brief A window that is installed once its mips are uploaded. Whoever waits for the window gates on this, so no frame waits for it. */
	class PendingWindow
	{
	public:
		virtual ~PendingWindow() = default;
		/** @brief Also true when the build gave up. Any thread. */
		virtual bool Done() const = 0;
		/** @brief a_wake runs once, on the installing thread when Done turns true, or at once on this thread if it is. Any thread. */
		virtual void Subscribe(std::function<void()> a_wake) = 0;
	};

	/**
	 * @brief A blocking read and upload, for a background thread: the texture's base if it has no window, else the window it wants by now. Null
	 * when nothing was built.
	 */
	std::shared_ptr<PendingWindow> BuildWindowAsync(TextureId a_id);

	/** @brief Where a texture's first window is built, which others are gated on. Without one, new loads stay the engine's. */
	struct Scheduler
	{
		std::function<void(TextureId a_id)> post;    // once a texture: later runs BuildWindowAsync. Any thread, never blocks
		std::function<void(TextureId a_id)> retire;  // on the worker
	};
	/** @brief Once, on the main thread at plugin load. */
	void SetScheduler(Scheduler a_scheduler);

	/**
	 * @brief A shell's window changed or came after a failed load, or a shell without one was given up (TriesAgain). a_shell is an identity. On the
	 * building thread, outside every lock here.
	 */
	void SetWindowListener(std::function<void(const ID3D11ShaderResourceView* a_shell)> a_listener);

	/** @brief What is on screen is the last to lose detail when VRAM is short. */
	enum class DemandKind : std::uint8_t
	{
		Distance,
		Visible  // shaders reported it, or it is in view and its shaders cannot report
	};

	/** @brief A footprint is log2 of the UV one screen pixel covers (Policy.h). */
	class DemandSink
	{
	public:
		virtual ~DemandSink() = default;
		virtual void Note(const ID3D11ShaderResourceView* a_view, float a_footprintLog2, DemandKind a_kind) = 0;
	};
	/**
	 * @brief a_source reports the current demand at each tick, on the worker's thread. It may keep nothing from a_sink.
	 * @param a_ask Asks a frame for what a_source reads, before a tick, on any thread. Its answer is DemandReady, which runs the tick.
	 */
	void SetDemandSource(std::function<void(DemandSink& a_sink)> a_source, std::function<void()> a_ask);
	/** @brief Any thread. Only wakes a lane. */
	void DemandReady();

	/** @brief For reports. False if a_view is not a shell. Any thread. */
	bool Describe(const ID3D11ShaderResourceView* a_view, std::string& a_path, std::uint32_t& a_residentTop, std::uint32_t& a_wantedTop);

	/** @brief For reports. Empty if a_view is not a shell. Any thread. */
	std::string DescribeState(const ID3D11ShaderResourceView* a_view);

	/**
	 * @brief The worker writes every streamed texture's state to a_path on its next tick, then calls a_done with their count. False when nothing
	 * streams this session. Any thread.
	 * @param a_report A literal: the memory report (Report.h) goes to the log too, as written for this. Or null.
	 */
	bool RequestDump(std::filesystem::path a_path, std::function<void(std::size_t a_textures)> a_done = {}, const char* a_report = nullptr);

	struct Stats
	{
		// As of now.
		std::uint64_t withWindow = 0;
		std::uint64_t residentBytes = 0;
		std::uint64_t fullBytes = 0;  // what the shells would take in full
		std::uint64_t windowsBuilt = 0;
		std::uint64_t loadFailures = 0;
		std::uint64_t passedThrough = 0;   // loads left to the engine
		std::uint64_t engineFailures = 0;  // of those, the failed ones

		// Of the controller's last tick.
		std::uint64_t textures = 0;  // live shells
		std::uint64_t pinned = 0;
		std::uint64_t wantedBytes = 0;
		std::uint64_t visibleBytes = 0;              // of the wanted bytes, for what is on screen
		std::uint64_t behind = 0;                    // textures on screen with a coarser window than wanted
		std::uint64_t upgrades = 0, downgrades = 0;  // asked for since the start
		float distancePullback = 0.0f;               // in mips
		float visiblePullback = 0.0f;
		// All zero until it has measured.
		std::uint64_t cardBytes = 0;
		std::uint64_t driverBudgetBytes = 0;  // what the driver offers this process
		std::uint64_t budgetBytes = 0;        // the driver's, or a test's
		std::uint64_t targetBytes = 0;        // the shared target (Vram/Target.h), or the setting's limit where that is lower
		std::uint64_t usedBytes = 0;          // ORG's allocator's, wherever it lies, and the rest of the process's VRAM
		std::uint64_t overflowBytes = 0;      // of which in system memory
		std::uint64_t otherBytes = 0;         // of which not windows, smoothed
		std::uint64_t outsideBytes = 0;       // of the rest, what is not ORG's allocator's
		std::uint64_t allowanceBytes = 0;     // what the windows are fitted to
	};
	/** @brief Any thread, lock-free. */
	Stats GetStats();

	/** @brief Each texture's first windows built so far. Any thread, lock-free. */
	std::uint64_t BaseWindowsBuilt();
}
