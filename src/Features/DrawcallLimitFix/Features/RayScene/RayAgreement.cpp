// The agreement check: rays through the depth pass's pixels against the depth it left, and the structures' census. It says whether
// the ray scene holds what the main view draws, where it draws it.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <memory>
#include <string>
#include <utility>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace AgreementCheck
	{
		constexpr float kNearDistance = 1024.0f;
		// At 1920x1080, and in proportion at other sizes.
		constexpr double kMostFront = 200.0, kFrontPixels = 1920.0 * 1080.0;
		constexpr double kMostAlphaEdge = 2.0;         // percent of the surface pixels
		constexpr double kMostAlphaEdgeWalk = 4.0;     // likewise, with object LOD in view: at its distance a tree's needles are smaller than a pixel
		constexpr std::size_t kFramesPerUndrawn = 10;  // at least, for each frame that never reached the GPU
		constexpr double kLeastSkinShare = 0.002;      // of the pixels: fewer say nothing about a pose
		constexpr double kLeastMovingMatch = 99.9;     // percent of the pixels whose ray hits a moving object that nothing hides

		/** @brief RayAgreementCS.hlsl's constants. */
		struct AgreementConstants
		{
			std::array<float, 16> clipToEye{};
			std::array<float, 3> eye{};
			std::uint32_t placements = 0;
			std::uint32_t size[2] = {};
			std::uint32_t depth = 0, results = 0;
			std::uint32_t stamp = 0;
			float nearDistance = kNearDistance;
			std::uint32_t begin = 0, frame = 0;
		};
		static_assert(sizeof(AgreementConstants) == 112);

		const SetupPrograms::Compute kProgram{ "DCLF ray scene",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RayAgreementCS.hlsl", .constantWords = sizeof(AgreementConstants) / 4 }; }, &Verifying };

		// Words of the results. Must match RayAgreementCS.hlsl.
		enum Word : std::uint32_t
		{
			kStamp,
			kPixels,
			kMatch,
			kFront,
			kEdge,
			kRasterOnly,
			kSky,
			kNearPixels,
			kNearMatch,
			kSampleTotal,
			kActiveInstances,
			kMissingInstances,
			kWaitingInstances,
			kMovingInstances,
			kAlphaEdge,
			kCutoutMatch,
			kMovingPixels,
			kMovingMatch,
			kTileRays,
			kTileHits,
			kFadingPixels,
			kRangedMatch,
			kLodPixels,
			kLodMatch,
			kSkinPixels,
			kSkinMatch,
			kSkinEdge
		};

		enum class Kind : std::uint8_t
		{
			Static,  // everything the main view has is there
			Movers,  // moving objects are where the raster has them. The structures need not be settled.
			Walk,    // the parts of the object LOD shapes that are drawn are there, while they change. Likewise not settled.
			Skins,   // deformed objects have the pose the raster drew, in every one of the frames. Not settled either.
			Budget   // the nearest objects are there, within the budget
		};
		constexpr std::array<std::string_view, 5> kKindNames{ "static", "movers", "walk", "skins", "budget" };  // by Kind
		constexpr std::string_view NameOf(Kind a_kind) { return kKindNames[static_cast<std::size_t>(a_kind)]; }
		/** @brief Whether a check holds only for a scene that nothing changes. */
		constexpr bool NeedsSettled(Kind a_kind) { return a_kind == Kind::Static || a_kind == Kind::Budget; }

		struct Ask
		{
			Kind kind = Kind::Static;
			double leastMatch = 0.0;   // percent of the pixels that are not sky, of the near ones for "budget", of the
									   // pixels whose ray hits a deformed object that nothing hides for "skins"
			std::uint32_t frames = 1;  // one after the other
			std::vector<AgreementResult> results;
			bool traced = false;  // its agreement run was asked for
		};
		std::optional<Ask> ask;  // render thread
		TileHits tileHits;       // likewise

		struct State
		{
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<const ComputeProgram> program;
		};
		struct Frame
		{
			std::shared_ptr<const State> state;
			std::uint32_t width = 0, height = 0;
		};
		struct Bindings
		{
			org::DeclaredViewToken depth, results, frame;
		};

		bool Skips(const Frame& a_frame, const org::PassRecordContext& a_recording)
		{
			return !a_frame.state->resources->checks.Find(a_recording.Run());
		}

		class AgreementPass final : public org::TypedRenderGraphPass<AgreementPass, Frame, Bindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			AgreementPass(std::shared_ptr<const State> a_state, std::shared_ptr<Draws::Resources> a_main) :
				state(std::move(a_state)), main(std::move(a_main)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				a_builder.AccelerationStructureRead(*state->resources->top);
				// A trace reads the bottom level structures too, though the shader names only the top level one.
				a_builder.AccelerationStructureRead(state->resources->buildPage);
				(void)a_builder.ShaderResource(*state->resources->objects);
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements);
				return { a_builder.ShaderResource(main->nativeDepth).View(), a_builder.UnorderedAccess(state->resources->agreement).View(),
					a_builder.ShaderResource(state->resources->frame).View() };
			}
			void Revision(std::vector<std::uint64_t>&) const {}
			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const { return { state, main->width, main->height }; }
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording) { return Skips(a_frame, a_recording); }

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto check = a_frame.state->resources->checks.Find(a_recording.Run());
				if (!check)
					return;
				AgreementConstants constants{ .clipToEye = check->clipToEye, .eye = check->eye, .placements = check->placementsIndex, .size = { static_cast<std::uint32_t>(a_frame.width * check->ratio[0] + 0.5f), static_cast<std::uint32_t>(a_frame.height * check->ratio[1] + 0.5f) }, .depth = a_recording.Index(a_bindings.depth), .results = a_recording.Index(a_bindings.results), .stamp = check->stamp, .begin = 1, .frame = a_recording.Index(a_bindings.frame) };
				const auto dispatch = [&](std::uint32_t a_x, std::uint32_t a_y) {
					a_frame.state->program->Dispatch(a_recording, std::span(reinterpret_cast<const std::uint32_t*>(&constants), sizeof(constants) / 4), a_x, a_y, 1);
				};
				dispatch((kAgreementWords + 63) / 64, 1);
				const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
				a_recording.Commands().Barriers({ {}, {}, { &barrier, 1 } });
				constants.begin = 0;
				dispatch((constants.size[0] + 7) / 8, (constants.size[1] + 7) / 8);
			}

		private:
			std::shared_ptr<const State> state;
			std::shared_ptr<Draws::Resources> main;
		};

		struct CopyBindings
		{
			org::ResourceBindingToken results;
		};
		class AgreementReadbackPass final : public org::TypedRenderGraphPass<AgreementReadbackPass, Frame, CopyBindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			AgreementReadbackPass(std::shared_ptr<const State> a_state, std::shared_ptr<Draws::Resources>) :
				state(std::move(a_state)) {}

			CopyBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.CopySource(state->resources->agreement) };
			}
			void Revision(std::vector<std::uint64_t>&) const {}
			Frame Prepare(const CopyBindings&, const org::PassPrepareContext&) const { return { state }; }
			static bool SkipsAtExecution(const CopyBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording) { return Skips(a_frame, a_recording); }
			static void Record(const CopyBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto check = a_frame.state->resources->checks.Find(a_recording.Run());
				if (!check)
					return;
				a_frame.state->resources->agreementReadback->RecordCopy(a_recording.Commands(), check->region, 0, a_recording.Resolve(a_bindings.results).GetHandle(), 0, kAgreementWords * 4);
				check->recorded.store(true, std::memory_order_release);
			}

		private:
			std::shared_ptr<const State> state;
		};

		double Percent(std::uint64_t a_part, std::uint64_t a_whole) { return a_whole ? 100.0 * static_cast<double>(a_part) / static_cast<double>(a_whole) : 0.0; }

		void LogSamples(const SceneTables& a_tables, const std::vector<std::uint32_t>& a_words)
		{
			for (std::uint32_t i = 0; i < kAgreementSamples; ++i) {
				const auto* sample = a_words.data() + kAgreementCounters + i * kAgreementSampleWords;
				if (!sample[1])
					continue;
				const std::uint32_t slot = sample[1] - 1;
				const bool known = slot < a_tables.objects.size() && IsLive(a_tables, slot) && a_tables.objects[slot].pipelineIndex < a_tables.pipelines.size();
				const auto* pipeline = known ? &a_tables.pipelines[a_tables.objects[slot].pipelineIndex] : nullptr;
				logger::info("[RayScene] agreement: in front at {},{}: slot {} at {:.1f}, the raster at {:.1f} (flags {:08X}, technique {}, raster {:08X}; a cutout's least alpha margin {:.2f}, mip {:.1f})", sample[0] & 0xFFFF,
					sample[0] >> 16, slot, std::bit_cast<float>(sample[2]), std::bit_cast<float>(sample[3]), known ? static_cast<std::uint32_t>(a_tables.objects[slot].flags) : 0u,
					pipeline ? (pipeline->pixelDescriptor >> 24) & 0x3F : 0u, pipeline ? pipeline->rasterFlags : 0u, (sample[4] & 0xFF) / 255.0f, ((sample[4] >> 8) & 0xFF) / 16.0f);
				if (known && IsDeformed(a_tables, slot)) {
					const auto& geometry = a_tables.geometries[a_tables.objects[slot].geometryIndex];
					logger::info("[RayScene] agreement: slot {} is deformed: {} bone rows at {}, stream row {}, partitions {:X}, {} vertices of {} bytes, layout {:016X}", slot,
						BlendsBones(a_tables, slot) ? a_tables.boneRows[slot] : 0u, a_tables.boneOffset[slot], static_cast<std::int32_t>(a_tables.streamRow[slot]), a_tables.skinPartitions[slot],
						VerticesOf(geometry), geometry.vertexStride, geometry.vertexDesc);
				}
			}
		}

		/** @brief Percent of the pixels whose ray hits a deformed object that nothing hides. */
		double SkinMatch(const std::vector<std::uint32_t>& a_words) { return Percent(a_words[kSkinMatch], a_words[kSkinPixels]); }

		void Judge(const Ask& a_ask, const Census& a_census, const AgreementResult& a_result, std::string a_failed)
		{
			constexpr double kMB = 1024.0 * 1024.0;
			const auto& a_words = a_result.words;
			const auto& bodies = a_result.bodies;
			const std::uint32_t surface = a_words[kPixels] - a_words[kSky];
			const double match = Percent(a_words[kMatch], surface), nearMatch = Percent(a_words[kNearMatch], a_words[kNearPixels]);
			const std::uint32_t built = a_census.built + a_census.compacting + a_census.ready;
			const std::uint32_t eligible = a_census.verdicts[0];
			std::string failed = std::move(a_failed);
			const auto need = [&](bool a_holds, std::string_view a_what) {
				if (!a_holds)
					failed += fmt::format("{}{}", failed.empty() ? "; failed: " : ", ", a_what);
			};
			need(a_words[kPixels] != 0, "no pixels");
			need(a_words[kFront] <= kMostFront * a_words[kPixels] / kFrontPixels, "front");
			need(eligible > 0 && a_words[kActiveInstances] > 0, "no instances");
			need(built > 0, "no structures");
			need(!a_census.refused, "refused");
			need(100.0 * a_words[kAlphaEdge] <= (a_ask.kind == Kind::Walk ? kMostAlphaEdgeWalk : kMostAlphaEdge) * surface, "alpha edge");
			if (a_ask.kind == Kind::Movers) {
				need(a_words[kMovingInstances] > 0, "nothing moves");
				need(a_words[kMovingPixels] > 0, "no moving pixels");
				need(Percent(a_words[kMovingMatch], a_words[kMovingPixels]) >= kLeastMovingMatch, "moving match");
				need(match >= a_ask.leastMatch, "match");
			} else if (a_ask.kind == Kind::Walk) {
				need(a_census.severalRanges > 0, "no object of several ranges");
				need(a_words[kLodMatch] > 0, "no object LOD in view");
				need(!a_census.uncoveredFrames, "a hole while ranges changed");
				need(a_census.rangeChanges > 0, "no ranges changed");
				need(match >= a_ask.leastMatch, "match");
			} else if (a_ask.kind == Kind::Skins) {
				need(a_words[kSkinPixels] >= kLeastSkinShare * a_words[kPixels], "too few pixels of deformed objects");
				need(SkinMatch(a_words) >= a_ask.leastMatch, "skin match");
				need(!bodies.late, "an old pose");
				need(!bodies.noRoom, "a deformed object without a structure");
			} else if (a_ask.kind == Kind::Budget) {
				need(a_census.pending > 0, "nothing over the budget");
				need(a_words[kNearPixels] != 0, "no near pixels");
				need(nearMatch >= a_ask.leastMatch, "near match");
				need(a_census.arenaBytes + a_census.buildUsed <= BudgetBytes(), "budget");
			} else {
				need(built == a_census.geometries, "built");
				need(!a_words[kMissingInstances], "missing");
				need(a_census.ready == built, "compacted");
				need(!a_census.pending, "pending");
				need(match >= a_ask.leastMatch, "match");
			}
			const auto line = fmt::format(
				"[RayScene] VERIFY {} {}: match {:.2f}% (least {:.2f}%), near match {:.2f}%, bvhFront {} px, edge {} px, alphaEdge {} px, rasterOnly {} px, fading {} px, sky {} px of {}, "
				"cutouts match {} px, movers match {} of {} px, ranges match {} px, object LOD match {} of {} px; instances {} eligible, {} active, {} missing, {} without their texture, {} moving; blas {} of {} built, {} compacted, {} refused, pendingOverBudget {}; {:.1f} MB built, {:.1f} MB compacted, "
				"{:.1f} of {:.1f} MB of pages, {:.1f} MB in the build page; skins match {} of {} px ({:.2f}%, the worst of {} frames), skinEdge {} px, {} deformed objects, {} posed, {} with an old pose, {} without a structure, {} vertices, {} triangles, {:.1f} MB of structures, {:.1f} MB of positions; object LOD {} structures ({} structures of several ranges), {:.1f} MB compacted; {} range changes, {} stand-ins now, {} by runs, {} holes{}",
				failed.empty() ? "PASS" : "FAIL", NameOf(a_ask.kind), match, a_ask.leastMatch, nearMatch, a_words[kFront], a_words[kEdge], a_words[kAlphaEdge], a_words[kRasterOnly],
				a_words[kFadingPixels], a_words[kSky], a_words[kPixels], a_words[kCutoutMatch], a_words[kMovingMatch], a_words[kMovingPixels], a_words[kRangedMatch], a_words[kLodMatch], a_words[kLodPixels], eligible, a_words[kActiveInstances], a_words[kMissingInstances],
				a_words[kWaitingInstances], a_words[kMovingInstances], built, a_census.geometries, a_census.ready, a_census.refused, a_census.pending,
				a_census.builtBytes / kMB, a_census.compactedBytes / kMB, a_census.arenaUsed / kMB, a_census.arenaBytes / kMB, a_census.buildUsed / kMB,
				a_words[kSkinMatch], a_words[kSkinPixels], SkinMatch(a_words), a_ask.frames, a_words[kSkinEdge], bodies.objects, bodies.posed, bodies.late, bodies.noRoom, bodies.vertices, bodies.triangles,
				bodies.structureBytes / kMB, bodies.positionBytes / kMB, a_census.objectLods, a_census.severalRanges, a_census.objectLodBytes / kMB, a_census.rangeChanges, a_census.standIns, a_census.standInFrames, a_census.uncoveredFrames, failed);
			if (failed.empty())
				logger::info("{}", line);
			else
				logger::error("{}", line);
		}

		void LogFrames(const std::vector<AgreementResult>& a_results)
		{
			std::string line;
			for (const auto& result : a_results)
				line += fmt::format(" {:.2f}", SkinMatch(result.words));
			logger::info("[RayScene] agreement: the skins' match by frame:{}", line);
			std::string front;
			for (std::size_t i = 0; i < a_results.size(); ++i)
				if (a_results[i].words[kFront])
					front += fmt::format(" {} px in frame {},", a_results[i].words[kFront], i + 1);
			if (!front.empty())
				logger::info("[RayScene] agreement: in front of the raster:{} of {}", front, a_results.size());
		}

		/** @brief Once the structures settled, one frame with the agreement pass answers the check. */
		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind != Api::CommitKind::Depth || !ask)
				return;
			const auto resources = ResourcesOf(a_commit.scene);
			if (!resources) {
				logger::error("[RayScene] VERIFY FAIL {}: the ray scene is unavailable", NameOf(ask->kind));
				ask.reset();
				return;
			}
			if (!ask->traced) {
				if (!NeedsSettled(ask->kind) || TakeCensus().settled)
					ask->traced = AskAgreement(ask->frames);
				return;
			}
			bool done = false;
			for (auto& result : TakeAgreements(*resources, done))
				ask->results.push_back(std::move(result));
			if (!done)
				return;
			// Asked again when no frame was drawn, or when the scene moved on while the run was out: what it saw was not settled.
			const auto census = TakeCensus();
			const bool drawn = std::ranges::any_of(ask->results, [](const AgreementResult& a_result) { return !a_result.words.empty(); });
			if (!drawn || (NeedsSettled(ask->kind) && !census.settled)) {
				ask->traced = false;
				ask->results.clear();
				return;
			}
			std::string failed;
			for (std::size_t i = 1; i < ask->results.size(); ++i)
				if (ask->results[i].stamp != ask->results[i - 1].stamp + 1) {
					failed = fmt::format("; failed: frames left out between runs {} and {}", ask->results[i - 1].stamp, ask->results[i].stamp);
					break;
				}
			if (const auto undrawn = std::erase_if(ask->results, [](const AgreementResult& a_result) { return a_result.words.empty(); })) {
				logger::info("[RayScene] agreement: {} of the frames were not drawn", undrawn);
				if (undrawn * kFramesPerUndrawn > ask->results.size())
					failed += fmt::format("{}too many frames not drawn", failed.empty() ? "; failed: " : ", ");
			}
			const auto& worst = *std::ranges::min_element(ask->results, {}, [&](const AgreementResult& a_result) { return ask->kind == Kind::Skins ? SkinMatch(a_result.words) : 0.0; });
			if (ask->kind == Kind::Skins) {
				LogFrames(ask->results);
				const auto& front = *std::ranges::max_element(ask->results, {}, [](const AgreementResult& a_result) { return a_result.words[kFront]; });
				if (&front != &worst)
					LogSamples(a_commit.tables, front.words);
			}
			tileHits = { worst.words[kTileRays], worst.words[kTileHits] };
			LogSamples(a_commit.tables, worst.words);
			Judge(*ask, census, worst, std::move(failed));
			ask.reset();
		}

		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup)
		{
			auto resources = ResourcesOf(a_setup.scene);
			if (!resources)
				return nullptr;
			auto state = std::make_shared<State>();
			state->resources = std::move(resources);
			state->program = kProgram.Get();
			return state;
		}

		template <class Pass>
		std::shared_ptr<org::RenderPass> Make(const Api::PassContext& a_context)
		{
			auto state = a_context.State<State>();
			return state ? std::make_shared<Pass>(std::move(state), a_context.Main()) : nullptr;
		}

		template <class Pass>
		void RegisterPass(Api::InstallContext& a_context, std::string_view a_key, std::string_view a_name, Api::PassKind a_kind)
		{
			a_context.RegisterPass({ .key = a_key, .passName = a_name, .kind = a_kind, .make = &Make<Pass>, .setup = Verifying() ? &Setup : nullptr, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = &Verifying });
		}
	}

	void RegisterAgreement(Api::InstallContext& a_context)
	{
		AgreementCheck::RegisterPass<AgreementCheck::AgreementPass>(a_context, "ray-scene.agreement", "cs.dclf.ray-scene.agreement", Api::PassKind::Compute);
		AgreementCheck::RegisterPass<AgreementCheck::AgreementReadbackPass>(a_context, "ray-scene.agreement-readback", "cs.dclf.ray-scene.agreement-readback", Api::PassKind::Copy);
		if (Verifying())
			a_context.RegisterCommitHook({ .name = "ray scene agreement", .commit = &AgreementCheck::Commit });
	}

	bool AskVerify(const std::string& a_arg, std::string& a_error)
	{
		const auto colon = a_arg.find(':');
		const auto name = a_arg.substr(0, colon);
		using AgreementCheck::Kind;
		const auto kind = std::ranges::find(AgreementCheck::kKindNames, name);
		AgreementCheck::Ask made{ .kind = static_cast<Kind>(kind - AgreementCheck::kKindNames.begin()) };
		if (kind == AgreementCheck::kKindNames.end()) {
			a_error = fmt::format("'{}' is not a ray scene check: smoke, static[:<least match %>], movers[:<least match %>], walk[:<least match %>], skins[:<least match %>[:<frames>]], budget[:<least near match %>]", a_arg);
			return false;
		}
		if (colon != std::string::npos) {
			const auto* const end = a_arg.data() + a_arg.size();
			const auto [at, error] = std::from_chars(a_arg.data() + colon + 1, end, made.leastMatch);
			const char* last = at;
			if (error == std::errc{} && at != end && *at == ':' && made.kind == Kind::Skins)
				last = std::from_chars(at + 1, end, made.frames).ptr;
			if (error != std::errc{} || last != end || !made.frames) {
				a_error = fmt::format("'{}' has no share after its colon", a_arg);
				return false;
			}
		}
		AgreementCheck::ask = std::move(made);
		return true;
	}

	TileHits LastTileHits() { return AgreementCheck::tileHits; }

	bool VerifyAnswered() { return !AgreementCheck::ask; }
}
