#pragma once

// What the families that draw the engine's own draws (the sky, water, precipitation, shadow masks and others) share. Render thread unless
// a function says otherwise.

#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/FrameBindings.h"

#include "RenderGraph/FrameAnchors.h"
#include "Utils/Logging.h"

#include <ankerl/unordered_dense.h>

#include <ORGModuleServices/Async/PublishedValue.h>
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

	/** @brief The head of BSGraphics::TriShape. */
	struct TriShape
	{
		ID3D11Buffer* vertexBuffer;
		ID3D11Buffer* indexBuffer;
		std::uint64_t vertexDesc;
	};

	/**
	 * @brief Install time, main thread. The setup declares the family's clients. It runs at CS's setup, before the setup's graph build, so
	 * the clients are in their anchors' graphs before any world frame.
	 */
	void AddSetup(std::string_view a_family, std::function<void()> a_setup);

	/** @brief Main thread, once, after every feature's SetupResources. */
	void RunSetups();

	/** @brief Any thread. RenderGraph::FrameClock::BeginFrame's count, which moves at each Renderer::Begin. */
	std::uint32_t RenderFrame();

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

	/** @brief For a stage that pulls its vertices: it reads only the attributes its own inputs declare, so the word may carry them all. */
	inline constexpr std::uint64_t kEveryAttribute = ~0ull;

	/** @brief Of the engine's own vertex shader, which its input layouts are keyed on. 0 without one. */
	std::uint64_t VertexDescOf(const RE::BSShader& a_shader, std::uint32_t a_descriptor);

	/**
	 * @brief Leases both buffers into a_owners. Checks the 16-bit index range against the index buffer, and the stride against the
	 * R32G32B32A32 position the vertex stage pulls. a_detail gets a refusal's numbers for the log.
	 */
	GeometryResult LatchGeometry(const TriShape* a_shape, std::uint32_t a_start, std::uint32_t a_triangles, std::uint64_t a_shaderVertexDesc,
		std::uint32_t a_topology, Geometry& a_out, Owners& a_owners, std::string* a_detail = nullptr);

	struct Viewport
	{
		std::array<std::uint32_t, 4> rect{};
		std::array<float, 2> depthRange{ 0.0f, 1.0f };
	};

	/**
	 * @brief FrameViewport of the world point in scope (WorldPass::Current), whose targets follow the adopted revision. The engine's own
	 * viewport takes a new window size before them. Fatal outside a world point.
	 */
	Viewport LatchViewport(std::uint32_t a_depthBias);

	/**
	 * @brief The viewport Renderer::UpdateViewPort gives a draw into a_colour (or, with none, a_depth), with the target's shape in the
	 * adopted revision and the main camera's full port. The depth range is the main camera's, inside a depth shift window when a_shifted
	 * (WorldPass::DepthRange), less the depth bias mode's offset.
	 */
	Viewport FrameViewport(std::int32_t a_colour, std::int32_t a_depth, std::uint32_t a_depthBias, bool a_shifted = false);

	/**
	 * @brief The whole of a_colour (or, with none, a_depth) in the adopted revision. kMAIN and main depth stand for their display pair,
	 * since menus draw after the upscaler. The depth range is 0..1, less the depth bias mode's offset.
	 */
	Viewport MenuViewport(std::int32_t a_colour, std::int32_t a_depth, std::uint32_t a_depthBias);

	/** @brief What the mode takes off a viewport's maximum depth (CreateDepthBiasViewportOffsets' table). */
	float DepthBiasViewportOffset(std::uint32_t a_depthBias);

	enum class SlotResult : std::uint8_t
	{
		Ok,
		Published,  // only a declared read orders it after its writes
		Failed,
	};

	enum class SlotWindow : std::uint8_t
	{
		Full,     // pins the texture at full resolution, and fails until that is there
		Current,  // whatever is loaded, for a draw resolved again each time and too small on screen to need more
	};

	/** @brief a_view's import, or the null view of the slot's kind. */
	SlotResult SlotTexture(ID3D11ShaderResourceView* a_view, DCLF::GpuTextures::ViewKind a_kind, std::uint32_t a_tag, std::uint32_t& a_index, Owners& a_owners,
		Util::Outcome* a_failure = nullptr, SlotWindow a_window = SlotWindow::Full);

	using PublishedIds = std::set<std::string, std::less<>>;

	/** @brief The id it is published under, such as "Engine::kSSR". */
	std::string EngineTargetId(RE::RENDER_TARGET a_target);
	std::string EngineTargetId(RE::RENDER_TARGET_DEPTHSTENCIL a_target);
	std::string EngineTargetId(RE::RENDER_TARGET_CUBEMAP a_target);

	/** @brief Any thread, after install. */
	std::vector<std::string> RegisteredIdsAt(std::span<const std::uint32_t> a_registers);

	enum class InputResult : std::uint8_t
	{
		Graph,         // by the id's bindless index: the client's graph declares the id
		NotListed,     // the family's list should name it
		NotPublished,  // no loaded feature publishes it, an error
		NoView,        // no whole-resource view
	};

	const char* ReasonOf(InputResult a_result);

	/** @brief A draw that is not Drawn leaves the rest of its batch as it is. */
	enum class PassResult : std::uint8_t
	{
		Drawn,
		LeftOut,  // its program still builds or a texture still streams in: a later batch draws it
		Failed,   // it cannot be drawn, now or later
	};

	PassResult ResultOf(const Util::Outcome& a_failure);

	/**
	 * @brief Why a family left out work it should have drawn. Nothing else draws it, so a report is a tap error (TapError::Refused). Work
	 * that is LeftOut is only logged once, and a load hold waits for it (LoadHold::NoteLag).
	 */
	class RefusalLog
	{
	public:
		explicit RefusalLog(std::string a_prefix) :
			prefix(a_prefix), later(std::move(a_prefix), spdlog::level::warn) {}

		void Report(std::string_view a_reason, std::string_view a_detail = {}) { Report(PassResult::Failed, a_reason, a_detail); }
		void Report(PassResult a_result, std::string_view a_reason, std::string_view a_detail = {});

	private:
		std::string prefix;
		Util::ReasonLog later;
	};

	inline constexpr const char* kProgramBuilding = "its program is still building (a later batch takes it)";

	/**
	 * @brief The published ids a client's draws can read, fixed at setup. Each graph build declares a read of every registered one, for
	 * ordering.
	 */
	class PublishedInputs
	{
	public:
		/** @brief Call before the client registers. */
		void Add(std::string_view a_id);
		void Add(std::span<const std::string> a_ids);
		/** @brief Render thread, at setup. Imports the target now, which publishes it. */
		void AddEngine(RE::RENDER_TARGET a_target);
		void AddEngine(RE::RENDER_TARGET_DEPTHSTENCIL a_target);
		void AddEngine(RE::RENDER_TARGET_CUBEMAP a_target);
		/** @brief Render thread, at setup. The target's copy texture, which the engine binds where a pass reads the target it draws into. */
		void AddEngineCopy(RE::RENDER_TARGET a_target);
		/**
		 * @brief Render thread, at setup. Lists a_target and resolves a read of a_id as one of a_target. After the upscale the engine's kMAIN and
		 * its depth mean the display pair.
		 */
		void AddAlias(std::string_view a_id, std::string_view a_target);
		/** @brief Render thread, at setup. For the main depth, lists its display pair twin under its id. */
		void AddEngineAfterUpscale(RE::RENDER_TARGET_DEPTHSTENCIL a_target);

		/** @brief Graph build. */
		void Declare(org::RenderPassBuilder& a_builder);

		/** @brief Render thread. On Graph, a_index gets the id's bindless index. */
		InputResult Resolve(std::string_view a_id, std::uint32_t& a_index) const;

		/** @brief The listed ids for a log line, and those that nothing publishes yet. */
		std::string Describe() const;

	private:
		std::vector<std::string> ids;
		std::vector<std::pair<std::string, std::string>> aliases;  // a read id and the listed id it resolves as
		// Replaced whole and only grows. Atomic because a graph may be built on the host's owner thread.
		org::async::PublishedValue<const PublishedIds> declared;
		std::atomic<std::uint64_t> declaredSerial{ 0 };  // moves with each replacement of declared
		// Per listed id. An id's index changes only when a version is adopted, at a frame's Begin, so it is asked once a frame. Whether the id is
		// declared holds for one declared set. Render thread.
		struct Answer
		{
			std::uint64_t frame = ~0ull;
			bool declared = false;
			InputResult result = InputResult::NotListed;
			std::uint32_t index = 0;
		};
		mutable std::vector<Answer> answers;
		// In ids, made again when ids grew. Render thread.
		mutable ankerl::unordered_dense::map<std::string_view, std::uint32_t> positions;
		mutable std::size_t positionsOf = 0;
		mutable std::uint64_t answersSerial = ~0ull;
	};

	/** @brief kInvalid without a sampler for the modes. */
	std::uint32_t SlotSampler(std::uint32_t a_addressMode, std::uint32_t a_filterMode, Owners& a_owners);

	/**
	 * @brief Render thread. The published id that PS t<a_register> of the main view's colour draws reads (Api/FrameBindings.h), or empty for the
	 * null view. Fatal when nothing is registered.
	 */
	std::string_view HeaderId(std::uint32_t a_register);

	/** @brief How a client reads a published id: false, with a_why set, when it cannot (Client::Reader). */
	using PublishedReader = std::function<bool(std::string_view a_id, std::uint32_t& a_index, std::string& a_why)>;

	/**
	 * @brief Render thread. The index of each of a_registers: HeaderId's texture, read by a_read, or the null view of its kind. False, reported as a_batch's, when one
	 * cannot be read.
	 */
	bool ResolveHeaders(std::span<const std::uint32_t> a_registers, std::span<const DCLF::GpuTextures::ViewKind> a_kinds, std::span<std::uint32_t> a_indices,
		const PublishedReader& a_read, RefusalLog& a_refusals, std::string_view a_batch);

	/**
	 * @brief The leases and imports of every family's batches in this render frame and the one before. The registries hold them weakly, so
	 * without this each frame would import them again. What the GPU reads is held by the run's submission (FrameAnchors::HoldForRun). They
	 * age at the frame's end, not at the family's next batch: a family that stops drawing would keep its last scene. Render thread.
	 */
	class RecentOwners
	{
	public:
		static void Add(std::shared_ptr<const Owners> a_owners);
		/** @brief At the end of each render frame (FrameDriver::EndFrame). */
		static void EndFrame();
		/** @brief When the world ended (FrameDriver::LeaveWorld), since the owners hold the last world's scene. */
		static void ReleaseAll();
		/** @brief For the holder table. */
		static std::size_t Held();
	};

	/** @brief Taps a client whose latched draws are ready. Anything but a submitted run is a tap error, without a retry. */
	bool RunClient(std::string_view a_family, std::string_view a_client);

	/**
	 * @brief Whether the graph draws a client's batch now: a revision registered it, an open stage holds it and its schedule has it on.
	 * Anything else is a tap error, and nothing draws the batch.
	 */
	bool HeldForBatch(std::string_view a_family, std::string_view a_client, bool a_registered, std::uint32_t a_segment, FrameAnchors::Anchor a_anchor);
}
