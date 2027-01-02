// A pass for each step of RenderWorldPostProcess (SE 100430 / AE 107148), in the engine's order. NativePost.cpp stages them.
// The chain works in place on two images: kMAIN before the tonemap and the final target after it. An effect that cannot write the image it reads
// draws into a scratch target, and a copy puts the result back. So a missing effect leaves the image as the step before it left it.

#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "Deferred.h"
#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/Targets/DisplayFill.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "EnginePorts/UiTargets.h"
#include "Features/PostProcessing.h"
#include "Features/PostProcessing/PostProcessingPasses.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RasterProgram.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "State.h"

#include <OpenRenderGraph/Host/HostOptions.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		constexpr std::array<PostPart, 3> kChainParts{ PostPart::Composites, PostPart::Hdr, PostPart::Final };

		/**
		* @brief TAA and the depth of field cannot write the image they read. Direct, they draw into the LDR scratch and a copy puts it back. Routed, the
	* tonemap draws into the scratch, and the first of them reads that into the final target. A build holds one routing of the tonemap and TAA. The
	* direct depth of field is in both, since only a frame's first composite can be routed.
	*/
		namespace ChainRoute
		{
			constexpr std::uint8_t kAny = 0;
			constexpr std::uint8_t kDirect = 1;
			constexpr std::uint8_t kRouted = 2;
			constexpr std::uint8_t kDofRouted = 3;  // only in a routed build without TAA
		}

		std::string ChainGroupName(std::uint8_t a_group)
		{
			using namespace ChainGroup;
			if (a_group >= kPreSlot && a_group < kLdrSlot)
				return fmt::format("slot {} before the tonemap", a_group - kPreSlot);
			if (a_group >= kLdrSlot && a_group < kHdrCopy)
				return fmt::format("slot {} after the tonemap", a_group - kLdrSlot + 3);
			if (a_group >= kBloom && a_group < kTonemap)
				return fmt::format("bloom radius index {}", a_group - kBloom);
			constexpr std::array<std::pair<std::uint8_t, const char*>, 11> kNames{ {
				{ kComposite, "the VL composite" },
				{ kHdrCopy, "the HDR copy" },
				{ kHdr, "the HDR effect" },
				{ kHdrLum, "the last luminance level" },
				{ kHdrAdapt, "the light adaptation" },
				{ kTonemap, "the tonemap" },
				{ kTonemapFade, "the tonemap's fade form" },
				{ kTaa, "TAA" },
				{ kScreenshot, "the screenshot copy" },
				{ kCapture, "the frozen background's copy" },
				{ kLensFlare, "the lens flares" },
			} };
			for (const auto& [group, name] : kNames)
				if (group == a_group)
					return name;
			return fmt::format("group {}", a_group);
		}

		struct Temporal
		{
			bool taa = false, taaWater = false;
		};

		/**
		* @brief The temporal steps that can run. The histories of the others are one texel, so no build may hold a pass that writes them. Without
		* Upscaling the game's setting decides, which nothing here follows.
		*/
		template <class Values>
		Temporal TemporalOf(const Values& a_values)
		{
			const auto shape = a_values.Get(Frame::Vars::EngineImageSpace());
			const bool taa = !globals::features::upscaling.loaded || a_values.Get(Frame::Vars::UpscaleMethod()) == Frame::Vars::Upscaler::TAA;
			return { .taa = taa, .taaWater = taa && shape.taaWater };
		}

		/** @brief None while the engine is not ready. */
		template <class Values>
		std::optional<ChainKey> ChainKeyOf(const Values& a_values)
		{
			const auto shape = ReadyShape(a_values);
			if (!shape)
				return std::nullopt;
			const auto temporal = TemporalOf(a_values);
			return ChainKey{ a_values.Get(Frame::Vars::DisplaySize()), Frame::Vars::WorldSize(a_values), Engine::UiTargets::With(a_values.Get(Frame::Vars::HdrEnabled())).hdr,
				shape->luminanceLevels, shape->effects, shape->states, temporal.taa, temporal.taaWater, shape->ldrSlots,
				Engine::Targets::DisplayFill::WorldAtDisplaySize(a_values) && a_values.Get(Frame::Vars::UpscaleMethod()) <= Frame::Vars::Upscaler::TAA,
				PostProcessingPasses::PostsScene(a_values) };
		}

		/** @brief a_target when the engine made it, else a_full. TAA's water targets exist only with bTAAWater at boot. */
		std::int32_t OwnedLike(std::int32_t a_target, std::int32_t a_full, const Frame::Inputs* a_in = ProgramInputs())
		{
			D3D11_TEXTURE2D_DESC desc{};
			return OwnedDescLike(a_target, desc, a_in) ? a_target : a_full;
		}

		/**
		* @brief The chain groups on for post fields read at Begin. Groups the engine can start later stay on. A group that is on but not drawn costs
		* nothing, as its passes are gated.
		*/
		std::array<bool, ChainGroup::kCount> ChainGroupsOn(const PostChain::PostFields& a_post)
		{
			std::array<bool, ChainGroup::kCount> on{};
			on[ChainGroup::kComposite] = true;
			// On for the lights the frame sees, which Begin cannot know.
			on[ChainGroup::kLensFlare] = true;
			for (std::uint32_t slot = 0; slot < Slot::kCount; ++slot) {
				if (a_post.slots >> slot & 1u)
					on[SlotGroup(slot, a_post.ldr && Slot::AfterTonemap(slot))] = true;
			}
			on[ChainGroup::kHdrCopy] |= !a_post.hdr;
			on[ChainGroup::kHdr] |= a_post.hdr;
			on[ChainGroup::kBloom + (std::min)(a_post.bloom, std::uint8_t{ 6 })] |= a_post.hdr;
			on[ChainGroup::kTaa] |= a_post.taa;
			// A save can ask for it after Begin.
			on[ChainGroup::kScreenshot] = true;
			// The capture frame is only known at its own Begin, too late for a build.
			on[ChainGroup::kCapture] = true;
			// A background-freezing menu starts its radial blur in the capture frame itself.
			on[SlotGroup(Slot::kRadialBlur, a_post.ldr)] = true;
			// Refraction turns on when a refracting object is drawn.
			on[SlotGroup(Slot::kRefraction, false)] = true;
			// The tonemap form and the last luminance form are picked late, so both stay on. So does the game's tonemap while Effects11 owns it: a
			// frame that Effects11's chain lags draws it (FxRuntime::RanThisFrame).
			on[ChainGroup::kHdrLum] |= a_post.hdr;
			on[ChainGroup::kHdrAdapt] |= a_post.hdr;
			on[ChainGroup::kTonemap] |= a_post.hdr;
			on[ChainGroup::kTonemapFade] |= a_post.hdr;
			return on;
		}

		/**
		* @brief A key routes when the frame has TAA, or a depth of field after the tonemap, with the HDR effect and CS's tonemap. A frame uses the
		* routing its build holds.
		*/
		bool ChainRouted(const StepPart& a_part, const PostChain::PostFields& a_post, bool a_key)
		{
			const bool ldrDof = a_post.ldr && (a_post.slots >> 3 & 1u);
			const bool wanted = (a_post.taa || ldrDof) && a_post.hdr && !a_post.effects11;
			if (a_key)
				return wanted;
			std::optional<bool> routed, direct;
			for (std::uint32_t entry = 0; entry < a_part.count && (!routed || !direct); ++entry) {
				if (a_part.route[entry] != ChainRoute::kDirect && a_part.route[entry] != ChainRoute::kRouted)
					continue;
				auto& known = a_part.route[entry] == ChainRoute::kRouted ? routed : direct;
				if (!known)
					known = FrameAnchors::DescribedBuildHasRow(a_part.rowBase + entry);
			}
			if (!routed || !direct)
				return wanted;
			return *routed && (wanted || !*direct);
		}

		/** @brief Variants picked late, such as the parities, are all on. TAA only gets the history that the described slot's parity selects. */
		void ChainRows(const StepPart& a_part, std::array<std::uint64_t, 4>& a_rows)
		{
			const auto& post = PostChain::Current();
			const bool key = FrameAnchors::DescribingKey();
			auto on = ChainGroupsOn(post);
			// The world map's passes and the full-screen blur stay in every build, so opening the map or a menu that blurs the world asks for none.
			// The map's passes only use textures the stage always has. The blur adds two of its own, which can share the memory of other transients.
			if (key) {
				on[SlotGroup(Slot::kWorldMap, false)] = true;
				on[SlotGroup(Slot::kFullScreenBlur, post.ldr)] = true;
			}
			const bool routed = ChainRouted(a_part, post, key);
			for (std::uint32_t entry = 0; entry < a_part.count; ++entry) {
				const auto group = a_part.group[entry];
				if (!on[group])
					continue;
				const auto route = a_part.route[entry];
				if (route == ChainRoute::kDofRouted ? !routed || post.taa : route != ChainRoute::kAny && (route == ChainRoute::kRouted) != routed)
					continue;
				// A frame slot writes one history and reads the other.
				if (group == ChainGroup::kTaa && !key && !a_part.copy[entry] && a_part.keys[entry].variant.parity != FrameAnchors::DescribedParity())
					continue;
				const auto row = a_part.rowBase + entry;
				if (row < 256)
					a_rows[row / 64] |= 1ull << (row % 64);
			}
		}

		/**
		* @brief A transient of the engine target's size in the build's revision and its RTV format, so a texel copy works. Fatal when it cannot be
		* made.
		*/
		void MakeTransientLike(OwnedTarget& a_out, std::int32_t a_like, std::string_view a_name)
		{
			const auto import = ImportOf(ImportOfName(a_like));
			if (!import || !import.Width() || !import.Height())
				RenderGraph::Fatal("ImageSpace", fmt::format("the texture {} is made like target {}, which has no import", a_name, a_like));
			D3D11_RENDER_TARGET_VIEW_DESC view{};
			if (a_like & kHdrSceneOutput)
				view.Format = Engine::UiTargets::With(true).sceneFormat;
			else if (auto* rtv = REX::W32::AsReal(globals::game::renderer->GetRuntimeData().renderTargets[IndexOfName(a_like)].RTV))
				rtv->GetDesc(&view);
			else
				RenderGraph::Fatal("ImageSpace", fmt::format("the texture {} is made like target {}, which has no RTV", a_name, a_like));
			D3D11_TEXTURE2D_DESC desc{};
			std::tie(desc.Width, desc.Height) = StepOutputExtent(StepTexture::Engine(a_like), import);
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = view.Format;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
			// A texel copy needs texels of the same size.
			const auto bytes = rhi::FormatByteSize(rhi::helpers::ToRHI(view.Format));
			if (!bytes || bytes != rhi::FormatByteSize(import.Format()))
				RenderGraph::Fatal("ImageSpace", fmt::format("{}: target {}'s view format {} and its import's format {} differ in size; no copy between them",
													 a_name, a_like, static_cast<std::uint32_t>(view.Format), static_cast<std::uint32_t>(import.Format())));
			MakeTransient(a_out, desc, a_name);
			a_out.format = RtvFormatOf(a_like, import);
		}

		/**
		* @brief Render thread. Null while the build's revision has no program: the build is then dropped, and the next revision makes it again
		* (StepGroup::For).
		*/
		std::shared_ptr<const RasterProgram> CaptureProgram(rhi::Format a_format)
		{
			return SpecProgram(CapturePrograms(), a_format);
		}

		/** @brief A drawn step, or a copy (desc.name only). */
		struct ChainStep
		{
			std::uint8_t part = 0;
			std::uint8_t group = 0;
			StepKey key;
			StepDesc desc;
			bool final = false;    // it writes the scratch target, which its group's next copy puts back
			bool copy = false;     // a copy of the scratch target back into its image
			bool ldr = false;      // a copy back into the final target, else kMAIN
			bool capture = false;  // the frozen background's copy into kMENUBG
			bool through = false;  // the pass-through copy of a routed build (ChainRoute)
			std::uint8_t route = ChainRoute::kAny;
		};

		/**
		* @brief The post chain's steps for a build, in the engine's order. Each Add appends one part of the chain. Part 0 is the composites
		* client's, part 1 the pre-tonemap client's and part 2 the final client's (kChainParts).
		*/
		class ChainStepList
		{
		public:
			ChainStepList(const ChainSteps& a_chain, const ChainKey& a_key) :
				chain(a_chain), key(a_key), kFinal(a_key.Final()) {}

			/** @brief Part 0. */
			void AddLensFlares()
			{
				// SE 100274, before the composites. The visibility pass writes a texel per light. One sprite pass draws all the frame's sprites
				// additively into kMAIN, each from its own latch record (StageLensFlares).
				// The visibility pass writes one channel of kLENSFLAREVIS a frame, in turn (write mode 5 + c). The sprites weigh the channels by
				// how many frames in a row their flare was seen.
				for (std::uint16_t c = 0; c < 4; ++c) {
					StepDesc v{ .name = fmt::format("lensflare.visibility.c{}", c), .output = Engine(T::kLENSFLAREVIS), .blend = PackBlend(0, 0, 5u + c, 0) };
					v.Read(0, mainDepth, kPoint);
					Add(0, ChainGroup::kLensFlare, WorldScope::LensFlare, E::ISLensFlareVisibility, { .index = c }, std::move(v));
				}
				// The sprite texture is clamped and trilinear (BSLensFlare's constructor). t1 is read by Load.
				StepDesc s{ .name = "lensflare.sprites", .output = Engine(T::kMAIN), .blend = PackBlend(5, 0, 2, 0), .latched = 0b01 };
				s.inputs[1] = Engine(T::kLENSFLAREVIS);
				s.samplers[0] = { 0, 2 };
				Add(0, ChainGroup::kLensFlare, WorldScope::LensFlare, E::ISLensFlare, {}, std::move(s));
			}

			/** @brief Part 0. */
			void AddComposites()
			{
				// AE 107213, at the render size. t0 is the VL of the frame's parity.
				for (std::uint16_t p = 0; p < 2; ++p) {
					StepDesc d{ .name = fmt::format("composite.vl.p{}", p), .output = Engine(T::kMAIN), .blend = PackBlend(5, 0, 2, 0), .area = StepArea::Render };
					d.Read(0, Engine(T::kIMAGESPACE_VOLUMETRIC_LIGHTING + p), kLinear);
					Add(0, ChainGroup::kComposite, WorldScope::Composite, E::ISCompositeVolumetricLighting, { .parity = p }, std::move(d));
				}
			}

			/** @brief Part 1. */
			void AddPreTonemapSlots()
			{
				Single(Slot::kWorldMap, false, E::ISWorldMap, "worldmap", kLinear, displayDepth, kPoint, StepArea::Render);
				Single(Slot::kWorldMap, false, E::ISWorldMapNoSkyBlur, "worldmap.nosky", kLinear, displayDepth, kPoint, StepArea::Render);
				SlotCopy(Slot::kWorldMap, false, "worldmap");
				Single(Slot::kRefraction, false, E::ISRefraction, "refraction", kLinear, Engine(T::kREFRACTION_NORMALS), kPoint, StepArea::Render);
				SlotCopy(Slot::kRefraction, false, "refraction");
				if (key.refractionDirect) {
					// Refraction writes every texel, so from kMAIN it needs no scratch target.
					StepDesc d{ .name = "refraction.direct", .output = displayMain, .area = StepArea::Render };
					d.Read(0, Engine(T::kMAIN), kLinear);
					d.Read(1, Engine(T::kREFRACTION_NORMALS), kPoint);
					AddSlot(Slot::kRefraction, false, E::ISRefraction, { .direct = true }, std::move(d));
				}
				Single(Slot::kFxaa, false, E::ISFXAA, "fxaa", kLinear);
				SlotCopy(Slot::kFxaa, false, "fxaa");
				if (!key.ldrSlots)
					AddBlurs(false);
			}

			/** @brief Part 1. */
			void AddHdrCopy()
			{
				// For the HDR switch 513463 / 391301 off.
				StepDesc d{ .name = "hdr.copy", .output = Engine(kFinal), .area = StepArea::Render };
				d.inputs[0] = displayMain;
				Add(1, ChainGroup::kHdrCopy, WorldScope::HdrCopy, E::ISCopy, {}, std::move(d));
			}

			/** @brief Part 1. */
			void AddHdr()
			{
				// The luminance targets stay the engine's because DCLF's character light reads them.
				StepDesc d{ .name = "hdr.downsample", .output = Engine(T::kHDR_DOWNSAMPLE0) };
				d.Read(0, displayMain, kLinear);
				Add(1, ChainGroup::kHdr, WorldScope::Hdr, E::ISHDRDownSample4, {}, std::move(d));
				AddHdrSteps({}, key.levels, { .adapted = { Owned(chain.adapt[0]), Owned(chain.adapt[1]) }, .bloomSwap = Owned(chain.bloomSwap), .bloom = Owned(chain.bloom) },
					[&](const HdrStep& a_step, StepDesc a_desc) { Add(1, a_step.group, a_step.key.scope, a_step.key.effect, a_step.key.variant, std::move(a_desc)); });
			}

			/** @brief Part 2. */
			void AddTonemaps()
			{
				// t0 bloom, t1 kMAIN or the scene Post Processing left in chain.posted, t2 adapted luminance of the frame's parity.
				for (const bool posted : { false, true }) {
					if (posted && !key.posted)
						continue;
					for (const bool routed : { false, true })
						for (const bool fade : { false, true })
							for (std::uint16_t p = 0; p < 2; ++p) {
								StepDesc d{ .name = fmt::format("tonemap{}.p{}{}{}", fade ? ".fade" : "", p, routed ? ".taa" : "", posted ? ".posted" : ""),
									.output = routed ? Scratch(true) : Engine(kFinal),
									.area = StepArea::Render };
								d.Read(0, Owned(chain.bloom), kLinear);
								d.inputs[1] = posted ? Owned(chain.posted) : displayMain;
								d.Read(2, Owned(chain.adapt[p]), kLinear);
								Add(2, fade ? ChainGroup::kTonemapFade : ChainGroup::kTonemap, WorldScope::Tonemap, fade ? E::ISHDRTonemapBlendCinematicFade : E::ISHDRTonemapBlendCinematic,
									{ .parity = p, .routed = routed, .posted = posted }, std::move(d));
								steps.back().route = routed ? ChainRoute::kRouted : ChainRoute::kDirect;
							}
				}
			}

			/** @brief Part 2. */
			void AddTaa()
			{
				if (key.taa)
					AddTaaSteps();
				// For a routed frame where nothing read the scratch into the final target.
				steps.push_back({ .part = 2, .group = ChainGroup::kTonemap, .key = { WorldScope::None, E::ISCopy }, .desc = { .name = "taa.through" }, .copy = true, .ldr = true, .through = true, .route = ChainRoute::kRouted });
			}

			void AddTaaSteps()
			{
				// CS's history pair replaces kTEMPORAL_AA_ACCUMULATION_1/2. t2 motion vectors, t3 depth, t4 TAA mask, t5 the frame's normals target.
				// The water form (bTAAWater) replaces the world form.
				for (const bool routed : { false, true }) {
					for (const bool water : { false, true }) {
						if (water && !key.taaWater)
							continue;
						for (std::uint16_t h = 0; h < 2; ++h)
							for (std::uint16_t n = 0; n < 2; ++n) {
								StepDesc d{ .name = fmt::format("taa{}.h{}.n{}{}", water ? ".water" : "", h, n, routed ? ".routed" : ""),
									.output = routed ? Engine(kFinal) : Scratch(true),
									.output1 = Owned(chain.taaHistory[h]) };
								d.inputs[0] = routed ? Scratch(true) : Engine(kFinal);
								d.Read(1, Owned(chain.taaHistory[1 - h]), kLinear);
								d.inputs[2] = Engine(T::kMOTION_VECTOR);
								d.inputs[3] = displayDepth;
								d.Read(4, Engine(T::kTEMPORAL_AA_MASK), kWrapPoint);
								d.Read(5, Engine(n ? T::kNORMAL_TAAMASK_SSRMASK_SWAP : T::kNORMAL_TAAMASK_SSRMASK), kWrapPoint);
								if (water) {
									// At history parity h the engine writes kTEMPORAL_AA_WATER_1 + h and reads the other, wrapped and linear.
									d.output2 = Owned(chain.taaWaterHistory[h]);
									d.Read(6, Owned(chain.taaWaterHistory[1 - h]), { 3, 1 });
								}
								Add(2, ChainGroup::kTaa, WorldScope::Taa, water ? E::ISTemporalAA_Water : E::ISTemporalAA,
									{ .parity = h, .normals = n, .routed = routed }, std::move(d), !routed);
								steps.back().route = routed ? ChainRoute::kRouted : ChainRoute::kDirect;
							}
					}
					if (!routed) {
						CopyBack(2, ChainGroup::kTaa, true, "taa.copyback");
						steps.back().route = ChainRoute::kDirect;
					}
				}
			}

			/** @brief Part 2. */
			void AddScreenshot()
			{
				// As the engine does, copies the final target after TAA and before the post-tonemap slots.
				StepDesc d{ .name = "screenshot", .output = Engine(T::kSAVE_GAME_SCREENSHOT) };
				d.inputs[0] = Engine(kFinal);
				Add(2, ChainGroup::kScreenshot, WorldScope::Screenshot, E::ISCopy, {}, std::move(d));
			}

			/** @brief Part 2 (usesLDR). */
			void AddPostTonemapSlots()
			{
				if (key.ldrSlots)
					AddBlurs(true);
			}

			/** @brief Last in part 2, where the image is final. */
			void AddCapture()
			{
				steps.push_back({ .part = 2, .group = ChainGroup::kCapture, .key = { WorldScope::None, E::ISCopy }, .desc = { .name = "capture.menubg" }, .capture = true });
			}

			std::vector<ChainStep> steps;

		private:
			using E = Effects;
			using T = RE::RENDER_TARGET;
			static constexpr StepSampler kPoint{ 0, 0 }, kLinear{ 0, 1 }, kWrapPoint{ 3, 0 };

			static StepTexture Engine(std::int32_t a_target, std::uint32_t a_mip = AnchorPasses::kAllMips)
			{
				return StepTexture::Engine(a_mip == AnchorPasses::kAllMips ? a_target : WithMip(a_target, a_mip));
			}

			static StepTexture Owned(const OwnedTarget& a_target) { return StepTexture::Owned(a_target); }

			/** @brief The image a slot works on. */
			StepTexture Image(bool a_ldr) const { return a_ldr ? Engine(kFinal) : displayMain; }

			/** @brief For an effect that cannot write its image. */
			StepTexture Scratch(bool a_ldr) const { return Owned(a_ldr ? chain.ldrScratch : chain.hdrScratch); }

			void Add(std::uint8_t a_part, std::uint8_t a_group, WorldScope a_scope, E::ImageSpaceEffectEnum a_effect, const StepVariant& a_variant, StepDesc a_desc,
				bool a_final = false)
			{
				a_desc.effect = a_effect;
				steps.push_back({ .part = a_part, .group = a_group, .key = { a_scope, a_effect, a_variant }, .desc = std::move(a_desc), .final = a_final });
			}

			/** @brief The client of the slots before or after the tonemap. */
			static std::uint8_t SlotPart(bool a_ldr) { return a_ldr ? 2 : 1; }

			void AddSlot(std::uint32_t a_slot, bool a_ldr, E::ImageSpaceEffectEnum a_effect, const StepVariant& a_variant, StepDesc a_desc, bool a_final = false)
			{
				const auto scope = a_ldr ? WorldScope::LdrSlot : WorldScope::PreSlot;
				Add(SlotPart(a_ldr), SlotGroup(a_slot, a_ldr), scope, a_effect, a_variant, std::move(a_desc), a_final);
			}

			/** @brief Goes after the group's writers. */
			void CopyBack(std::uint8_t a_part, std::uint8_t a_group, bool a_ldr, std::string a_name)
			{
				steps.push_back({ .part = a_part, .group = a_group, .key = { WorldScope::None, E::ISCopy }, .desc = { .name = std::move(a_name) }, .copy = true, .ldr = a_ldr });
			}

			void Single(std::uint32_t a_slot, bool a_ldr, E::ImageSpaceEffectEnum a_effect, const char* a_name, StepSampler a_sampler,
				StepTexture a_second = {}, StepSampler a_secondSampler = {}, StepArea a_area = StepArea::Full)
			{
				StepDesc d{ .name = a_name, .output = Scratch(a_ldr), .area = a_area };
				d.Read(0, Image(a_ldr), a_sampler);
				if (a_second)
					d.Read(1, a_second, a_secondSampler);
				AddSlot(a_slot, a_ldr, a_effect, {}, std::move(d), true);
			}
			void SlotCopy(std::uint32_t a_slot, bool a_ldr, const char* a_name)
			{
				CopyBack(SlotPart(a_ldr), SlotGroup(a_slot, a_ldr), a_ldr, fmt::format("{}.copyback", a_name));
			}
			/** @brief Slots 3 to 7. */
			void AddBlurs(bool a_ldr)
			{
				Dof(a_ldr);
				Radial(a_ldr);
				FullBlur(a_ldr);
				GetHit(a_ldr);
			}

			// The masked composites (under water) read the underwater mask at t4. The raster blur has no CS pass.
			void Dof(bool a_ldr)
			{
				// After the tonemap the routed form comes first (ChainRoute): a frame's later composites are direct.
				constexpr std::array<bool, 2> kRoutedFirst{ true, false };
				const auto forms = std::span(kRoutedFirst).subspan(a_ldr ? 0 : 1);
				const auto addForm = [&](E::ImageSpaceEffectEnum a_effect, bool a_routed, StepDesc a_desc, bool a_final) {
					AddSlot(Slot::kDepthOfField, a_ldr, a_effect, { .routed = a_routed }, std::move(a_desc), a_final);
					if (a_routed)
						steps.back().route = ChainRoute::kDofRouted;
				};
				for (const bool routed : forms) {
					StepDesc d{ .name = routed ? "dof.downsample.routed" : "dof.downsample", .output = Owned(chain.dofDown), .area = StepArea::Render };
					d.Read(0, routed ? Scratch(true) : Image(a_ldr), kLinear);
					addForm(E::ISHDRDownSample4, routed, std::move(d), false);
				}
				{
					StepDesc h{ .name = "dof.blur.h", .output = Owned(chain.dofSwap) };
					h.inputs[0] = Owned(chain.dofDown);
					h.inputs[1] = displayDepth;
					AddSlot(Slot::kDepthOfField, a_ldr, E::ISDepthOfFieldBlurHCS, {}, std::move(h));
					StepDesc v{ .name = "dof.blur.v", .output = Owned(chain.dofDown) };
					v.inputs[0] = Owned(chain.dofSwap);
					v.inputs[1] = displayDepth;
					AddSlot(Slot::kDepthOfField, a_ldr, E::ISDepthOfFieldBlurVCS, {}, std::move(v));
				}
				constexpr std::array<E::ImageSpaceEffectEnum, 4> kComposites{ E::ISDepthOfField, E::ISDepthOfFieldFogged, E::ISDistantBlur, E::ISDistantBlurFogged };
				// t3 is kSAO_CAMERAZ_MIP_LEVEL_10 in the engine, whose first texel is the dynamic depth of field's focus distance. CS computes it
				// into WorldSteps::focus. On a screen under 1024 pixels there is no mip 10. The slot then reads zero, as the engine's black texture does.
				const auto farDepth = HasFocusDistance(key.display) ? Owned(World().focus) : StepTexture::Engine(kDefaultTextureInput | 0);
				constexpr std::array<E::ImageSpaceEffectEnum, 2> kMaskedComposites{ E::ISDepthOfFieldMaskedFogged, E::ISDistantBlurMaskedFogged };
				const auto composite = [&](E::ImageSpaceEffectEnum a_effect, bool a_masked, bool a_routed) {
					StepDesc d{ .name = fmt::format("dof.composite{}{}", static_cast<std::uint32_t>(a_effect), a_routed ? ".routed" : ""),
						.output = a_routed ? Image(a_ldr) : Scratch(a_ldr),
						.area = StepArea::Render };
					d.inputs[0] = a_routed ? Scratch(a_ldr) : Image(a_ldr);
					d.Read(1, Owned(chain.dofDown), kLinear);
					d.inputs[2] = displayDepth;
					d.inputs[3] = farDepth;
					if (a_masked)
						d.Read(4, Engine(T::kUNDERWATER_MASK), kLinear);
					addForm(a_effect, a_routed, std::move(d), !a_routed);
				};
				for (const bool routed : forms) {
					for (const auto effect : kComposites)
						composite(effect, false, routed);
					for (const auto effect : kMaskedComposites)
						composite(effect, true, routed);
				}
				SlotCopy(Slot::kDepthOfField, a_ldr, "dof");
			}
			void Radial(bool a_ldr)
			{
				constexpr std::array<std::pair<E::ImageSpaceEffectEnum, const char*>, 3> kForms{ { { E::ISRadialBlur, "radialblur" },
					{ E::ISRadialBlurMedium, "radialblur.medium" }, { E::ISRadialBlurHigh, "radialblur.high" } } };
				for (const auto& [effect, name] : kForms)
					Single(Slot::kRadialBlur, a_ldr, effect, name, kPoint, {}, {}, StepArea::Render);
				SlotCopy(Slot::kRadialBlur, a_ldr, "radialblur");
			}
			void Inner(std::uint32_t a_slot, bool a_ldr, E::ImageSpaceEffectEnum a_effect, std::uint32_t a_occurrence, bool a_blended,
				StepDesc a_desc, bool a_final = false)
			{
				AddSlot(a_slot, a_ldr, a_effect, { .index = a_occurrence, .slot = a_slot, .blended = a_blended }, std::move(a_desc), a_final);
			}
			void GetHit(bool a_ldr)
			{
				{
					StepDesc d{ .name = "gethit.copy", .output = Owned(chain.getHitA) };
					d.inputs[0] = Image(a_ldr);
					Inner(Slot::kGetHit, a_ldr, E::ISCopy, 0, false, std::move(d));
				}
				const auto blur = SlotBlurOf(1);
				const std::array<std::pair<const OwnedTarget*, const OwnedTarget*>, 4> kBlurs{ { { &chain.getHitA, &chain.getHitB }, { &chain.getHitB, &chain.getHitSwap },
					{ &chain.getHitSwap, &chain.getHitB }, { &chain.getHitB, &chain.getHitA } } };
				for (std::uint32_t k = 0; k < kBlurs.size(); ++k) {
					StepDesc d{ .name = fmt::format("gethit.blur{}", k), .output = Owned(*kBlurs[k].second) };
					d.inputs[0] = Owned(*kBlurs[k].first);
					Inner(Slot::kGetHit, a_ldr, blur, k, false, std::move(d));
				}
				{
					StepDesc d{ .name = "gethit.doublevision", .output = Scratch(a_ldr), .area = StepArea::Render };
					d.inputs[0] = Image(a_ldr);
					d.inputs[1] = Owned(chain.getHitA);
					Inner(Slot::kGetHit, a_ldr, E::ISDoubleVision, 0, false, std::move(d), true);
				}
				SlotCopy(Slot::kGetHit, a_ldr, "gethit");
			}
			// In place, so the engine's copy of the input before the blend has no pass.
			void FullBlur(bool a_ldr)
			{
				StepDesc down{ .name = "fullblur.down", .output = Owned(chain.fullBlurDown) };
				down.Read(0, Image(a_ldr), kLinear);
				Inner(Slot::kFullScreenBlur, a_ldr, E::ISHDRDownSample4, 0, false, std::move(down));
				for (std::uint32_t r = 0; r < 7; ++r) {
					StepDesc h{ .name = fmt::format("fullblur.blur{}.h", r), .output = Owned(chain.fullBlurSwap) };
					h.inputs[0] = Owned(chain.fullBlurDown);
					Inner(Slot::kFullScreenBlur, a_ldr, SlotBlurOf(r), 0, false, std::move(h));
					StepDesc v{ .name = fmt::format("fullblur.blur{}.v", r), .output = Owned(chain.fullBlurDown) };
					v.inputs[0] = Owned(chain.fullBlurSwap);
					Inner(Slot::kFullScreenBlur, a_ldr, SlotBlurOf(r), 1, false, std::move(v));
				}
				for (const bool blended : { false, true }) {
					// Below radius 1 the engine alpha blends (mode 1).
					StepDesc d{ .name = fmt::format("fullblur.up{}", blended ? ".blend" : ""), .output = Image(a_ldr), .blend = PackBlend(blended ? 1 : 0, 0, 2, 0) };
					d.Read(0, Owned(chain.fullBlurDown), kLinear);
					Inner(Slot::kFullScreenBlur, a_ldr, E::ISHDRDownSample4, 1, blended, std::move(d));
				}
			}

			const ChainSteps& chain;
			const ChainKey& key;
			const std::int32_t kFinal;
			const StepTexture mainDepth = StepTexture::Engine(kDepthInput | 0);
			// The scene after the upscale, or the main depth where it has the display's size.
			const StepTexture displayMain = StepTexture::Engine(kDisplayMain);
			const StepTexture displayDepth = key.world == key.display ? mainDepth : StepTexture::Engine(kDisplayMainDepth);
		};

		/** @brief Sets a_build's sizes, transient textures and blur forms. False when the chain has no passes for its key. */
		bool MakeChainTargets(ChainBuild& a_build)
		{
			auto& chain = Chain();
			const auto& key = a_build.key;
			const auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
			if (!targets[RE::RENDER_TARGET::kMAIN].texture)
				return false;
			using T = RE::RENDER_TARGET;
			if (!HdrLevelsFit(key.levels)) {
				// The pair is one texel then.
				logger::error("[ORG] ImageSpace: the luminance chain has {} levels, which the adapted pair cannot follow; the post chain has no CS passes", key.levels);
				return false;
			}
			for (std::uint32_t parity = 0; parity < 2; ++parity)
				KeptExtentLike(chain.adapt[parity], HdrLastTarget(key.levels, parity));
			KeptExtentLike(chain.bloom, T::kHDR_BLOOM);
			for (auto& history : chain.taaHistory)
				KeptExtentLike(history, T::kTEMPORAL_AA_ACCUMULATION_1);
			for (std::uint32_t i = 0; i < chain.taaWaterHistory.size(); ++i)
				KeptExtentLike(chain.taaWaterHistory[i], OwnedLike(static_cast<std::int32_t>(T::kTEMPORAL_AA_WATER_1) + static_cast<std::int32_t>(i), T::kTEMPORAL_AA_ACCUMULATION_1));
			MakeTransient(chain.bloomSwap, T::kHDR_BLURSWAP, "ImageSpace::BloomSwap");
			MakeTransient(chain.dofDown, T::kLDR_DOWNSAMPLE0, "ImageSpace::DofDownsample");
			MakeTransient(chain.dofSwap, T::kLDR_BLURSWAP, "ImageSpace::DofBlurSwap");
			MakeTransient(chain.getHitA, T::kGETHIT_BUFFER, "ImageSpace::GetHitA");
			MakeTransient(chain.getHitB, T::kGETHIT_BUFFER, "ImageSpace::GetHitB");
			MakeTransient(chain.getHitSwap, T::kGETHIT_BLURSWAP, "ImageSpace::GetHitSwap");
			MakeTransient(chain.fullBlurDown, T::kHDR_BLURSWAP, "ImageSpace::FullBlurDown");
			MakeTransient(chain.fullBlurSwap, T::kHDR_DOWNSAMPLE0, "ImageSpace::FullBlurSwap");
			MakeTransientLike(chain.hdrScratch, kDisplayMain, "ImageSpace::HdrScratch");
			MakeTransientLike(chain.ldrScratch, key.Final(), "ImageSpace::LdrScratch");
			chain.posted.width = key.display.width;
			chain.posted.height = key.display.height;

			// ISBlurN with the HDR flag at +0x95, else ISNonHDRBlurN.
			if (auto* manager = RE::ImageSpaceManager::GetSingleton())
				for (std::uint32_t r = 0; r < 7; ++r) {
					const auto index = Slot::kFirstBlur + r;
					auto* blur = index < manager->effects.free_idx() ? manager->effects[static_cast<std::uint16_t>(index)] : nullptr;
					chain.blurHdr[r] = !blur || *reinterpret_cast<const bool*>(reinterpret_cast<std::uintptr_t>(blur) + 0x95);
					if (blur && *reinterpret_cast<const bool*>(reinterpret_cast<std::uintptr_t>(blur) + 0x94))
						logger::warn("[ORG] ImageSpace: the blur effect of radius {} is a bright pass; the full-screen blur and get-hit passes assume it is not", 3 + 2 * r);
				}
			return true;
		}

		struct ChainPartBuild
		{
			ChainBuild& build;
			std::uint8_t p = 0;
			PostClient& client;
			StepPart& part;
			std::vector<FrameAnchors::PassDesc> passes;

			/**
			* @brief Adds a copy pass, from a_op (an AnchorPasses::Copy or Draw for the entry). Returns the entry, or none after logging that a_step
			* has no pass and a_without.
			*/
			template <class Op>
			std::optional<std::uint32_t> AddCopy(const ChainStep& a_step, Op a_op, std::string_view a_without)
			{
				const auto at = part.count;
				AnchorPasses::Builder builder(Anchor::ImageSpace, client.id, static_cast<std::int32_t>(at), client.latch, client.gate);
				a_op.name = a_step.desc.name;
				a_op.gate = at;
				builder.Add(std::move(a_op));
				auto made = builder.Take();
				if (builder.Failed() || made.size() != 1) {
					logger::error("[ORG] ImageSpace: post step {} has no pass ({}); {}", a_step.desc.name, builder.Failure(), a_without);
					return std::nullopt;
				}
				const auto entry = AddStep(*build.table, p, a_step.key, nullptr, false);
				part.group[entry] = a_step.group;
				part.copy[entry] = true;
				part.route[entry] = a_step.route;
				part.made[entry].store(true, std::memory_order_release);
				auto pass = std::move(made.front());
				pass.order = static_cast<std::int32_t>(entry);
				pass.row = static_cast<std::int16_t>(part.RowOf(entry));
				passes.push_back(std::move(pass));
				return entry;
			}
		};

		/** @brief A texel load per pixel of the final target into kMENUBG, since the formats may differ. */
		void AddCaptureCopy(ChainPartBuild& a_part, const ChainStep& a_step, std::int32_t a_final)
		{
			using T = RE::RENDER_TARGET;
			const auto source = ImportOf(ImportOfName(a_final));
			const auto target = ImportOf(ImportOfName(T::kMENUBG));
			const auto program = source && target ? CaptureProgram(RtvFormatOf(T::kMENUBG, target)) : nullptr;
			if (source && target && !program)
				return;
			// No copy if the sizes differ in the build's revision. The imports still have the adopted one's, where HDR Display's scene texture is one
			// texel until HDR is on.
			if (!program || StepOutputExtent(StepTexture::Engine(a_final), source) != StepOutputExtent(StepTexture::Engine(T::kMENUBG), target)) {
				logger::error(
					"[ORG] ImageSpace: the final target and kMENUBG differ in size, or the copy's program could not be built; a frozen "
					"world's capture frame has no frozen background");
				return;
			}
			// A zero viewport is the whole target of the version bound at preparation.
			const auto added = a_part.AddCopy(a_step, AnchorPasses::Draw{ .program = program, .bindings = { AnchorPasses::Bind::Srv(source) }, .target = target },
				"a frozen world's capture frame has no frozen background");
			if (added)
				a_part.build.captureEntry = static_cast<std::uint16_t>(*added);
		}

		/** @brief Registers part a_p's client with a pass per step, in order. Its rows start at a_rowBase, which moves past them. */
		void RegisterChainPart(ChainBuild& a_build, std::uint8_t a_p, const std::vector<ChainStep>& a_steps, std::uint32_t& a_rowBase)
		{
			auto& chain = Chain();
			const auto& table = a_build.table;
			const auto partIndex = static_cast<std::size_t>(kChainParts[a_p]);
			ChainPartBuild build{ .build = a_build, .p = a_p, .client = IS().post[partIndex], .part = table->parts[a_p] };
			auto& client = build.client;
			auto& part = build.part;
			client.batch.clear();
			part.rowBase = a_rowBase;
			const std::int32_t kFinal = a_build.key.Final();
			const auto image = [&](bool a_ldr) { return ImportOf(ImportOfName(a_ldr ? kFinal : kDisplayMain)); };
			std::vector<std::uint32_t> finals;
			for (const auto& step : a_steps) {
				if (step.part != a_p)
					continue;
				const auto entry = part.count;
				if (step.capture) {
					AddCaptureCopy(build, step, kFinal);
					continue;
				}
				if (step.copy) {
					// The draw that writes the scratch opens this copy's gate entry. The size is the smaller of the versions bound: on a resize the
					// image's new version can be adopted while the scratch still has the old size.
					const auto& from = step.ldr ? chain.ldrScratch : chain.hdrScratch;
					const auto added = build.AddCopy(step, AnchorPasses::Copy{ .source = AnchorPasses::TextureOf(*from.texture), .target = image(step.ldr) },
						"the effects before it draw nothing");
					if (added && step.through)
						a_build.throughEntry = static_cast<std::uint16_t>(*added);
					else if (added)
						for (const auto writer : finals)
							if (part.group[writer] == step.group)
								part.copyBack[writer] = static_cast<std::uint16_t>(*added);
					finals.clear();
					continue;
				}
				std::string error;
				auto spec = MakeStepSpec(step.desc, entry, error);
				if (!spec) {
					logger::info("[ORG] ImageSpace: post step {} has no pass in this setup ({})", step.desc.name, error);
					continue;
				}
				if (table->entries.contains(step.key))
					RenderGraph::Fatal("ImageSpace", fmt::format("post step {} has the key of an earlier step{}, so the hook would only find that one",
														 step.desc.name, VariantText(step.key.variant)));
				AddStep(*table, a_p, step.key, spec);
				part.group[entry] = step.group;
				part.route[entry] = step.route;
				if (step.final)
					finals.push_back(entry);
				build.passes.push_back(StepPassDesc(table, a_p, entry, client, spec));
			}
			a_rowBase += part.count;
			auto desc = PartClientDesc(partIndex, std::move(build.passes));
			if (a_p == 1)
				// A registered resource gets a backing in every graph that holds the client.
				desc.registerResources = [posted = a_build.key.posted](org::RenderGraph& a_graph) {
					const auto& current = Chain();
					for (const auto* target : { &current.bloom, &current.taaHistory[0], &current.taaHistory[1], &current.adapt[0], &current.adapt[1] })
						if (*target)
							target->texture->Register(a_graph);
					if (posted)
						current.posted.texture->Register(a_graph);
				};
			// The registration's own table, never a newer one's.
			desc.rows = [rows = std::shared_ptr<const StepTable<3>>(table), a_p](std::array<std::uint64_t, 4>& a_rows) { ChainRows(rows->parts[a_p], a_rows); };
			desc.repeats = true;
			if (!desc.passes.empty())
				a_build.descs[a_p] = std::move(desc);
		}
		void BuildChainSteps(ChainBuild& a_build)
		{
			if (!MakeChainTargets(a_build))
				return;
			const auto& chain = Chain();
			ChainStepList list(chain, a_build.key);
			list.AddLensFlares();
			list.AddComposites();
			list.AddPreTonemapSlots();
			list.AddHdrCopy();
			list.AddHdr();
			list.AddTonemaps();
			list.AddTaa();
			list.AddScreenshot();
			list.AddPostTonemapSlots();
			list.AddCapture();
			const auto& table = a_build.table;
			std::uint32_t rowBase = 0;
			for (std::uint8_t p = 0; p < 3; ++p)
				RegisterChainPart(a_build, p, list.steps, rowBase);
			const auto [finalWidth, finalHeight] = StepOutputExtent(StepTexture::Engine(a_build.key.Final()), ImportOf(ImportOfName(a_build.key.Final())));
			logger::info(
				"[ORG] ImageSpace: the post chain is CS passes: {} composite, {} pre-tonemap and {} post-tonemap passes ({} luminance levels), for {}x{} "
				"into {}x{} (render-size viewports latched per draw), built for the revision starting now",
				table->parts[0].count, table->parts[1].count, table->parts[2].count, a_build.key.levels, a_build.key.display.width, a_build.key.display.height, finalWidth, finalHeight);
		}

		/**
		* @brief Latch entries of the composites client past its passes, one per sprite, for the sprite pass to read. Their gate entries stay closed.
		*/
		constexpr std::uint32_t kLensFlareSprites = 128;
		constexpr std::uint32_t kLensFlareRecordFirst = kGateEntries - kLensFlareSprites;

		/** @brief Mirrors LensFlareSpritesAt in ISLensFlare.hlsl. */
		struct LensFlareSpritesAt
		{
			std::uint32_t recordOffset = 0;  // bytes from this region to the first sprite's record
			std::uint32_t recordStride = kLatchStride;
			std::uint32_t sprites = 0;
			std::uint32_t verticesPerSprite = 0;
			std::array<float, 4> viewport{ 1.0f, 1.0f, 0.0f, 0.0f };  // the viewport as fractions of kMAIN: scale xy, offset xy
			std::array<std::uint32_t, 24> unused{};
		};
		static_assert(sizeof(LensFlareSpritesAt) == kLatchStride);

		/** @brief Mirrors LensFlareSpriteRecord in ISLensFlare.hlsl. */
		struct LensFlareSpriteRecord
		{
			std::uint32_t pixelSrv = 0, pixelOffset = 0, pixelSize = 0, texture = 0;                         // PS b2, then t0's heap index
			std::uint32_t vertexSrv = 0, vertexOffset = 0, vertexSize = 0, firstIndex = 0;                   // VS b2, then the first index
			std::uint32_t vertexBuffer = 0, vertexBufferOffset = 0, indexBuffer = 0, indexBufferOffset = 0;  // buffer view refs
			std::uint32_t layoutLow = 0, layoutHigh = 0, stride = 0, unusedWord = 0;
			std::array<std::uint32_t, 16> unused{};
		};
		static_assert(sizeof(LensFlareSpriteRecord) == kLatchStride);

		/** @brief A sprite's record, the vertices it draws and what it reads. */
		struct LensFlareSpriteDraw
		{
			LensFlareSpriteRecord record;
			std::uint32_t vertices = 0;
			std::shared_ptr<const void> owners;
		};

		/** @brief None, with a tap error, for a sprite that cannot be drawn, and none while its texture is loading. */
		std::optional<LensFlareSpriteDraw> LensFlareSpriteOf(const StepInput& a_input)
		{
			constexpr auto segment = Frame::SegmentId::Ui;
			const auto pixelAt = Constants::Upload(a_input.rows.Bytes()), vertexAt = Constants::Upload(a_input.sprite.vertex.Bytes());
			if (!pixelAt || !vertexAt) {
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, segment, "a lens flare sprite has no PerGeometry for a stage; it draws nothing");
				return std::nullopt;
			}
			SceneRenderer::Family::Geometry geometry;
			auto owners = std::make_shared<SceneRenderer::Family::Owners>();
			if (const auto why = LatchShape(a_input.sprite, geometry, *owners); !why.empty()) {
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, segment,
					fmt::format("a lens flare sprite's quad could not be staged: {}; it draws nothing", why));
				return std::nullopt;
			}
			// The engine binds none for a flare without a texture, and D3D11 then reads zero.
			auto& textures = ::DCLF::GpuTextures::Get();
			::DCLF::GpuTextures::Binding binding;
			const auto outcome = textures.OrNull(textures.ResolveBinding(a_input.sprite.view, kImageSpaceTag)).Take(binding);
			if (outcome.Waits())
				return std::nullopt;
			if (binding.owner)
				owners->push_back(std::move(binding.owner));
			return LensFlareSpriteDraw{ .record = { .pixelSrv = pixelAt.srvIndex,
											.pixelOffset = pixelAt.offset,
											.pixelSize = pixelAt.size,
											.texture = binding.index,
											.vertexSrv = vertexAt.srvIndex,
											.vertexOffset = vertexAt.offset,
											.vertexSize = vertexAt.size,
											.firstIndex = geometry.firstIndex,
											.vertexBuffer = geometry.vertexRef.viewSlot,
											.vertexBufferOffset = geometry.vertexRef.byteOffset,
											.indexBuffer = geometry.indexRef.viewSlot,
											.indexBufferOffset = geometry.indexRef.byteOffset,
											.layoutLow = static_cast<std::uint32_t>(geometry.layout),
											.layoutHigh = static_cast<std::uint32_t>(geometry.layout >> 32),
											.stride = geometry.stride },
				.vertices = geometry.indexCount,
				.owners = std::move(owners) };
		}
	}

	ChainSteps& Chain()
	{
		static ChainSteps chain;
		return chain;
	}

	std::uint8_t SlotGroup(std::uint32_t a_slot, bool a_ldr)
	{
		return static_cast<std::uint8_t>(a_ldr ? ChainGroup::kLdrSlot + (a_slot - Slot::kDepthOfField) : ChainGroup::kPreSlot + a_slot);
	}

	void DeclareChainSteps()
	{
		using T = RE::RENDER_TARGET;
		auto& chain = Chain();
		// Kept, so a frame whose bloom lags reads the last bloom.
		DeclareKept(chain.bloom, T::kHDR_BLOOM, "ImageSpace::Bloom");
		const auto temporalDependencies = Frame::DependsOn(Frame::Vars::DisplaySize(), Frame::Vars::EngineTargetShapes(), Frame::Vars::EngineImageSpace(), Frame::Vars::UpscaleMethod());
		for (std::uint32_t i = 0; i < chain.taaHistory.size(); ++i)
			DeclareKept(chain.taaHistory[i], fmt::format("ImageSpace::TAAHistory{}", i), temporalDependencies,
				[](const Frame::Inputs& a_in, D3D11_TEXTURE2D_DESC& a_desc) {
					return HistoryDescLike(static_cast<std::int32_t>(T::kTEMPORAL_AA_ACCUMULATION_1), TemporalOf(a_in).taa, a_desc, a_in);
				});
		for (std::uint32_t i = 0; i < chain.taaWaterHistory.size(); ++i) {
			const auto like = static_cast<std::int32_t>(T::kTEMPORAL_AA_WATER_1) + static_cast<std::int32_t>(i);
			DeclareKept(chain.taaWaterHistory[i], fmt::format("ImageSpace::TAAWaterHistory{}", i), temporalDependencies,
				[like](const Frame::Inputs& a_in, D3D11_TEXTURE2D_DESC& a_desc) {
					return HistoryDescLike(OwnedLike(like, T::kTEMPORAL_AA_ACCUMULATION_1, &a_in), TemporalOf(a_in).taaWater, a_desc, a_in);
				});
		}
		// The pair follows the luminance chain's last level. One texel while the levels have no pair.
		for (std::uint32_t parity = 0; parity < 2; ++parity)
			DeclareKept(chain.adapt[parity], kAdaptedIds[parity], Frame::DependsOn(Frame::Vars::DisplaySize(), Frame::Vars::EngineTargetShapes(), Frame::Vars::EngineImageSpace()),
				[parity](const Frame::Inputs& a_in, D3D11_TEXTURE2D_DESC& a_desc) {
					const auto levels = a_in.Get(Frame::Vars::EngineImageSpace()).luminanceLevels;
					if (HdrLevelsFit(levels))
						return OwnedDescLike(HdrLastTarget(levels, parity), a_desc, &a_in);
					if (!OwnedDescLike(T::kHDR_DOWNSAMPLE1, a_desc, &a_in))
						return false;
					a_desc.Width = a_desc.Height = 1;
					return true;
				});
		// A frame that reads it writes it first (TonemapReadsPosted), so it is transient.
		if (globals::features::postProcessing.loaded) {
			D3D11_TEXTURE2D_DESC desc{};
			if (!OwnedDescLike(T::kMAIN, desc))
				RenderGraph::Fatal("ImageSpace", "kMAIN has no description for the scene Post Processing leaves");
			chain.posted.format = rhi::helpers::ToRHI(desc.Format);
			chain.posted.declared = Frame::DeclareTexture2D("ImageSpace::PostedScene", Frame::DependsOn(Frame::Vars::DisplaySize()), [desc](const Frame::Inputs& a_in) {
					auto sized = desc;
					const auto display = a_in.Get(Frame::Vars::DisplaySize());
					sized.Width = (std::max)(display.width, 1u);
					sized.Height = (std::max)(display.height, 1u);
					return sized; }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient, .versioned = true });
			chain.posted.texture = chain.posted.declared.Get();
			if (!chain.posted)
				RenderGraph::Fatal("ImageSpace", "the scene Post Processing leaves could not be declared");
		}
		// Published once: a new level count is a new version of each slot. DCLF's graphs read it by id.
		for (const auto& target : chain.adapt)
			PublishedResources::Publish(*target.texture);
		// The steps that write kMAIN before the upscale have the render size. The ratios are no dependency: the VL composite's viewport is latched at
		// each draw.
		auto dependencies = Frame::DependsOn(Frame::Vars::DisplaySize(), Frame::Vars::RenderSize(), Frame::Vars::EngineTargetShapes(), Frame::Vars::HdrEnabled(), Frame::Vars::EngineImageSpace(), Frame::Vars::UpscaleMethod());
		dependencies.push_back(PostProcessingPasses::PostsSceneDependency());
		chain.group.Declare(kChainParts, dependencies, [](const Frame::Inputs& a_in) { return ChainKeyOf(a_in); }, [](ChainBuild& a_build) { BuildChainSteps(a_build); });
	}

	std::optional<HdrStep> HdrStepOf(const HdrPlace& a_place, Effects::ImageSpaceEffectEnum a_effect, std::uint32_t a_parity, std::uint32_t a_level,
		std::uint32_t a_levels)
	{
		using E = Effects;
		const auto scope = [&](WorldScope a_world) { return a_place.menu ? WorldScope::MenuHdr : a_world; };
		switch (a_effect) {
		case E::ISHDRDownSample4:
			return HdrStep{ { scope(WorldScope::Hdr), a_effect, { .in = a_place.menu ? a_place.source : 0 } }, ChainGroup::kHdr };
		case E::ISHDRDownSample4RGB2Lum:
		case E::ISHDRDownSample16Lum:
		case E::ISHDRDownSample16LightAdapt:
			{
				const bool last = a_level + 1 == a_levels;
				const auto group = last ? (a_effect == E::ISHDRDownSample16LightAdapt ? ChainGroup::kHdrAdapt : ChainGroup::kHdrLum) : ChainGroup::kHdr;
				return HdrStep{ { scope(WorldScope::Hdr), a_effect, { .parity = last ? a_parity : 0, .index = a_level, .last = last } }, group };
			}
		case E::ISHDRTonemapBlendCinematic:
		case E::ISHDRTonemapBlendCinematicFade:
			return HdrStep{ { scope(WorldScope::Tonemap), a_effect,
								{ .parity = a_parity, .in = a_place.menu ? a_place.source : 0, .out = a_place.menu ? a_place.final : 0 } },
				a_effect == E::ISHDRTonemapBlendCinematicFade ? ChainGroup::kTonemapFade : ChainGroup::kTonemap };
		default:
			break;
		}
		for (std::uint8_t r = 0; r < kBloomBlurs.size(); ++r) {
			const bool bright = a_effect == kBrightPasses[r];
			if (bright || a_effect == kBloomBlurs[r])
				return HdrStep{ { scope(WorldScope::Hdr), a_effect, { .parity = bright ? a_parity : 0 } }, static_cast<std::uint8_t>(ChainGroup::kBloom + r) };
		}
		return std::nullopt;
	}

	const GraphResources::Resource* PostedScene()
	{
		return Chain().posted.texture;
	}

	bool TonemapReadsPosted()
	{
		const auto& chain = Chain();
		if (!IS().on || !chain.inEndOfFrame || !chain.group.Registered())
			return false;
		// The display colour keeps the captured frame while the world is frozen, and the menu's own steps can read it there.
		if (Frame::Driver::Current().kind == Frame::Kind::FrozenWorld)
			return false;
		// A build holds both parities and the fade form, in one route.
		for (const bool routed : { false, true }) {
			const auto found = chain.group.Find({ WorldScope::Tonemap, Effects::ISHDRTonemapBlendCinematic,
				{ .routed = routed, .posted = true } });
			if (found.found == StepFound::Draw && RowOn(Frame::SegmentId::Ui, found.Part().RowOf(found.at.entry)))
				return true;
		}
		return false;
	}

	bool StageChainKey(StepKey a_key, std::uint8_t a_group, std::size_t a_effect, const StepInput& a_input)
	{
		auto& chain = Chain();
		const auto segment = Frame::SegmentId::Ui;
		auto key = a_key;
		// The held build's schedule says whether the routed form runs.
		const auto heldOn = [&](const StepKey& a_form) {
			const auto found = chain.group.Find(a_form);
			return found.found == StepFound::Draw && RowOn(segment, found.Part().RowOf(found.at.entry));
		};
		const auto takeRouted = [&] {
			auto routed = key;
			routed.variant.routed = true;
			if (!heldOn(routed))
				return false;
			key = routed;
			return true;
		};
		bool routedTonemap = false, routedReader = false, direct = false;
		if (key.scope == WorldScope::PreSlot && key.effect == Effects::ISRefraction && key.variant.direct) {
			direct = heldOn(key);
			if (!direct)
				key.variant.direct = false;
		} else if (key.scope == WorldScope::Tonemap) {
			if (PostProcessingPasses::Get().Posted())
				key.variant.posted = true;
			routedTonemap = takeRouted();
		} else if (key.scope == WorldScope::Taa) {
			routedReader = takeRouted();
			// Without the routed tonemap's scratch, draw no TAA.
			if (routedReader && !chain.scratchWritten)
				return false;
		} else if (key.scope == WorldScope::LdrSlot && !kEffects[a_effect].compute && chain.scratchWritten && !chain.scratchRead) {
			// The downsample only reads the scratch, and the composite after it writes the final target. Any other effect reads the final target, so
			// the image goes there first.
			if (a_group == SlotGroup(Slot::kDepthOfField, true) && takeRouted())
				routedReader = key.effect != Effects::ISHDRDownSample4;
			else
				QueueThrough();
		}
		const auto what = [&] { return fmt::format("post step {}{} of {}", kEffects[a_effect].effectName, VariantText(key.variant), ChainGroupName(a_group)); };
		// The description at Begin has the group on, or the build was made for a key without it.
		const auto find = chain.group.Take(key, segment, what, "in the world post chain", [&] { return ChainGroupsOn(PostChain::Current())[a_group]; });
		if (!find)
			return false;
		const auto entry = find->at.entry;
		const auto& part = find->Part();
		auto& client = chain.group.ClientOf(*find);
		// The save screenshot copies the final target, so a routed image has to go there first.
		const bool saveShot = key.scope == WorldScope::Screenshot;
		if (saveShot)
			QueueThrough();
		StageStep(client, entry, part.SpecOf(entry), a_effect, a_input);
		if (saveShot)
			client.batch.back().shot = &NativePost::SaveShot();
		if (part.copyBack[entry] != kNoCopy)
			client.batch.push_back({ .entry = part.copyBack[entry] });
		// Only a routed tonemap that drew wrote the scratch.
		chain.scratchWritten |= routedTonemap;
		chain.scratchRead |= routedReader;
		if (direct)
			Engine::Targets::DisplayFill::ColourDrawn();
		return true;
	}

	void StageLensFlares(std::uint32_t a_channel, const StepInput& a_visibility, std::span<const StepInput> a_sprites)
	{
		auto& group = Chain().group;
		constexpr auto segment = Frame::SegmentId::Ui;
		const auto take = [&](Effects::ImageSpaceEffectEnum a_effect, const StepVariant& a_variant, std::string_view a_what) {
			// The group is always on.
			return group.Take({ WorldScope::LensFlare, a_effect, a_variant }, segment, [&] { return a_what; }, "in the world post chain", [] { return true; });
		};
		if (const auto find = take(Effects::ISLensFlareVisibility, { .index = a_channel }, "the lens flares' visibility pass"))
			StageStep(group.ClientOf(*find), find->at.entry, find->Part().SpecOf(find->at.entry), NativePost::EffectIndex(Effects::ISLensFlareVisibility), a_visibility);
		if (a_sprites.empty())
			return;
		const auto find = take(Effects::ISLensFlare, {}, "the lens flares' sprite pass");
		if (!find)
			return;
		if (find->Part().count > kLensFlareRecordFirst)
			RenderGraph::Fatal("ISLensFlare", "the composites' passes take the latch entries of the sprites' records");
		auto& client = group.ClientOf(*find);
		std::uint32_t sprites = 0, vertices = 0;
		for (const auto& input : a_sprites) {
			auto sprite = LensFlareSpriteOf(input);
			if (!sprite)
				continue;
			// The vertex stage finds a vertex's sprite by dividing by one vertex count.
			if (sprites && sprite->vertices != vertices) {
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, segment,
					fmt::format("a lens flare sprite draws {} vertices, and the frame's first drew {}; it draws nothing", sprite->vertices, vertices));
				continue;
			}
			if (sprites == kLensFlareSprites) {
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, segment,
					fmt::format("the frame has more than {} lens flare sprites; the rest draw nothing", kLensFlareSprites));
				break;
			}
			vertices = sprite->vertices;
			client.batch.push_back(
				{ .entry = kLensFlareRecordFirst + sprites++, .source = std::move(sprite->owners), .record = std::bit_cast<LatchWords>(sprite->record), .open = false });
		}
		if (!sprites)
			return;
		const LensFlareSpritesAt at{ .recordOffset = (kLensFlareRecordFirst - find->at.entry) * kLatchStride, .sprites = sprites, .verticesPerSprite = vertices };
		client.batch.push_back({ .entry = find->at.entry, .vertices = sprites * vertices, .record = std::bit_cast<LatchWords>(at) });
		++IS().taken;
	}

	Effects::ImageSpaceEffectEnum SlotBlurOf(std::uint32_t a_radiusIndex)
	{
		using E = Effects;
		constexpr std::array<E::ImageSpaceEffectEnum, 7> kHdr{ E::ISBlur3, E::ISBlur5, E::ISBlur7, E::ISBlur9, E::ISBlur11, E::ISBlur13, E::ISBlur15 };
		constexpr std::array<E::ImageSpaceEffectEnum, 7> kLdr{ E::ISNonHDRBlur3, E::ISNonHDRBlur5, E::ISNonHDRBlur7, E::ISNonHDRBlur9, E::ISNonHDRBlur11,
			E::ISNonHDRBlur13, E::ISNonHDRBlur15 };
		return Chain().blurHdr[a_radiusIndex] ? kHdr[a_radiusIndex] : kLdr[a_radiusIndex];
	}

	void OpenThrough()
	{
		if (QueueThrough() && Usable())
			Flush();
	}

	bool QueueThrough()
	{
		auto& chain = Chain();
		const bool written = std::exchange(chain.scratchWritten, false);
		const bool read = std::exchange(chain.scratchRead, false);
		if (!written || read)
			return false;
		constexpr std::size_t p = 2;
		auto& client = IS().post[static_cast<std::size_t>(kChainParts[p])];
		// The routed tonemap drew from the held build, so that build has the copy.
		const auto held = chain.group.Held(p);
		const auto entry = held ? held->throughEntry : kNoCopy;
		if (entry == kNoCopy || !RowOn(Frame::SegmentId::Ui, held->table->parts[p].RowOf(entry)) || !held->table->parts[p].Made(entry)) {
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NotInDescription, Frame::SegmentId::Ui,
				"the routed tonemap wrote the LDR scratch, and the pass-through copy is not in the frame's schedule");
			return false;
		}
		client.batch.push_back({ .entry = entry });
		return true;
	}

	void OpenCapture()
	{
		auto& chain = Chain();
		auto& state = IS();
		auto& background = PostChain::MenuBackground();
		background.Offer();
		constexpr auto segment = Frame::SegmentId::Ui;
		constexpr std::size_t p = 2;
		auto& client = state.post[static_cast<std::size_t>(kChainParts[p])];
		const auto held = chain.group.Held(p);
		const auto entry = held ? held->captureEntry : kNoCopy;
		const auto row = entry == kNoCopy ? 256u : held->table->parts[p].RowOf(entry);
		const bool made = entry != kNoCopy && held->table->parts[p].Made(entry);
		if (!RowOn(segment, row) || !made) {
			static std::uint64_t missed = 0;
			if (missed++ < 16)
				logger::warn("[ORG] ImageSpace: the frozen background's copy is not in frame {}'s schedule (made {}, row {}); the next frozen frame tries again",
					Frame::Driver::Current().frame, made, row);
			return;
		}
		client.batch.push_back({ .entry = entry, .shot = &background });
		if (Usable())
			Flush();
		static std::uint64_t logged = 0;
		if (logged++ < 4)
			logger::info("[ORG] ImageSpace: frame {} is a frozen world's capture frame: the post stage copies the final target into kMENUBG",
				Frame::Driver::Current().frame);
	}

	std::array<const GraphResources::Resource*, 2> AdaptedPairOf()
	{
		const auto& chain = Chain();
		if (!IS().on || !chain.adapt[0] || !chain.adapt[1])
			return {};
		return { chain.adapt[0].texture, chain.adapt[1].texture };
	}

	std::string LatchShape(const NativeSteps::Sprite& a_sprite, SceneRenderer::Family::Geometry& a_geometry, std::vector<std::shared_ptr<const void>>& a_owners)
	{
		using namespace SceneRenderer::Family;
		std::string detail;
		const auto result = LatchGeometry(static_cast<const TriShape*>(a_sprite.shape), 0, a_sprite.triangles, kEveryAttribute,
			D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, a_geometry, a_owners, &detail);
		return result == GeometryResult::Ok ? std::string{} : fmt::format("{} ({})", ReasonOf(result), detail);
	}
}
