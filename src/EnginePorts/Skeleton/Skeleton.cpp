#include "EnginePorts/Skeleton/Skeleton.h"
#include "EnginePorts/Skeleton/SkeletonSites.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/DxgiFormats.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/SceneClient.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "Utils/Hash.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/PassBuilders.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/RunSlots.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <vector>

namespace RenderGraph::Engine::Skeleton
{
	namespace
	{
		using FrameAnchors::Anchor;
		using Targets::TargetRef;
		namespace RF = ::RenderGraph::Frame;
		using ColourTarget = RE::RENDER_TARGETS;
		using DepthTarget = RE::RENDER_TARGETS_DEPTHSTENCIL;

		constexpr std::uint32_t kFlagsMask = D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL;

		/** @brief Where clears run. Each place clears its targets first at its anchor, before the work there that writes them. */
		enum class Place : std::uint8_t
		{
			// The UI stage's, for menu scenes, loading screens and the main menu. One frame can clear the main depth at all three.
			MenuStart,
			MenuScene,
			MenuAfter,
			// The world's.
			ShadowView,       // at the start of the graph of DCLF's shadow views, the slices' only writers
			PreDepthShadows,  // the slices again, for a frame without those views
			PreDepth,         // before DCLF's Z-prepass
			EngineDraws,
			Prepass,
			ImageSpace,
			PostChain,
			Count
		};
		constexpr std::size_t kPlaces = static_cast<std::size_t>(Place::Count);
		constexpr std::size_t kMenuPlaces = 3;

		struct PlaceInfo
		{
			std::string_view id;
			Anchor anchor;
		};
		constexpr std::array<PlaceInfo, kPlaces> kPlaceInfo{ {
			{ "cs.engine.skeleton.menu-start", Anchor::EngineFrameClear },
			{ "cs.engine.skeleton.menu-scene", Anchor::EngineFrameClear },
			{ "cs.engine.skeleton.menu-after", Anchor::EngineFrameClear },
			{ "cs.engine.skeleton.shadow-view", Anchor::Count },
			{ "cs.engine.skeleton.pre-depth-shadows", Anchor::EngineShadowClear },
			{ "cs.engine.skeleton.pre-depth", Anchor::EngineFrameClear },
			{ "cs.engine.skeleton.engine-draws", Anchor::EngineDraws },
			{ "cs.engine.skeleton.prepass", Anchor::Prepass },
			{ "cs.engine.skeleton.image-space", Anchor::ImageSpace },
			{ "cs.engine.skeleton.post-chain", Anchor::ImageSpace },
		} };

		constexpr std::array kColourTargets{ ColourTarget::kMAIN, ColourTarget::kNORMAL_TAAMASK_SSRMASK, ColourTarget::kNORMAL_TAAMASK_SSRMASK_SWAP,
			ColourTarget::kMOTION_VECTOR, ColourTarget::kSHADOW_MASK, ColourTarget::kLOCAL_MAP_SWAP, ColourTarget::kTEMPORAL_AA_MASK, ColourTarget::kWATER_1,
			ColourTarget::kWATER_2, ColourTarget::kUNDERWATER_MASK };
		constexpr std::array kDepthTargets{ DepthTarget::kMAIN, DepthTarget::kSHADOWMAPS_ESRAM, DepthTarget::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM,
			DepthTarget::kSHADOWMAPS };

		const PlaceInfo& InfoOf(Place a_place) { return kPlaceInfo[static_cast<std::size_t>(a_place)]; }

		bool IsMenuPlace(Place a_place) { return static_cast<std::size_t>(a_place) < kMenuPlaces; }

		/** @brief Whether a place clears a target, whatever the view and slice. */
		bool Clears(Place a_place, const TargetRef& a_target)
		{
			const auto index = a_target.index;
			if (a_target.kind == Targets::Kind::Depth) {
				if (index == DepthTarget::kMAIN)
					return IsMenuPlace(a_place) || a_place == Place::PreDepth || a_place == Place::EngineDraws;
				if (a_place == Place::ShadowView || a_place == Place::PreDepthShadows)
					return index == DepthTarget::kSHADOWMAPS_ESRAM || index == DepthTarget::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM || index == DepthTarget::kSHADOWMAPS;
				return IsMenuPlace(a_place) && index == DepthTarget::kSHADOWMAPS;
			}
			if (a_target.kind != Targets::Kind::Colour)
				return false;
			switch (index) {
			case ColourTarget::kMAIN:
			case ColourTarget::kNORMAL_TAAMASK_SSRMASK:
			case ColourTarget::kNORMAL_TAAMASK_SSRMASK_SWAP:
				return IsMenuPlace(a_place) || a_place == Place::Prepass;
			case ColourTarget::kMOTION_VECTOR:
			case ColourTarget::kLOCAL_MAP_SWAP:
				return IsMenuPlace(a_place);
			case ColourTarget::kSHADOW_MASK:
				return IsMenuPlace(a_place) || a_place == Place::EngineDraws;
			// In the UI stage only the scene's place comes before both of TAA's steps there.
			case ColourTarget::kTEMPORAL_AA_MASK:
				return a_place == Place::MenuScene || a_place == Place::Prepass;
			case ColourTarget::kWATER_1:
			case ColourTarget::kWATER_2:
				return a_place == Place::ImageSpace;
			case ColourTarget::kUNDERWATER_MASK:
				return a_place == Place::PostChain;
			default:
				return false;
			}
		}

		/** @brief A world frame's place for a clear. The water mask clears the main depth's stencil alone, after the opaque draws. */
		std::optional<Place> WorldPlace(const TargetRef& a_target, std::uint32_t a_flags)
		{
			if (a_target.kind == Targets::Kind::Depth && a_target.index == DepthTarget::kMAIN)
				return a_flags == D3D11_CLEAR_STENCIL ? Place::EngineDraws : Place::PreDepth;
			for (auto place = kMenuPlaces; place < kPlaces; ++place)
				if (Clears(static_cast<Place>(place), a_target))
					return static_cast<Place>(place);
			return std::nullopt;
		}

		std::string TargetName(const TargetRef& a_target)
		{
			return a_target.kind == Targets::Kind::Colour ? Targets::Name(a_target) : fmt::format("{}.{}", Targets::Name(a_target), a_target.slice);
		}

		using Colour = std::array<float, 4>;

		struct Value
		{
			std::uint32_t flags = 0;  // a depth target's
			Colour colour{};          // a colour target's
		};

		/** @brief One target at one place: a pass. A colour has one gate entry, a depth one for its depth and one for its stencil. */
		struct ClearSpec
		{
			TargetRef target;
			std::string name;
			FrameAnchors::Texture resource;
			std::uint32_t entry = 0;
			std::uint32_t flags = 0;  // what the depth's format has
			std::shared_ptr<const RunGate> gate;
			std::unique_ptr<org::RunSlots<Colour>> colour = std::make_unique<org::RunSlots<Colour>>();  // each run's

			bool Depth() const { return target.kind == Targets::Kind::Depth; }

			/** @brief Opens the clear for the current run. */
			void Open(const Value& a_value) const
			{
				const org::RunRef run = RunGate::Current();
				if (!Depth()) {
					colour->Store(run, std::make_shared<const Colour>(a_value.colour));
					gate->OpenDraw(run, entry);
					return;
				}
				if (a_value.flags & flags & D3D11_CLEAR_DEPTH)
					gate->OpenDraw(run, entry);
				if (a_value.flags & flags & D3D11_CLEAR_STENCIL)
					gate->OpenDraw(run, entry + 1);
			}

			/** @brief What the run clears, 0 for nothing. A colour's clear counts as D3D11_CLEAR_DEPTH. */
			std::uint32_t OpenFlags(const org::RunRef& a_run) const
			{
				std::uint32_t open = gate->IsOpen(a_run, entry) ? D3D11_CLEAR_DEPTH : 0u;
				if ((flags & D3D11_CLEAR_STENCIL) && gate->IsOpen(a_run, entry + 1))
					open |= D3D11_CLEAR_STENCIL;
				return open;
			}

			Colour ColourOf(const org::RunRef& a_run) const
			{
				const auto value = colour->Find(a_run);
				if (!value)
					RenderGraph::Fatal("engine skeleton", "a colour clear was opened without its colour");
				return *value;
			}
		};

		struct ClearBindings
		{
			org::DeclaredViewToken view;
		};

		struct ClearFrame
		{
			std::shared_ptr<const ClearSpec> spec;
			std::uint32_t width = 0, height = 0;  // the version the frame binds
		};

		/**
		* @brief A clear that the run's commit opened. It is recorded after that commit, so it can use the render pass's load operations: the
		* GPU resets the compression data and writes no pixels.
		*/
		class ClearPass final : public org::TypedRenderGraphPass<ClearPass, ClearFrame, ClearBindings>
		{
		public:
			explicit ClearPass(std::shared_ptr<const ClearSpec> a_spec) :
				spec(std::move(a_spec)) {}

			ClearBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.MayNotWrite();
				const std::uint32_t slice = spec->target.slice;
				org::ResourceResolverAndRange range(*spec->resource.Slot());
				range.range = org::Subresources(spec->resource.Current(), org::Mip(0, 1), org::Slice(slice, 1)).range;
				if (spec->Depth())
					return { a_builder.DepthReadWrite(range, org::DsvView{ .slice = slice }).View() };
				return { a_builder.RenderTarget(range, org::RtvView{ .slice = slice }).View() };
			}

			// The gate decides each run, and Prepare takes the bound version's size.
			void Revision(std::vector<std::uint64_t>&) const {}

			ClearFrame Prepare(const ClearBindings&, const org::PassPrepareContext& a_context) const
			{
				const auto size = spec->resource.PreparedSize(a_context);
				return { spec, size.width, size.height };
			}

			static constexpr bool kRecordKeyedBySkip = true;
			// Record reads only its run, bindings and frame data.
			static constexpr bool kRecordOnWorker = true;

			static bool SkipsAtExecution(const ClearBindings&, const ClearFrame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.spec->OpenFlags(a_recording.Run());
			}

			static std::uint64_t RecordKeyAtExecution(const ClearBindings&, const ClearFrame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto flags = a_frame.spec->OpenFlags(a_recording.Run());
				if (a_frame.spec->Depth() || !flags)
					return flags;
				Util::Fnv1a key;
				for (const auto word : std::bit_cast<std::array<std::uint32_t, 4>>(a_frame.spec->ColourOf(a_recording.Run())))
					key.Mix(word);
				return key.Value();
			}

			static void Record(const ClearBindings& a_bindings, const ClearFrame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& clear = *a_frame.spec;
				const auto flags = clear.OpenFlags(a_recording.Run());
				if (!flags)
					return;
				rhi::ColorAttachment colour{};
				rhi::DepthAttachment depth{};
				rhi::PassBeginInfo begin{};
				begin.width = a_frame.width;
				begin.height = a_frame.height;
				begin.debugName = clear.name.c_str();
				if (clear.Depth()) {
					depth.dsv = a_recording.View(a_bindings.view);
					depth.resource = a_recording.Resolve(a_bindings.view).GetHandle();
					depth.depthLoad = flags & D3D11_CLEAR_DEPTH ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
					depth.depthStore = rhi::StoreOp::Store;
					depth.stencilLoad = flags & D3D11_CLEAR_STENCIL ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
					depth.stencilStore = rhi::StoreOp::Store;
					// The engine's only depth and stencil clear values.
					depth.clear.type = rhi::ClearValueType::DepthStencil;
					depth.clear.depthStencil = { 1.0f, 0 };
					begin.depth = &depth;
				} else {
					colour.rtv = a_recording.View(a_bindings.view);
					colour.resource = a_recording.Resolve(a_bindings.view).GetHandle();
					colour.loadOp = rhi::LoadOp::Clear;
					colour.storeOp = rhi::StoreOp::Store;
					colour.clear.type = rhi::ClearValueType::Color;
					std::ranges::copy(clear.ColourOf(a_recording.Run()), colour.clear.rgba);
					begin.colors = { &colour, 1 };
				}
				auto& commands = a_recording.Commands();
				commands.BeginPass(begin);
				commands.EndPass();
			}

		private:
			std::shared_ptr<const ClearSpec> spec;
		};

		using Specs = std::vector<std::shared_ptr<const ClearSpec>>;

		struct Pending
		{
			std::shared_ptr<const ClearSpec> spec;
			Value value;
		};

		struct SkeletonState
		{
			bool installed = false;
			bool setUp = false;
			// Made once, since the engine's target set is made once and a resize only makes new versions of its textures.
			std::array<Specs, kPlaces> specs;
			std::array<RF::DeclaredClientOf<void>, kPlaces> clients;  // none for the shadow views' place
			std::shared_ptr<const RunGate> shadowGate;                // that place's
			std::atomic<bool> shadowBuilt{ false };                   // the shadow views' graph has its passes
			std::vector<Pending> shadowPending;                       // its clears until that graph's commit
			RF::DeclaredClient depthCopy, opaqueDepthCopy;
			RF::DeclaredClientOf<void> mainCopy;
		};

		SkeletonState& Skel()
		{
			static SkeletonState state;
			return state;
		}

		void SkeletonError(RF::Driver::TapError a_error, std::string_view a_what)
		{
			RF::Driver::NoteTapError(a_error, RF::SegmentId::Count, a_what);
		}

		/** @brief Every target one of the places clears, a depth target's slices one by one. */
		std::vector<TargetRef> KnownTargets()
		{
			std::vector<TargetRef> targets;
			for (const std::uint32_t index : kColourTargets)
				targets.push_back(Targets::Colour(index));
			for (const std::uint32_t index : kDepthTargets) {
				const auto shape = Targets::AdoptedShape(Targets::Depth(index));
				for (std::uint32_t slice = 0; shape.width && slice < shape.depthOrSlices; ++slice)
					targets.push_back(Targets::Depth(index, Targets::View::Texture, slice));
			}
			return targets;
		}

		/** @brief One place's passes, with a gate of their own. */
		Specs MakeSpecs(Place a_place, const std::vector<TargetRef>& a_targets)
		{
			const auto& info = InfoOf(a_place);
			std::vector<std::shared_ptr<ClearSpec>> made;
			std::uint32_t entries = 0;
			for (const auto& target : a_targets) {
				if (!Clears(a_place, target))
					continue;
				auto spec = std::make_shared<ClearSpec>();
				spec->target = target;
				spec->name = fmt::format("{}.{}", info.id, TargetName(target));
				// The menu places are after the upscale, where the scenes draw into the display pair.
				if (IsMenuPlace(a_place))
					spec->resource = Targets::DisplayTwinOf(target);
				if (!spec->resource)
					spec->resource = Targets::Slot(target);
				if (!spec->resource.Slot())
					RenderGraph::Fatal("engine skeleton", fmt::format("{} has no graph texture", TargetName(target)));
				spec->entry = entries++;
				if (spec->Depth()) {
					spec->flags = D3D11_CLEAR_DEPTH;
					if (DxgiFormats::HasStencil(Targets::ViewFormat(Targets::Depth(target.index, Targets::View::Dsv)))) {
						spec->flags |= D3D11_CLEAR_STENCIL;
						++entries;
					}
				}
				made.push_back(std::move(spec));
			}
			const std::shared_ptr<const RunGate> gate = RunGate::Create(info.id, entries);
			for (const auto& spec : made)
				spec->gate = gate;
			return { made.begin(), made.end() };
		}

		/** @brief Puts the slices' clears at the start of the shadow views' graph, before DCLF's own writes. */
		class ShadowExtension final : public org::IRenderGraphExtension
		{
		public:
			void GatherStructuralPasses(org::RenderGraph& a_graph, std::vector<org::ExternalPassDesc>& a_out) override
			{
				const std::uint32_t epoch = a_graph.PassEpochFilter();
				if (RenderGraphRuntime::EpochOf(RenderGraphRuntime::Segment::ShadowView) != epoch)
					return;
				for (const auto& spec : Skel().specs[static_cast<std::size_t>(Place::ShadowView)]) {
					auto desc = org::ExternalPassDesc::Render(spec->name, std::make_shared<ClearPass>(spec));
					desc.RecordAtExecution();
					a_out.push_back(std::move(desc.At(org::ExternalInsertPoint::Begin()).Epoch(epoch)));
				}
				const auto attached = [] { Skel().shadowBuilt.store(true, std::memory_order_release); };
				if (!RenderGraph::Builds::Defer(attached))
					attached();
			}
		};

		/** @brief First in the shadow views' commit. */
		void EpochCommit(RenderGraphRuntime::Segment a_segment)
		{
			auto& state = Skel();
			if (a_segment != RenderGraphRuntime::Segment::ShadowView || !FrameAnchors::IsRenderOwner())
				return;
			state.shadowGate->Close(RunGate::Current());
			for (const auto& pending : state.shadowPending)
				pending.spec->Open(pending.value);
			state.shadowPending.clear();
		}

		/** @brief A place's client. A clear opens its entry before the stage's commit, so the client has no tap. */
		RF::DeclaredClientOf<void> DeclareClears(Place a_place)
		{
			const auto& info = InfoOf(a_place);
			// First at a shared anchor, since the work there writes the targets after.
			const std::int32_t first = info.anchor == Anchor::EngineFrameClear || info.anchor == Anchor::EngineShadowClear ? 0 : std::numeric_limits<std::int32_t>::min();
			return RF::DeclareClient(
				std::string(info.id), [=, anchor = info.anchor](FrameAnchors::ClientDesc& a_client) {
					for (const auto& spec : Skel().specs[static_cast<std::size_t>(a_place)])
						a_client.passes.push_back({ .name = spec->name,
							.anchor = anchor,
							.order = first + static_cast<std::int32_t>(spec->entry),
							.kind = FrameAnchors::PassKind::Render,
							.make = [spec] { return std::static_pointer_cast<org::RenderPass>(std::make_shared<ClearPass>(spec)); },
							.atExecution = true });
					a_client.active = [] { return false; };
					return true;
				});
		}

		std::shared_ptr<const ClearSpec> SpecAt(Place a_place, const TargetRef& a_target)
		{
			const auto& specs = Skel().specs[static_cast<std::size_t>(a_place)];
			const auto found = std::ranges::find_if(specs, [&](const auto& a_spec) {
				return a_spec->target.kind == a_target.kind && a_spec->target.index == a_target.index && a_spec->target.slice == a_target.slice;
			});
			return found == specs.end() ? nullptr : *found;
		}

		/** @brief The place of an open UI stage that takes a clear of the target now. */
		std::optional<Place> OpenMenuPlace(const TargetRef& a_target)
		{
			static constexpr std::array<std::string_view, kMenuPlaces> kIds{ kPlaceInfo[0].id, kPlaceInfo[1].id, kPlaceInfo[2].id };
			const auto place = FrameAnchors::StagePlace(kIds);
			if (place < 0)
				return std::nullopt;
			if (Clears(static_cast<Place>(place), a_target))
				return static_cast<Place>(place);
			return Clears(Place::MenuScene, a_target) ? std::optional(Place::MenuScene) : std::nullopt;
		}

		/** @brief Opens the target's clear at the place where it runs in this frame. Returns why nothing clears it, or nothing when a pass does. */
		std::string_view Take(const TargetRef& a_target, const Value& a_value, const std::function<void()>& a_submitted = {})
		{
			auto& state = Skel();
			const auto stage = [&](Place a_place) {
				const auto spec = SpecAt(a_place, a_target);
				return spec && FrameAnchors::StageInputs(InfoOf(a_place).id, [&] {
					spec->Open(a_value);
					if (a_submitted)
						FrameAnchors::AfterSubmit(a_submitted);
				});
			};
			if (const auto menu = OpenMenuPlace(a_target); menu && stage(*menu))
				return {};
			auto place = WorldPlace(a_target, a_value.flags);
			if (!place || !SpecAt(*place, a_target))
				return "no stage clears it";
			if (*place == Place::ShadowView) {
				if (RF::Driver::Current().sceneDraws && Native::sceneClient.epochsRun() && Native::sceneClient.drawsShadowViews()) {
					// A clear in a stage would run after the views and wipe what they drew.
					if (state.shadowBuilt.load(std::memory_order_acquire)) {
						state.shadowPending.push_back({ SpecAt(*place, a_target), a_value });
					} else {
						static Util::ReasonLog s_lag("[ORG] engine skeleton: a shadow map clear lags (the shadow views' build does not hold it yet); nothing clears it this frame");
						s_lag.Report(TargetName(a_target));
					}
					return {};
				}
				place = Place::PreDepthShadows;
			}
			const auto held = state.clients[static_cast<std::size_t>(*place)].Held(InfoOf(*place).anchor);
			if (!held.Placement().InStage())
				return "no open stage has a place for it";
			if (held.Lagging()) {
				static Util::ReasonLog s_lag("[ORG] engine skeleton: a clear lags (its stage's schedule does not hold the place yet); nothing clears it this frame");
				s_lag.Report(fmt::format("{} at {} ({})", TargetName(a_target), InfoOf(*place).id, FrameAnchors::ReasonName(held.Reason())));
				return {};
			}
			return stage(*place) ? std::string_view{} : "its stage did not take it";
		}

		/** @brief CS's own clear, which must have a place. */
		void Clear(const TargetRef& a_target, const Value& a_value, const std::function<void()>& a_submitted = {})
		{
			const auto why = Skel().setUp ? Take(a_target, a_value, a_submitted) : "the skeleton is not set up";
			if (why.empty())
				return;
			const auto& frame = RF::Driver::Current();
			SkeletonError(RF::Driver::TapError::NotDeclared, fmt::format("a clear of {} (flags {}) in a {} frame{}: {}", TargetName(a_target), a_value.flags,
																 RF::KindName(frame.kind), frame.capture ? " (capture)" : "", why));
		}

		/** @brief A clear that the engine or another plugin makes. False when it is not of an engine target with memory: the caller makes its call. */
		bool TakeSite(const ID3D11View* a_view, const Value& a_value)
		{
			if (!Skel().setUp || !FrameAnchors::IsRenderOwner())
				return false;
			const auto target = Targets::Identify(a_view);
			// kFRAMEBUFFER is the window's. The context drops the clear of an unbacked target.
			if (!target || target->mip || (target->kind == Targets::Kind::Colour && (target->index == ColourTarget::kFRAMEBUFFER || Targets::Unbacked(*target))))
				return false;
			if (const auto why = Take(*target, a_value); !why.empty()) {
				// Such as the book's depth, whose displays test none, and the main depth in a movie's frame, which every later frame clears before
				// its first read.
				static Util::ReasonLog s_dropped("[ORG] engine skeleton: a clear by the engine or another plugin is dropped");
				s_dropped.Report(TargetName(*target), why);
			}
			return true;
		}

		/** @brief A client of one whole copy. A gated copy runs where it is tapped. Any other runs in every frame of its stages, without a tap. */
		RF::DeclaredClientOf<void> DeclareCopy(const char* a_id, Anchor a_anchor, std::int32_t a_order, TargetRef a_source, TargetRef a_target,
			std::shared_ptr<RunGate> a_gate = nullptr)
		{
			return RF::DeclareClient(
				a_id, [=](FrameAnchors::ClientDesc& a_client) {
					AnchorPasses::Builder builder(a_anchor, a_id, a_order, {}, a_gate);
					builder.Add(AnchorPasses::Copy{ .name = "copy",
						.source = Targets::Slot(a_source),
						.target = Targets::Slot(a_target),
						.gate = a_gate ? std::optional(0u) : std::nullopt,
						.mayNotWrite = a_gate != nullptr });
					a_client.passes = builder.TakeOrFatal("engine copies");
					if (a_gate)
						a_client.commit = [a_gate](const FrameAnchors::Point&) { a_gate->OpenDispatch(0, 1); };
					else
						a_client.active = [] { return false; };
					return true;
				});
		}

		constexpr const char* kMainCopyId = "cs.engine.skeleton.main-copy";

		void DeclareCopies()
		{
			auto& state = Skel();
			const auto depth = Targets::Depth(DepthTarget::kMAIN), depthCopy = Targets::Depth(DepthTarget::kPOST_ZPREPASS_COPY);
			// The depth pass's depth, first in the pre-main stage.
			state.depthCopy = DeclareCopy("cs.engine.skeleton.depth-copy", Anchor::EngineDepthCopy, 0, depth, depthCopy);
			// The finished opaque depth, before any deferred pass reads it. The Z-prepass leaves out alpha-tested geometry (rocks, cliffs, road
			// edges), so SSGI, SSS and the composite would see the background there. Water also samples this copy for edge fade and refraction.
			state.opaqueDepthCopy = DeclareCopy("cs.engine.skeleton.opaque-depth-copy", Anchor::DeferredPasses, std::numeric_limits<std::int32_t>::min(), depth, depthCopy);
			// Gated: several stages have a place for it, and the water draws decide which one takes it.
			state.mainCopy = DeclareCopy(kMainCopyId, Anchor::EngineCopy, 0, Targets::Colour(ColourTarget::kMAIN), Targets::ColourCopy(ColourTarget::kMAIN),
				RunGate::Create(kMainCopyId, 1));
		}
	}

	void BeginFrame()
	{
		auto& state = Skel();
		if (!FrameAnchors::IsRenderOwner() || state.shadowPending.empty())
			return;
		// A loading screen cut the last frame short, so its waiting work is abandoned.
		if (!RF::Driver::LoadStartedThisFrame())
			for (const auto& pending : state.shadowPending)
				SkeletonError(RF::Driver::TapError::HostMissing,
					fmt::format("the clear of {} waited for the shadow views until the frame ended; dropped", TargetName(pending.spec->target)));
		state.shadowPending.clear();
	}

	void Setup()
	{
		auto& state = Skel();
		if (state.setUp)
			return;
		if (!state.installed)
			RenderGraph::Fatal("engine skeleton", "its engine hooks are not installed");
		if (!RenderGraphRuntime::Get().IsActive())
			RenderGraph::Fatal("engine skeleton", "the render graph is not active");
		const auto targets = KnownTargets();
		for (std::size_t i = 0; i < kPlaces; ++i) {
			const auto place = static_cast<Place>(i);
			state.specs[i] = MakeSpecs(place, targets);
			if (place != Place::ShadowView)
				state.clients[i] = DeclareClears(place);
		}
		state.shadowGate = state.specs[static_cast<std::size_t>(Place::ShadowView)].front()->gate;
		RenderGraphRuntime::Get().Host()->AddExtension(std::string(InfoOf(Place::ShadowView).id),
			[]() -> std::unique_ptr<org::IRenderGraphExtension> { return std::make_unique<ShadowExtension>(); },
			{ RenderGraphRuntime::EpochOf(RenderGraphRuntime::Segment::ShadowView) });
		RenderGraphRuntime::Get().SetEpochCommitHook(&EpochCommit);
		DeclareCopies();
		state.setUp = true;
		logger::info("[ORG] engine skeleton: on; {} targets' clears and the engine's copies are declared", targets.size());
	}

	void MarkInstalled() { Skel().installed = true; }

	void ClearColour(RE::RENDER_TARGET a_target, const float a_colour[4], std::function<void()> a_submitted)
	{
		Clear(Targets::Colour(a_target), { .colour = { a_colour[0], a_colour[1], a_colour[2], a_colour[3] } }, a_submitted);
	}

	void ClearDepth(RE::RENDER_TARGET_DEPTHSTENCIL a_target, std::uint32_t a_flags, std::uint32_t a_slice)
	{
		Clear(Targets::Depth(a_target, Targets::View::Texture, a_slice), { .flags = a_flags });
	}

	void CopyMain()
	{
		if (Skel().mainCopy.Held(Anchor::EngineCopy).Lagging()) {
			static Util::ReasonLog s_lag("[ORG] engine skeleton: the copy of kMAIN lags (its stage's schedule does not hold it yet); nothing copies this frame");
			s_lag.Report("no place");
			return;
		}
		if (!FrameAnchors::Tap(kMainCopyId))
			SkeletonError(RF::Driver::TapError::NotExecuted, "the copy of kMAIN did not run");
	}

	namespace Sites
	{
		bool TakeColourClear(ID3D11RenderTargetView* a_view, const FLOAT a_colour[4])
		{
			return TakeSite(a_view, { .colour = { a_colour[0], a_colour[1], a_colour[2], a_colour[3] } });
		}

		bool TakeDepthClear(ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
		{
			// The passes clear to the only values the engine uses.
			if (((a_flags & D3D11_CLEAR_DEPTH) && a_depth != 1.0f) || ((a_flags & D3D11_CLEAR_STENCIL) && a_stencil != 0))
				return false;
			return TakeSite(a_view, { .flags = a_flags & kFlagsMask });
		}
	}
}
