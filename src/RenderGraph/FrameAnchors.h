#pragma once

#include "EnginePorts/Targets/TargetRef.h"
#include "RenderGraph/Frame/Placement.h"

#include <ORGModuleServices/Passes/PassResource.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;
struct ID3D11UnorderedAccessView;
struct NativeImageInfo;

namespace org
{
	class ExternalTextureResource;
	class GloballyIndexedResource;
	class GraphHost;
	class IResourceResolver;
	class RenderGraph;
	class RenderPass;
	class Resource;
	class VersionedTexture;
	struct FramePreparationContext;
	struct TextureDescription;
}

namespace rhi
{
	enum class Format : std::uint32_t;
}

namespace RenderGraph
{
	namespace Frame
	{
		struct Description;
		enum class SegmentId : std::uint8_t;
	}
}

/**
* @brief Frame anchors: the named points of CS's frame where features attach render graph passes. Every anchor is a step of a CS stage
* (Frame/RecipeTable.h), and Run at its hook taps the stage whose step takes it now.
*
* Everything here runs on the render owner unless it says otherwise. Pass Prepare and Record run on the graph host's thread, so
* they read only what they were made with or what the commit wrote into a LatchBlock.
*/
namespace FrameAnchors
{
	/** @brief Adds each object's address to a pass's Revision, so another spec, program or latch is another revision. */
	template <class... T>
	void RevisionOf(std::vector<std::uint64_t>& a_out, const T*... a_objects)
	{
		(a_out.push_back(reinterpret_cast<std::uintptr_t>(a_objects)), ...);
	}

	/** @brief A graph texture as passes declare it: a slot with versions, or a plain resource. Declare this, never Current(). */
	class Texture : public org::services::passes::PassResource
	{
	public:
		using PassResource::PassResource;

		/** @brief a_id names the slot in the logs. */
		Texture(std::string a_id, std::shared_ptr<org::VersionedTexture> a_slot);

		explicit Texture(PassResource a_resource, std::string a_id = {}) :
			PassResource(std::move(a_resource)), id(std::move(a_id)) {}

		/** @brief Stays the same across versions, for a pass's Revision. */
		const void* Key() const { return Slot() ? static_cast<const void*>(Slot().get()) : static_cast<const void*>(Plain().get()); }

		/** @brief The import's graph id ("cs.engine.target.1"); empty for a plain resource. */
		const std::string& Id() const { return id; }

		/** @brief For shape queries and raw handles only. Don't keep it across frames. */
		std::shared_ptr<org::GloballyIndexedResource> Current() const;

		org::GloballyIndexedResource* operator->() const;

		/** @brief The adopted version's; 0 or Unknown without one. Render thread. A pass's make or Prepare reads PreparedSize instead. */
		std::uint32_t Width() const;
		std::uint32_t Height() const;
		rhi::Format Format() const;

		/** @brief The adopted version's number, 0 for a plain resource. Render thread. */
		std::uint64_t Version() const;

		/** @brief SizeIn for a pass class of CS's own. Fatal without a size. */
		Size PreparedSize(const org::FramePreparationContext& a_context) const;

	private:
		std::string id;
	};

	/** @brief In the order a frame reaches them, with the code that runs each in brackets. Frame/RecipeTable.h has every client. */
	enum class Anchor : std::uint32_t
	{
		ReflectionsPrepass,  // before the frame's reflection cubemap faces. Nothing of the frame's world is drawn (Deferred::ReflectionsPrepasses)
		SkyReflections,      // a reflection face's sky, once for each face the frame draws (Drawcall Limit Fix's sky family)
		EarlyPrepass,        // the shadow maps are drawn, the main depth is not (Deferred::EarlyPrepasses)
		DepthDone,           // the Z-prepass is drawn and copied to kPOST_ZPREPASS_COPY; no colour is drawn (Terrain Blending)
		Prepass,             // as DepthDone, with the sun's shadow mask drawn too. The last point before the G-buffer (Deferred::PrepassPasses)
		Sky,                 // the main view's sky, drawn before the opaque objects (Drawcall Limit Fix's sky family)
		DeferredPasses,      // the G-buffer is full, and its depth is final and copied. The scene is not lit yet: ambient occlusion and GI go here (Deferred::DeferredPasses)
		DeferredComposite,   // the lit opaque world is put together in kMAIN (Deferred::DeferredPasses)
		PostComposite,       // the lit opaque world is in kMAIN; no water, no blended objects (Deferred::DeferredPasses)
		Upscale,             // the upscaler, then the scene at display size for what draws after it (Upscaling::AroundEndOfFrame)
		Tonemap,             // the tonemap's place, still HDR before it. Effects11 replaces it, Post Processing follows it
		FrameGeneration,     // the finished picture without the interface, where frame generation's inputs are taken (Upscaling::AroundEndOfFrame)
		Present,             // the game's interface is drawn; the overlay is not (CS's present hook)
		Overlay,             // CS's own menu and overlays, over the interface (ImGuiRenderer)
		HDROutput,           // everything is drawn: the output composite for an HDR display (HDRDisplay). The last point of a frame
		// The game's own clears and copies. They run zero or more times a frame, so they come last.
		EngineShadowClear,  // a shadow map slice's clear, where Drawcall Limit Fix's shadow views do not clear it
		EngineFrameClear,   // every other clear
		EngineDepthCopy,    // the main depth copied into kPOST_ZPREPASS_COPY: after the Z-prepass, and again when the opaque world is drawn
		// Each Scaleform display's end, several times a frame.
		Interface,
		// The ImageSpace draws made in the engine's place, a batch at a time.
		ImageSpace,
		// The engine draw families that CS draws at points of their own (shadow masks, water, precipitation, screen blood), several times a frame.
		EngineDraws,
		// The sun's occlusion query. On its own, because an inactive client's passes run in other clients' runs, and their query reset and
		// resolve would overwrite unread counts.
		EngineQueries,
		// The volumetric light, once a frame, after first person and before the ImageSpace composites that add it to the scene.
		VolumetricLighting,
		// kMAIN copied into "kMAIN Copy", for the water's refraction and for the post chain.
		EngineCopy,
		Count
	};

	using org::services::passes::PassKind;

	/** @brief Where Run was called from. The engine targets are -1 where the hook has none. */
	struct Point
	{
		Anchor anchor = Anchor::Count;
	};

	/** @brief One pass of a client. order only decides between passes with no resource dependency. */
	struct PassDesc
	{
		std::string name;
		Anchor anchor = Anchor::Count;
		std::int32_t order = 0;
		PassKind kind = PassKind::Compute;
		std::function<std::shared_ptr<org::RenderPass>()> make;
		// Replaces make for a client with instances: one pass per instance.
		std::function<std::shared_ptr<org::RenderPass>(std::uint32_t a_instance)> makeInstance;
		bool atExecution = false;
		// The pass's bit in its segment's declared rows, or -1. With the bit off it records only its barriers.
		std::int16_t row = -1;
	};

	/**
	* @brief A feature's passes and hooks. Callbacks run on the render thread. An inactive client's passes still run in other clients'
	* runs, so gate per-run work. A commit only stages values, which the stage drops when it can't submit; only executed confirms.
	* Work that must happen once is a Frame::OneShot, or a gate that the commit opens until executed says it ran.
	*/
	struct ClientDesc
	{
		std::string id;
		std::vector<PassDesc> passes;
		std::function<void(org::RenderGraph&)> registerResources;
		std::function<void(const Point&)> commit;
		// Whether it has work at a run of its anchor. Null: always. Not asked of the client a Tap names.
		std::function<bool()> active;
		bool sharedConstants = false;
		// Once per tap, after its stage was submitted. The tap's Run has returned by then.
		std::function<void(const Point&)> executed;

		// Read at BeginFrame from settings and scene state, never from this frame's hooks. Off: the passes record only barriers and
		// the commit is skipped. Null: always on.
		std::function<bool()> declared;
		// For hooks that repeat inside one segment run: the k-th tap of the step is instance k. Passes are built for maxInstances,
		// instances is read at frame start, and taps past it are errors.
		std::uint32_t maxInstances = 1;
		std::function<std::uint32_t()> instances;
		// The rows that work this frame, read at frame start only. Null: every row.
		std::function<void(std::array<std::uint64_t, 4>&)> rows;
		// Allows the commit at several taps of one segment run. Each writes entries no earlier tap wrote.
		bool repeats = false;
		// Orders passes by instance first, so the taps' order holds across targets. Scaleform displays draw over earlier ones.
		bool instanceMajor = false;
		// Declare and Register set the rest.

		// A run finds its schedule's registration by id and calls that one's commit, so an older registration works until the build with
		// the new one is in. Its state lives with it, and Held gives a hook both (Placement). The last build or schedule to hold the
		// registration drops them, on any thread.
		std::uint64_t generation = 0;
		std::shared_ptr<const void> state;
		// The rows the passes carry, a bit each.
		std::array<std::uint64_t, 4> passRows{};
	};

	const char* Name(Anchor a_anchor);

	/** @brief For a pass recorded ahead whose Record reads its run's slot: a new value makes its recording again. Any thread. */
	std::uint64_t UniqueRevision();

	/**
	* @brief Leaves a client out of the next builds. Until the frame runs on one of those, its schedule still holds the registration, and the
	* client is placed and tapped as before, so its work ends in the frame whose build no longer has its passes.
	*/
	void Retire(std::string_view a_id, const std::source_location& a_where = std::source_location::current());

	/** @brief Ends a client at once, for one whose state goes away. Old graphs still hold its passes, with gates closed and no callbacks. */
	void Unregister(std::string_view a_id, const std::source_location& a_where = std::source_location::current());

	/**
	* @brief Where a run of a_anchor now puts client a_id's work. With Count, any open stage that holds the client. An older registration
	* that the schedule still holds counts. Run can still fail after this; the executed callback confirms the submission.
	*/
	Placement Place(std::string_view a_id, Anchor a_anchor = Anchor::Count);

	enum class RunStatus : std::uint8_t
	{
		Ran,      // staged, or at the stage's last step submitted
		Idle,     // no client active, or no stage takes the tap now
		Refused,  // the caller does not own rendering, or the runtime is not active
		Failed,   // a build of the segment's graph attached after the frame's Begin
	};

	struct RunResult
	{
		RunStatus status = RunStatus::Idle;
		bool committed = false;  // the schedule had a place for a client's work
		constexpr operator bool() const noexcept { return status == RunStatus::Ran; }
	};

	/** @brief Taps the stage whose step takes the anchor now. */
	RunResult Run(Anchor a_anchor);

	/**
	* @brief Taps the step that takes client a_id's work now, for a caller that knows whose work it has. The client's passes are all at one
	* anchor. Where the anchor has a step of its own, the step's other clients with work commit too, since this is their tap.
	*/
	RunResult Tap(std::string_view a_id);

	/** @brief Whether this thread is inside Run or Tap. A run never starts another. Any thread. */
	bool InRun();

	/** @brief Whether this thread last began an engine frame. A false answer is always safe. Any thread. */
	bool IsRenderOwner();

	// Imports. The first import of an id makes its slot, with every view its bind flags allow plus those the caller names. A new texture
	// or view under the id is a change, allowed only in a declared client's key, make or adopted call: it becomes a version of the
	// revision being prepared. Anywhere else it is TapError::OutsideAdoption, and the slot keeps its version.

	using RenderGraph::Engine::Targets::Colour;
	using RenderGraph::Engine::Targets::ColourCopy;
	using RenderGraph::Engine::Targets::Cubemap;
	using RenderGraph::Engine::Targets::Depth;
	using RenderGraph::Engine::Targets::TargetRef;

	/**
	* @brief An engine target as a graph slot, stable for the session. Render thread. Null past the engine's table, and for all but colour
	* targets before the target set is declared. Ask Engine::UiTargets for kFRAMEBUFFER, since HDR can move the interface and scene off it.
	*/
	Texture EngineTexture(TargetRef a_target, const std::source_location& a_caller = std::source_location::current());

	/** @brief Set texture and its D3D11 views, or texture and views. */
	struct ImportSource
	{
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* srv = nullptr;
		ID3D11UnorderedAccessView* uav = nullptr;
		ID3D11RenderTargetView* rtv = nullptr;
		const org::TextureDescription* views = nullptr;  // exactly these views, for targets like Scaleform's and ImGui's
		// Loaded from a file and only read after, such as a noise or LUT texture. It becomes one untracked resource.
		bool immutable = false;
	};

	/** @brief A D3D11 texture that a feature or the engine still owns. A feature names its own "cs.d3d11.<name>". Null for an empty id. */
	Texture ImportTexture(std::string_view a_id, const ImportSource& a_source, const std::source_location& a_caller = std::source_location::current());

	/** @brief For a graph outside the anchors, such as DCLF's epochs. Render thread. Keeps a_texture, so its handle is never reused. */
	Texture ShareImage(ID3D11Texture2D* a_texture, const NativeImageInfo& a_image, const org::TextureDescription& a_desc, std::string_view a_name,
		const std::source_location& a_caller = std::source_location::current());

	/** @brief Whether a stage's build key is being described. A rows callback then sets every row a frame may pick. */
	bool DescribingKey();

	/** @brief Inside a rows callback: the parity of the frame slot the rows are for, which may not be the current frame's. */
	std::uint32_t DescribedParity();

	/** @brief Inside a rows callback: whether the build the frame is described against has a_row. Empty when unknown. */
	std::optional<bool> DescribedBuildHasRow(std::uint32_t a_row);

	/** @brief Any thread. */
	bool IsMainThread();

	/** @brief Inside a commit: the instance it writes, counted from 0 per step. */
	std::uint32_t TapInstance();

	/** @brief Inside a commit: holds a_owner until the GPU is done with this run, or its work is dropped. Released on any thread. */
	void HoldForRun(std::shared_ptr<const void> a_owner);

	/** @brief Inside a commit or StageInputs: a_done runs once the run is submitted, before the executed callbacks. Never when the work is dropped. */
	void AfterSubmit(std::function<void()> a_done);

	/** @brief A stage's state: None while its window is open, Absent while it has no schedule in this frame yet, NoStage otherwise. */
	Placement Stage(std::uint32_t a_segment);

	/** @brief For work that ends, such as a Bink movie: a late batch keeps what its last recording retained until it records again. */
	void DropKeptRecordings(Anchor a_anchor, std::string_view a_why);

	/** @brief The instance whose passes come first in the graph of the stage that holds a_anchor alone. Any thread. */
	std::uint32_t FirstGraphInstance(Anchor a_anchor);

	/** @brief Writes a client's frame inputs outside its tap, such as the clear colour. False unless its stage is open and has it on. */
	bool StageInputs(std::string_view a_id, const std::function<void()>& a_write);

	/** @brief Which of a_ids an open stage gives work handed over outside a tap, such as a clear. -1 if none. */
	std::int32_t StagePlace(std::span<const std::string_view> a_ids);

	/** @brief A point that ends stage a_segment and is no anchor. Does nothing outside the stage's window. */
	RunResult TapPoint(RenderGraph::Frame::SegmentId a_segment);

	/** @brief Whether the stage is open and its world steps take taps now. */
	bool WorldStepsOpen(RenderGraph::Frame::SegmentId a_segment);
}
