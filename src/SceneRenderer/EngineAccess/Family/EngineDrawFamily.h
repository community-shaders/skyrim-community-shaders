#pragma once

// What the DCLF families that compute and draw the engine's own draws (the sky, water, precipitation, shadow masks and others) share:
// the reads of a draw's geometry, textures and headers, its viewport, its client's published inputs, and the families' setups.
// Render thread unless a function says otherwise.

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/BufferRef.h"

#include "RenderGraph/FrameAnchors.h"
#include "Utils/Logging.h"

#include <ankerl/unordered_dense.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <ORGModuleServices/Async/PublishedValue.h>

struct ID3D11Buffer;
struct ID3D11ShaderResourceView;

namespace org
{
	class RenderPassBuilder;
}

namespace SceneRenderer::Family
{
	/** @brief Leases and imports a latched draw holds until its run's GPU work is done. */
	using Owners = std::vector<std::shared_ptr<const void>>;

	/** @brief BSGraphics::TriShape's head: the static vertex and index buffers and the VertexDesc. */
	struct TriShape
	{
		ID3D11Buffer* vertexBuffer;
		ID3D11Buffer* indexBuffer;
		std::uint64_t vertexDesc;
	};

	/**
	 * @brief Install time, main thread. Adds a family's setup, which declares its clients. It runs at CS's setup, before the setup's
	 * graph build, so the clients are in their anchors' graphs before any world frame.
	 */
	void AddSetup(std::string_view a_family, std::function<void()> a_setup);

	/** @brief Main thread, once, after every feature's SetupResources. Runs every family's setup. The render graph must be up. */
	void RunSetups();

	/**
	 * @brief Once a render frame, from the first family batch. Lets the render thread's buffer registry drop dead entries and take
	 * DXVK's buffer moves, whether or not grass and tree LOD run.
	 */
	void BeginBatch();

	/** @brief Any thread. The render frame (RenderGraph::FrameClock::BeginFrame), which moves at each Renderer::Begin. */
	std::uint32_t RenderFrame();

	/** @brief A latched draw's geometry, read through its buffer view refs while its leases are held. */
	struct Geometry
	{
		RenderGraph::BufferRef vertexRef, indexRef;
		std::uint64_t layout = 0;  // the vertex shader's mask and the geometry's VertexDesc
		std::uint32_t stride = 0, firstIndex = 0, indexCount = 0;
	};

	enum class GeometryResult : std::uint8_t
	{
		Ok,
		Missing,
		Topology,
		Buffers,
		Bounds,  // the index range is past the index buffer, or a vertex is smaller than its position
	};

	const char* ReasonOf(GeometryResult a_result);

	/**
	 * @brief The draw's geometry with both buffers leased into a_owners. Checks the 16-bit index range against the index buffer, and
	 * the stride against the R32G32B32A32 position the vertex stage pulls. a_detail gets a refusal's numbers for the log.
	 */
	GeometryResult LatchGeometry(const TriShape* a_shape, std::uint32_t a_start, std::uint32_t a_triangles, std::uint64_t a_shaderVertexDesc,
		std::uint32_t a_topology, Geometry& a_out, Owners& a_owners, std::string* a_detail = nullptr);

	/** @brief The viewport SetDirtyStates would set, and its depth range. */
	struct Viewport
	{
		std::array<std::uint32_t, 4> rect{};
		std::array<float, 2> depthRange{ 0.0f, 1.0f };
	};

	/**
	 * @brief The shadow state's viewport, with the depth bias mode's offset taken off its maximum depth
	 * (CreateDepthBiasViewportOffsets' table, SE 0x141794530, AE 0x1419db270). Inside a native RenderWorld point, FrameViewport of
	 * the point's targets instead: the live viewport takes a new window size before the frame's targets do.
	 */
	Viewport LatchViewport(std::uint32_t a_depthBias);

	/**
	 * @brief The viewport Renderer::UpdateViewPort gives a draw into engine target a_colour (or, with none, depth target a_depth) in this
	 * frame: the target's shape in the adopted revision, which the frame draws into, scaled by the render frame's dynamic resolution,
	 * with the main camera's full port. The depth range is the main camera's, inside a depth shift window when a_shifted
	 * (WorldPass::DepthRange), less the depth bias mode's offset.
	 */
	Viewport FrameViewport(std::int32_t a_colour, std::int32_t a_depth, std::uint32_t a_depthBias, bool a_shifted = false);

	/**
	 * @brief A menu scene's viewport: the whole of engine target a_colour (or, with none, depth target a_depth) in the adopted revision,
	 * kMAIN and main depth at the display size of the pair they stand for. Menus draw after the upscaler, so the world's render size
	 * does not apply. The depth range is 0..1, less the depth bias mode's offset.
	 */
	Viewport MenuViewport(std::int32_t a_colour, std::int32_t a_depth, std::uint32_t a_depthBias);

	/** @brief What depth bias mode a_depthBias takes off a viewport's maximum depth (CreateDepthBiasViewportOffsets' table). */
	float DepthBiasViewportOffset(std::uint32_t a_depthBias);

	/** @brief What a texture slot of a latched draw reads. */
	enum class SlotResult : std::uint8_t
	{
		Ok,
		Published,  // only a declared read orders it after its writes
		Failed,
	};

	/** @brief What a slot's draw takes of a streamed texture. */
	enum class SlotWindow : std::uint8_t
	{
		Full,     // pins the texture at full resolution, and fails until that is there
		Current,  // whatever is loaded, for a draw resolved again each time and too small on screen to need more
	};

	/** @brief A draw's texture slot: a_view's import, or the null view of the slot's kind. a_view is unwrapped first. */
	SlotResult SlotTexture(ID3D11ShaderResourceView* a_view, DCLF::GpuTextures::ViewKind a_kind, std::uint32_t a_tag, std::uint32_t& a_index, Owners& a_owners,
		DCLF::GpuTextures::ResolveFailure* a_failure = nullptr, SlotWindow a_window = SlotWindow::Full);

	/** @brief A set of published ids. */
	using PublishedIds = std::set<std::string, std::less<>>;

	/** @brief The id an engine target is published under, such as "Engine::kSSR". */
	std::string EngineTargetId(RE::RENDER_TARGET a_target);
	/** @brief An engine depth target's id. */
	std::string EngineTargetId(RE::RENDER_TARGET_DEPTHSTENCIL a_target);
	/** @brief An engine cubemap target's id. */
	std::string EngineTargetId(RE::RENDER_TARGET_CUBEMAP a_target);

	/** @brief Any thread, after install. The published ids DCLF's registry lists at a_registers. */
	std::vector<std::string> RegisteredIdsAt(std::span<const std::uint32_t> a_registers);

	/** @brief How a client reads a published export bound at a slot or a header. */
	enum class InputResult : std::uint8_t
	{
		Graph,  // by the id's bindless index, the client's graph declares the id
		NotListed,  // not among the client's inputs, so the family's list should name it
		NotPublished,  // no loaded feature publishes it, an error
		NoView,  // no whole-resource view
	};

	/** @brief InputResult in words, for a log. */
	const char* ReasonOf(InputResult a_result);

	/**
	 * @brief Why a family left out work it should have drawn. Nothing else draws it, so a report is a tap error (TapError::Refused) that
	 * names the family and the object. A program still building or a texture still streaming in is not one: its reason holds
	 * GpuTextures::kLaterBatch, it is logged once, and a load hold waits for it (LoadHold::NoteLag).
	 */
	class RefusalLog
	{
	public:
		explicit RefusalLog(std::string a_prefix) :
			prefix(a_prefix), later(std::move(a_prefix), spdlog::level::warn) {}

		/** @brief Render thread. Reports a_reason, with a_detail when given. */
		void Report(std::string_view a_reason, std::string_view a_detail = {});

	private:
		std::string prefix;
		Util::ReasonLog later;
	};

	/** @brief Whether a refusal's reason says that a later batch draws the object (GpuTextures::kLaterBatch). */
	bool DrawnLater(std::string_view a_why);

	/** @brief The reason for a draw whose program the program service has not built yet. */
	inline constexpr const char* kProgramBuilding = "its program is still building (a later batch takes it)";

	/**
	 * @brief The published ids a family client's draws can read, fixed when the client is made at setup.
	 * Each graph build declares a read of every listed id that is registered, for ordering.
	 */
	class PublishedInputs
	{
	public:
		/** @brief Lists a_id once. Call before the client registers. */
		void Add(std::string_view a_id);
		/** @brief Lists each of a_ids. */
		void Add(std::span<const std::string> a_ids);
		/** @brief Render thread, at setup. Lists an engine target and imports it now, which publishes it. */
		void AddEngine(RE::RENDER_TARGET a_target);
		void AddEngine(RE::RENDER_TARGET_DEPTHSTENCIL a_target);
		void AddEngine(RE::RENDER_TARGET_CUBEMAP a_target);
		/**
		 * @brief Render thread, at setup. Lists a target's copy texture and publishes it when ORG owns the target.
		 * The engine binds the copy where a pass reads the target it draws into.
		 */
		void AddEngineCopy(RE::RENDER_TARGET a_target);
		/**
		 * @brief Render thread, at setup. Lists a_target and resolves a read of a_id as one of a_target. A client after the upscale reads
		 * the display pair where the engine binds kMAIN or its depth.
		 */
		void AddAlias(std::string_view a_id, std::string_view a_target);
		/** @brief Render thread, at setup. AddEngine(a_target), or in native mode, for the main depth, its display pair twin under its id. */
		void AddEngineAfterUpscale(RE::RENDER_TARGET_DEPTHSTENCIL a_target);

		/** @brief Graph build. Declares a read of each registered listed id and returns them for Prepare to check. */
		Extensions::DeclaredReads Declare(org::RenderPassBuilder& a_builder);

		/** @brief Render thread. How the client reads a_id. On Graph, a_index gets the id's bindless index. */
		InputResult Resolve(std::string_view a_id, std::uint32_t& a_index) const;

		/** @brief The listed ids, for the log. */
		std::string Describe() const;

		/** @brief The listed ids no graph registers yet, for the log. */
		std::string Unregistered() const;

	private:
		std::vector<std::string> ids;
		std::vector<std::pair<std::string, std::string>> aliases;  // a read id and the listed id it resolves as
		// Replaced whole and only grows. Atomic because a graph may be built on the host's owner thread.
		org::async::PublishedValue<const PublishedIds> declared;
		std::atomic<std::uint64_t> declaredSerial{ 0 };  // bumped with each replacement of declared
		// Resolve's answers, per listed id. Draws of a frame ask the same ids again and again, and an id's index changes only when a
		// version is adopted, at a frame's Begin, so the index is asked once a frame. Whether the id is declared holds for one declared
		// set. Render thread.
		struct Answer
		{
			std::uint64_t frame = ~0ull;
			bool declared = false;
			InputResult result = InputResult::NotListed;
			std::uint32_t index = 0;
		};
		mutable std::vector<Answer> answers;
		// Each id's position in ids, made again when ids grew. Render thread.
		mutable ankerl::unordered_dense::map<std::string_view, std::uint32_t> positions;
		mutable std::size_t positionsOf = 0;
		mutable std::uint64_t answersSerial = ~0ull;
	};

	/** @brief The engine sampler for a slot's address and filter modes, or kInvalid. */
	std::uint32_t SlotSampler(std::uint32_t a_addressMode, std::uint32_t a_filterMode, Owners& a_owners);

	/** @brief What a header register holds for a batch. */
	struct Header
	{
		std::string publishedId;  // read by its index
		std::uint32_t index = DCLF::GpuTextures::kInvalid;  // otherwise a D3D11 view's import or the null view
	};

	enum class HeaderResult : std::uint8_t
	{
		Ok,
		Buffer,  // a D3D11 buffer view the graph cannot import
		Texture,  // could not be imported, or no null view
	};

	/**
	 * @brief Resolves PS t<a_register> as CS binds it for the batch. Registers below 16 are refused.
	 * CS binds these on DXVK's own context, not the engine's guest context, which keeps only the engine's binds.
	 */
	HeaderResult ResolveHeader(std::uint32_t a_register, DCLF::GpuTextures::ViewKind a_kind, std::uint32_t a_tag, Header& a_out, Owners& a_owners,
		DCLF::GpuTextures::ResolveFailure* a_failure = nullptr, ID3D11ShaderResourceView** a_view = nullptr);

	/** @brief Resolves a_view as a header would read it: a published id, an import, or the null view of a_kind when a_view is null. */
	HeaderResult ResolveHeaderView(ID3D11ShaderResourceView* a_view, DCLF::GpuTextures::ViewKind a_kind, std::uint32_t a_tag, Header& a_out, Owners& a_owners,
		DCLF::GpuTextures::ResolveFailure* a_failure = nullptr);

	/**
	 * @brief The leases and imports of a family's last two render frames with batches. The registries hold them weakly, so without this
	 * each frame would import the same buffers and textures again. It says nothing about the GPU: what a run reads is held by the run's
	 * submission (FrameAnchors::HoldForRun).
	 */
	class RecentOwners
	{
	public:
		RecentOwners();
		~RecentOwners();
		RecentOwners(const RecentOwners&) = delete;
		RecentOwners& operator=(const RecentOwners&) = delete;
		void Add(std::shared_ptr<const Owners> a_owners);
		/**
		 * @brief Render thread, when the world ended (FrameDriver::LeaveWorld). Every family's kept owners go: no frame draws their
		 * batches until the next world, and they hold the last world's scene. Each submission holds its own until the GPU is done.
		 */
		static void ReleaseAll();
		/** @brief Render thread: every family's kept owner lists, for the holder table. */
		static std::size_t HeldAll();

	private:
		std::uint32_t frame = 0;  // current's
		std::vector<std::shared_ptr<const Owners>> current, previous;
	};

	/**
	 * @brief Runs a_anchor for a client whose latched draws are ready. True when the run was submitted. Anything else is a tap error, and
	 * nothing is retried.
	 */
	bool RunClient(std::string_view a_family, std::string_view a_client, FrameAnchors::Anchor a_anchor, bool& a_pending);

	/**
	 * @brief Whether the graph draws a client's batch now: a revision registered it (a_registered), an open stage holds it, and the
	 * stage's schedule has it on. Anything else is a tap error that names the family and the client, and nothing draws the batch.
	 */
	bool HeldForBatch(std::string_view a_family, std::string_view a_client, bool a_registered, std::uint32_t a_segment, FrameAnchors::Anchor a_anchor);
}
