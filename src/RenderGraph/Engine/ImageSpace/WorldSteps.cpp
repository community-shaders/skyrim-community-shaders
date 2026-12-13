// The RenderWorld scopes as CS passes, wherever the deferred+water stage runs.
//
// The reflections, SAO, snow pass and water blend are passes CS declares here from its ports of the effect shaders.
// The engine's draw is withheld. Its hook only stages the constants the engine computed (TakeWorldStep).

#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/Hooks.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "Features/DynamicCubemaps.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "RenderGraph/Engine/Native/WorldPass.h"
#include "RenderGraph/Engine/Targets/TargetRef.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/FrameResources.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"

#include <OpenRenderGraph/Host/HostOptions.h>
#include <rhi_helpers.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		/** @brief The first level whose source height is at most 16 (RenderSSAO, SE 0x1412ebd70), at kMAIN's height in a_main. 0 for none. */
		std::uint32_t ContrastLevel(std::uint32_t a_levels, const Engine::Targets::Shape& a_main)
		{
			const auto height = a_main.height;
			for (std::uint32_t level = 1; level < a_levels; ++level)
				if ((height >> (level - 1)) <= 16)
					return level;
			return 0;
		}

		/** @brief The world steps' key at a revision's values, or none while the engine is not ready for them. */
		template <class Values>
		std::optional<WorldKey> WorldKeyOf(const Values& a_values)
		{
			const auto shape = ReadyShape(a_values);
			if (!shape || !IS().on)
				return std::nullopt;
			// ENABLESSR is in the engine's SSR defines only while Dynamic Cubemaps is loaded.
			const auto& dynamicCubemaps = globals::features::dynamicCubemaps;
			const std::uint32_t ssr = dynamicCubemaps.loaded && a_values.Get(dynamicCubemaps.settings.EnabledSSR) ? 1u : 0u;
			return WorldKey{ a_values.Get(Frame::Vars::DisplaySize()), shape->saoLevels, shape->effects, shape->states, ssr };
		}

		void BuildWorldSteps(WorldBuild& a_build);

		/** @brief The scopes' state now, as a frame's description reads it at Begin. Render owner. */
		Frame::WorldFields WorldFieldsNow()
		{
			Frame::WorldFields fields{};
			for (const auto scope : { Frame::PostChain::Scope::Reflections, Frame::PostChain::Scope::Ssao, Frame::PostChain::Scope::Snow, Frame::PostChain::Scope::SsaoComposite })
				fields = Frame::PostChain::ReadWorld(scope, fields);
			return fields;
		}

		/**
		* @brief Whether a scope step is on in a frame whose description read a_fields at Begin. For a build key (a_buildKey), every
		* variant the engine picks late is on, as are the history parities. The water blend is always on.
		*/
		bool WorldStepOn(const StepKey& a_key, const Frame::WorldFields& a_fields, std::uint16_t a_parity, bool a_buildKey)
		{
			switch (a_key.scope) {
			case WorldScope::Reflections:
				if (!a_fields.ssr)
					return false;
				switch (a_key.effect) {
				case Effects::ISDownsampleIgnoreBrightest:
					return a_fields.ssrDownsample == 1;
				case Effects::ISDownsampleIgnoreBrightestCS:
					return a_fields.ssrDownsample == 2;
				case Effects::ISReflectionsRayTracing:
					// The mask variant reads the downsampled mask. The parity variants read the normals of that parity. After the compute downsample (divider 4)
					// the engine leaves the ray march's input at the normals (AE 107146), so it reads them too.
					return (a_key.variant == Variant::kRayMarchMask) == (a_fields.ssrDownsample == 1);
				case Effects::ISReflectionBlurHCS:
				case Effects::ISReflectionBlurVCS:
					return a_fields.ssrBlur;
				default:
					return true;
				}
			case WorldScope::Ssao:
				if ((a_key.effect == Effects::ISSAORawAO && !a_fields.saoTemporal) || (a_key.effect == Effects::ISSAORawAONoTemporal && a_fields.saoTemporal))
					return false;
				if (a_key.effect == Effects::ISSAORawAO || a_key.effect == Effects::ISSAORawAONoTemporal || a_key.effect == Effects::ISSAOBlurH)
					return a_buildKey || Variant::SaoHistory(a_key.variant) == a_parity;
				return true;
			case WorldScope::Snow:
				return a_buildKey || (a_key.effect == Effects::ISSnowSSS ? a_fields.snow : !a_fields.snow);
			case WorldScope::SsaoComposite:
				if (Variant::SaoCompositeForm(a_key.variant) != a_fields.saoForm)
					return false;
				return a_key.variant == Variant::kSaoCompositeCopy || Variant::SaoCompositeBlurred(a_key.variant) == a_fields.ssrBlur;
			default:
				return true;
			}
		}

		/**
		* @brief The scope passes this frame has on, read at Begin from the engine state that selects them (WorldStepOn).
		* Variants the engine picks late, like the normals parity, are both on and the hook opens the one drawn.
		*/
		void WorldScopeRows(const StepPart& a_part, std::array<std::uint64_t, 4>& a_rows)
		{
			const auto fields = WorldFieldsNow();
			const auto parity = static_cast<std::uint16_t>(Frame::Driver::Current().parity);
			const bool key = FrameAnchors::DescribingKey();
			for (std::uint32_t entry = 0; entry < a_part.count; ++entry)
				if (const auto row = a_part.RowOf(entry); row < 256 && WorldStepOn(a_part.keys[entry], fields, parity, key))
					a_rows[row / 64] |= 1ull << (row % 64);
		}

		/** @brief Both history parities. The engine's frame counter picks one and the hook opens it. */
		void WorldWaterRows(const StepPart& a_part, std::array<std::uint64_t, 4>& a_rows)
		{
			for (std::uint32_t entry = 0; entry < a_part.count; ++entry)
				if (const auto row = a_part.RowOf(entry); row < 256)
					a_rows[row / 64] |= 1ull << (row % 64);
		}

		/** @brief One world step before its spec is made, and whether it is the water blend client's. */
		struct WorldStep
		{
			bool water = false;
			StepKey key;
			StepDesc desc;
		};

		/** @brief The world steps for a build, in Main::RenderWorld's order. Each Add appends one scope's steps. */
		class WorldStepList
		{
		public:
			explicit WorldStepList(const WorldBuild& a_build) :
				world(World()), key(a_build.key), build(a_build) {}

			/** @brief The reflections pass: the SSR mask downsample (raster or compute), the ray march and its blur. */
			void AddReflections()
			{
				for (std::uint16_t p = 0; p < 2; ++p) {
					StepDesc d{ .name = fmt::format("ssr.downsample.n{}", p), .output = Owned(world.ssrMask), .area = StepArea::Render };
					d.inputs[0] = Normals(p);
					d.samplers[0] = { 4, 1 };
					Add(WorldScope::Reflections, E::ISDownsampleIgnoreBrightest, Variant::Parity(p), std::move(d));
				}
				// At divider 4 the compute form replaces it (AE 107146): u0 the mask target, t0 the normals, 4 samples, no jitter compensation.
				// The engine's ray march then still reads the normals, so nothing reads what it writes.
				for (std::uint16_t p = 0; p < 2; ++p) {
					StepDesc d{ .name = fmt::format("ssr.downsample.cs.n{}", p), .output = Owned(world.ssrMask) };
					d.inputs[0] = Normals(p);
					d.samplers[0] = { 4, 1 };
					Add(WorldScope::Reflections, E::ISDownsampleIgnoreBrightestCS, Variant::Parity(p), std::move(d));
				}
				for (std::uint16_t v = 0; v < 3; ++v) {
					StepDesc d{ .name = v == 2 ? std::string("ssr.raymarch.mask") : fmt::format("ssr.raymarch.n{}", v), .output = Engine(T::kSSR_RAW), .area = StepArea::Render };
					d.inputs[0] = v == 2 ? Owned(world.ssrMask) : Normals(v);
					d.inputs[1] = Engine(T::kMAIN);
					d.inputs[2] = mainDepth;
					d.inputs[3] = Engine(T::kMAIN_ONLY_ALPHA);
					d.inputs[4] = reflections;
					d.samplers[1] = { 0, 1 };
					d.samplers[3] = { 0, 1 };
					d.permutation = key.ssr ? kSsrPermutation : 0u;
					Add(WorldScope::Reflections, E::ISReflectionsRayTracing, v == 2 ? Variant::kRayMarchMask : Variant::Parity(v), std::move(d));
				}
				{
					StepDesc h{ .name = "ssr.blur.h", .output = Engine(T::kSSR_BLURRED0) };
					h.inputs[0] = Engine(T::kSSR_RAW);
					Add(WorldScope::Reflections, E::ISReflectionBlurHCS, 0, std::move(h));
					StepDesc v{ .name = "ssr.blur.v", .output = Engine(T::kSSR) };
					v.inputs[0] = Engine(T::kSSR_BLURRED0);
					Add(WorldScope::Reflections, E::ISReflectionBlurVCS, 0, std::move(v));
				}
			}

			/** @brief RenderSSAO's first call: camera Z, the minify levels, the raw AO and its blur. */
			void AddSao()
			{
				// RenderSSAO's first call. kSAO_CAMERAZ stays an engine target because Upscaling's depth upscale writes it too.
				// Levels are point filtered up to level 4 and linear after, as RenderSSAO sets.
				{
					StepDesc d{ .name = "sao.cameraz", .output = Engine(T::kSAO_CAMERAZ, 0), .area = StepArea::Render };
					d.inputs[0] = depthCopy;
					Add(WorldScope::Ssao, E::ISSAOCameraZ, 0, std::move(d));
				}
				for (std::uint32_t level = 1; level < build.saoLevels && level <= kMaxMip; ++level) {
					for (const bool contrast : { false, true }) {
						if (contrast && level != build.contrastLevel)
							continue;
						StepDesc d{ .name = fmt::format("sao.minify{}{}", contrast ? ".contrast" : "", level), .output = Engine(T::kSAO_CAMERAZ, level) };
						d.inputs[0] = Engine(T::kSAO_CAMERAZ, level - 1);
						d.samplers[0] = { 0, static_cast<std::uint8_t>(level > 4 ? 1 : 0) };
						Add(WorldScope::Ssao, contrast ? E::ISMinifyContrast : E::ISMinify, static_cast<std::uint16_t>(level), std::move(d));
					}
				}
				// Variant bit 0 is the normals parity, bit 1 the history written. The temporal form reads the other history.
				for (const bool temporal : { true, false })
					for (std::uint16_t h = 0; h < 2; ++h)
						for (std::uint16_t p = 0; p < 2; ++p) {
							StepDesc d{ .name = fmt::format("sao.rawao{}.h{}.n{}", temporal ? "" : ".notemporal", h, p), .output = Owned(world.saoHistory[h]), .area = StepArea::Render };
							d.inputs[0] = Engine(T::kSAO_CAMERAZ);
							d.inputs[1] = Normals(p);
							if (temporal)
								d.inputs[2] = Owned(world.saoHistory[1 - h]);
							d.inputs[3] = Engine(T::kMOTION_VECTOR);
							d.samplers[0] = { 0, 2 };
							d.samplers[1] = { 0, 1 };
							d.samplers[2] = { 0, 1 };
							d.samplers[3] = { 0, 1 };
							Add(WorldScope::Ssao, temporal ? E::ISSAORawAO : E::ISSAORawAONoTemporal, Variant::SaoRawAo(p, h), std::move(d));
						}
				for (std::uint16_t h = 0; h < 2; ++h) {
					StepDesc d{ .name = fmt::format("sao.blur.h{}", h), .output = Owned(world.saoTemp), .area = StepArea::Render };
					d.inputs[0] = Owned(world.saoHistory[h]);
					d.samplers[0] = { 0, 3 };
					Add(WorldScope::Ssao, E::ISSAOBlurH, Variant::SaoBlurH(h), std::move(d));
				}
				{
					StepDesc d{ .name = "sao.blur.v", .output = Owned(world.sao), .area = StepArea::Render };
					d.inputs[0] = Owned(world.saoTemp);
					d.samplers[0] = { 0, 3 };
					Add(WorldScope::Ssao, E::ISSAOBlurV, 0, std::move(d));
				}
			}

			/** @brief The snow pass, or its copy of kMAIN into kSNOW_SWAP. */
			void AddSnow()
			{
				// The snow pass (SE 0x1412ee8d0) or a copy of kMAIN into kSNOW_SWAP. No test scene reaches the snow pass.
				{
					StepDesc d{ .name = "snow.sss", .output = Engine(T::kSNOW_SWAP) };
					d.inputs[0] = Engine(T::kSAO_CAMERAZ, 0);
					d.inputs[1] = Engine(T::kMAIN);
					d.inputs[2] = Engine(T::kSNOW_SPECALPHA);
					d.samplers[0] = { 0, 1 };
					d.samplers[1] = { 0, 1 };
					Add(WorldScope::Snow, E::ISSnowSSS, 0, std::move(d));
					StepDesc c{ .name = "snow.copy", .output = Engine(T::kSNOW_SWAP) };
					c.inputs[0] = Engine(T::kMAIN);
					Add(WorldScope::Snow, E::ISCopySubRegionCS, 0, std::move(c));
				}
			}

			/** @brief RenderSSAO's second call: the composite into kMAIN, of each form, or its copy. */
			void AddComposite()
			{
				// The composite into kMAIN. Form 3, with neither SAO nor fog, is a copy.
				// Variant: form in the high byte, blur in bit 1, normals parity in bit 0.
				constexpr std::array<E::ImageSpaceEffectEnum, 3> kComposite{ E::ISSAOCompositeSAO, E::ISSAOCompositeSAOFog, E::ISSAOCompositeFog };
				for (std::uint16_t form = 0; form < 3; ++form)
					for (std::uint16_t blur = 0; blur < 2; ++blur)
						for (std::uint16_t p = 0; p < 2; ++p) {
							StepDesc d{ .name = fmt::format("sao.composite{}{}.n{}", form, blur ? ".blurred" : "", p), .output = Engine(T::kMAIN), .area = StepArea::Render };
							d.inputs[0] = Engine(T::kSNOW_SWAP);
							d.inputs[1] = Owned(world.sao);
							d.inputs[2] = depthCopy;
							d.inputs[3] = Normals(p);
							d.inputs[4] = Engine(T::kSNOW_SPECALPHA);
							d.inputs[5] = Engine(T::kSHADOW_MASK);
							d.inputs[6] = Engine(blur ? T::kSSR : T::kSSR_RAW);
							d.samplers[6] = { 0, 1 };
							Add(WorldScope::SsaoComposite, kComposite[form], Variant::SaoComposite(form, blur != 0, p), std::move(d));
						}
				{
					StepDesc d{ .name = "sao.composite.copy", .output = Engine(T::kMAIN), .area = StepArea::Render };
					d.inputs[0] = Engine(T::kSNOW_SWAP);
					Add(WorldScope::SsaoComposite, E::ISCopy, Variant::kSaoCompositeCopy, std::move(d));
				}
			}

			/** @brief The water blend of each history parity and normals parity, the water client's. */
			void AddWaterBlend()
			{
				// The engine alternates kWATER_1 and kWATER_2 by frame counter. Odd parity writes kWATER_2 and reads kWATER_1.
				// These stay engine targets because the skeleton's clears and the deferred path name them.
				// The normals are the swap target's (GetImageSpaceRenderTarget_TAAMASK_SSRMASK_SWAP), which alternate with the frame
				// counter only while SSR runs. Without SSR they stay kNORMAL_TAAMASK_SSRMASK, so the history alone cannot name them.
				for (std::uint16_t h = 0; h < 2; ++h)
					for (std::uint16_t n = 0; n < 2; ++n) {
						StepDesc d{ .name = fmt::format("water.blend.h{}.n{}", h, n), .output = Engine(T::kMAIN), .output1 = Engine(h ? T::kWATER_2 : T::kWATER_1),
							.area = StepArea::Render };
						d.inputs[0] = Engine(T::kRAW_WATER);
						d.inputs[1] = Engine(h ? T::kWATER_1 : T::kWATER_2);
						d.inputs[2] = Engine(T::kMOTION_VECTOR);
						d.inputs[3] = mainDepth;
						d.inputs[4] = Normals(n);
						d.samplers[1] = { 0, 1 };
						Add(WorldScope::WaterBlend, E::ISWaterBlend, Variant::WaterBlend(h, n), std::move(d));
					}
			}

			std::vector<WorldStep> steps;

		private:
			using E = Effects;
			using T = RE::RENDER_TARGET;

			static StepTexture Engine(T a_target, std::uint32_t a_mip = AnchorPasses::kAllMips)
			{
				return StepTexture::Engine(a_mip == AnchorPasses::kAllMips ? static_cast<std::int32_t>(a_target) : WithMip(static_cast<std::int32_t>(a_target), a_mip));
			}

			static StepTexture Normals(std::uint32_t a_parity) { return Engine(a_parity ? T::kNORMAL_TAAMASK_SSRMASK_SWAP : T::kNORMAL_TAAMASK_SSRMASK); }

			static StepTexture Owned(const OwnedTarget& a_target) { return StepTexture::Owned(a_target); }

			void Add(WorldScope a_scope, E::ImageSpaceEffectEnum a_effect, std::uint16_t a_variant, StepDesc a_desc)
			{
				a_desc.effect = a_effect;
				steps.push_back({ a_scope == WorldScope::WaterBlend, { a_scope, a_effect, a_variant }, std::move(a_desc) });
			}

			const WorldSteps& world;
			const WorldKey& key;
			const WorldBuild& build;
			const StepTexture mainDepth = StepTexture::Engine(kDepthInput | 0);
			const StepTexture depthCopy = StepTexture::Engine(kDepthInput | 7);    // RenderSSAO's t0 is depth target 7
			const StepTexture reflections = StepTexture::Engine(kCubeInput | 0);  // CS binds it with its own sampler
		};

		/**
		* @brief The sizes and textures a world build is made for: the revision's kMAIN, the SAO levels and contrast level, the
		* registration's transient textures and the kept textures' extents.
		*/
		void MakeWorldTargets(WorldBuild& a_build)
		{
			auto& world = World();
			const auto& a_key = a_build.key;
			// kMAIN as the revision this build is for makes it: the engine's records and the import keep the adopted size until then.
			const auto main = RevisionShapeOf(*ProgramInputs(), RE::RENDER_TARGET::kMAIN);
			a_build.width = main.width;
			a_build.height = main.height;
			a_build.saoLevels = a_key.saoLevels;
			a_build.contrastLevel = ContrastLevel(a_build.saoLevels, main);
			MakeTransient(world.ssrMask, RE::RENDER_TARGET::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED, "ImageSpace::SSRMaskDownsampled");
			MakeTransient(world.saoTemp, RE::RENDER_TARGET::kSAO_TEMP_BLUR, "ImageSpace::SAOBlurTemp");
			KeptExtentLike(world.sao, RE::RENDER_TARGET::kSAO);
			for (auto& history : world.saoHistory)
				KeptExtentLike(history, RE::RENDER_TARGET::kSAO_RAWAO);
		}

		/** @brief The scopes client's (a_water false) or the water blend client's registration in a_build from a_steps. */
		void RegisterWorldPart(WorldBuild& a_build, bool a_water, const std::vector<WorldStep>& a_steps)
		{
			auto& state = IS();
			const auto& table = a_build.table;
			const bool water = a_water;
			const auto p = static_cast<std::uint8_t>(water ? 1 : 0);
			const auto partIndex = static_cast<std::size_t>(water ? PostPart::WorldWater : PostPart::WorldScopes);
			auto& client = state.post[partIndex];
			client.batch.clear();
			auto& part = table->parts[p];
			// Each client of a stage has its own rows. The water client's follow the scopes'.
			if (water)
				part.rowBase = table->parts[0].count;
			std::vector<FrameAnchors::PassDesc> passes;
			for (const auto& step : a_steps) {
				if (step.water != water)
					continue;
				std::string error;
				auto spec = MakeStepSpec(step.desc, part.count, error);
				if (!spec) {
					logger::info("[ORG] ImageSpace: world step {} has no pass ({})", step.desc.name, error);
					continue;
				}
				const auto entry = AddStep(*table, p, step.key, spec);
				if (entry == kGateEntries) {
					logger::error("[ORG] ImageSpace: the world steps do not fit a stage's rows; {} has no pass", step.desc.name);
					continue;
				}
				passes.push_back(StepPassDesc(table, p, entry, client, spec));
			}
			auto desc = PartClientDesc(partIndex, std::move(passes));
			desc.registerResources = [water](org::RenderGraph& a_graph) {
				if (water)
					return;
				const auto& current = World();
				// Only targets kept across frames.
				for (const auto* target : { &current.sao, &current.saoHistory[0], &current.saoHistory[1] })
					if (*target)
						target->texture->Register(a_graph);
			};
			// Rows read the registration's own table, never a newer one's.
			const std::shared_ptr<const StepTable<2>> rows = table;
			if (water)
				desc.rows = [rows](std::array<std::uint64_t, 4>& a_rows) { WorldWaterRows(rows->parts[1], a_rows); };
			else
				desc.rows = [rows](std::array<std::uint64_t, 4>& a_rows) { WorldScopeRows(rows->parts[0], a_rows); };
			desc.repeats = true;
			desc.segmentOnly = FrameAnchors::NamedByStage(client.id);
			// An empty client is no client. Its declaration then registers none.
			if (!desc.passes.empty())
				a_build.descs[p] = std::move(desc);
		}

		/**
		* @brief The scopes and water blend clients' registrations for a_build's key, in Main::RenderWorld's order. Their declarations
		* register them when the revision starts, and the revision switches their builds in. Render thread.
		*/
		void BuildWorldSteps(WorldBuild& a_build)
		{
			MakeWorldTargets(a_build);
			WorldStepList list(a_build);
			list.AddReflections();
			list.AddSao();
			list.AddSnow();
			list.AddComposite();
			list.AddWaterBlend();
			for (const bool water : { false, true })
				RegisterWorldPart(a_build, water, list.steps);
			const auto& table = a_build.table;
			logger::info("[ORG] ImageSpace: the RenderWorld scopes are CS passes: {} scope passes ({} SAO levels, contrast level {}), {} water blend passes, for {}x{} "
						 "(render-size viewports latched per draw), built for the revision starting now",
				table->parts[0].count, a_build.saoLevels, a_build.contrastLevel, table->parts[1].count, a_build.width, a_build.height);
		}
	}

	WorldSteps& World()
	{
		static WorldSteps world;
		return world;
	}

	std::uint32_t EngineFrameCounter()
	{
		if (const auto* inputs = SnapshotInputs(); inputs && inputs->read)
			return inputs->frameCounter;
		static REL::Relocation<const std::uint32_t*> counter{ REL::RelocationID(525008, 411489) };
		return *counter.get();
	}

	std::uint16_t EngineNormalsParity()
	{
		// Native: the snapshot's SSR switch and frame counter, which native's game half also took the world pass's target from.
		if (const auto* world = SnapshotWorld()) {
			if (const auto* inputs = SnapshotInputs(); inputs && inputs->read)
				return static_cast<std::uint16_t>(Native::WorldPass::NormalsTargetOf(world->ssrOn, inputs->frameCounter) & 1);
		}
		return static_cast<std::uint16_t>(Native::WorldPass::EngineNormalsTarget() & 1);
	}

	bool OwnedDescLike(std::int32_t a_like, D3D11_TEXTURE2D_DESC& a_desc, const Frame::Inputs* a_in)
	{
		if (a_like < 0 || a_like >= static_cast<std::int32_t>(RE::RENDER_TARGET::kTOTAL))
			return false;
		const auto& target = globals::game::renderer->GetRuntimeData().renderTargets[a_like];
		if (!target.texture)
			return false;
		a_desc = {};
		target.texture->GetDesc(&a_desc);
		if (a_in) {
			const auto shape = a_in->Get(Frame::Vars::EngineTargetShapes()).colours[static_cast<std::size_t>(a_like)];
			if (!shape.width)
				return false;
			a_desc.Width = shape.width;
			a_desc.Height = shape.height;
		}
		// The engine's texture may be typeless, so use the RTV's format.
		if (target.RTV) {
			D3D11_RENDER_TARGET_VIEW_DESC view{};
			target.RTV->GetDesc(&view);
			a_desc.Format = view.Format;
		}
		a_desc.MipLevels = 1;
		a_desc.ArraySize = 1;
		a_desc.Usage = D3D11_USAGE_DEFAULT;
		a_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
		a_desc.CPUAccessFlags = 0;
		a_desc.MiscFlags = 0;
		return true;
	}

	void MakeTransient(OwnedTarget& a_out, const D3D11_TEXTURE2D_DESC& a_desc, std::string_view a_name)
	{
		a_out.transient = Frame::Resources::Texture2D(a_name, a_desc);
		if (!a_out.transient)
			RenderGraph::Fatal("ImageSpace", fmt::format("the texture {} could not be made", a_name));
		a_out.texture = a_out.transient.get();
		// The engine target may have no memory in native mode, so the format comes from its description, not an import.
		a_out.format = rhi::helpers::ToRHI(a_desc.Format);
		a_out.width = a_desc.Width;
		a_out.height = a_desc.Height;
	}

	void MakeTransient(OwnedTarget& a_out, RE::RENDER_TARGET a_like, std::string_view a_name)
	{
		D3D11_TEXTURE2D_DESC desc{};
		if (!OwnedDescLike(static_cast<std::int32_t>(a_like), desc))
			RenderGraph::Fatal("ImageSpace", fmt::format("the texture {} is made like engine target {}, which the engine has not made", a_name,
				static_cast<std::int32_t>(a_like)));
		MakeTransient(a_out, desc, a_name);
	}

	void DeclareKept(OwnedTarget& a_out, std::string_view a_name, Frame::Dependencies a_dependencies, KeptDescFn a_desc)
	{
		D3D11_TEXTURE2D_DESC first{};
		if (!a_desc(Frame::Inputs(nullptr), first))
			RenderGraph::Fatal("ImageSpace", fmt::format("{} has no description: the engine target it is made like is missing", a_name));
		a_out.declared = Frame::DeclareTexture2D(std::string(a_name), std::move(a_dependencies),
			[a_desc, first](const Frame::Inputs& a_in) {
				D3D11_TEXTURE2D_DESC desc = first;
				if (!a_desc(a_in, desc)) {
					desc = first;
					desc.Width = desc.Height = 1;
				}
				desc.Format = first.Format;
				return desc;
			},
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::History, .birth = Frame::Birth::Zero() });
		a_out.texture = a_out.declared.Get();
		a_out.format = rhi::helpers::ToRHI(first.Format);
		a_out.width = first.Width;
		a_out.height = first.Height;
	}

	void DeclareKept(OwnedTarget& a_out, RE::RENDER_TARGET a_like, std::string_view a_name)
	{
		const auto like = static_cast<std::int32_t>(a_like);
		DeclareKept(a_out, a_name, Frame::DependsOn(Frame::Vars::DisplaySize()),
			[like](const Frame::Inputs& a_in, D3D11_TEXTURE2D_DESC& a_desc) { return OwnedDescLike(like, a_desc, &a_in); });
	}

	void KeptExtentLike(OwnedTarget& a_target, std::int32_t a_like)
	{
		D3D11_TEXTURE2D_DESC desc{};
		const bool found = OwnedDescLike(a_like, desc);
		a_target.width = found ? desc.Width : 1u;
		a_target.height = found ? desc.Height : 1u;
	}

	std::uint32_t EngineSaoLevels()
	{
		static REL::Relocation<const std::uint32_t*> levels{ REL::RelocationID(528105, 415050) };
		return *levels.get();
	}

	void DeclareWorldSteps()
	{
		auto& world = World();
		// The fog-only composite reads the blurred AO in frames where SAO drew nothing, so it is kept across frames.
		DeclareKept(world.sao, RE::RENDER_TARGET::kSAO, "ImageSpace::SAO");
		DeclareKept(world.saoHistory[0], RE::RENDER_TARGET::kSAO_RAWAO, "ImageSpace::SAORawAO0");
		DeclareKept(world.saoHistory[1], RE::RENDER_TARGET::kSAO_RAWAO, "ImageSpace::SAORawAO1");
		// EnabledSSR picks the SSR raymarch's program, so its change registers the clients again with a revision. The ratios are no
		// dependency: the render-size viewports are latched at each draw.
		const auto dependencies = Frame::DependsOn(Frame::Vars::DisplaySize(), Frame::Vars::EngineImageSpace(), globals::features::dynamicCubemaps.settings.EnabledSSR);
		world.group.Declare({ PostPart::WorldScopes, PostPart::WorldWater }, dependencies, [](const Frame::Inputs& a_in) { return WorldKeyOf(a_in); },
			[](WorldBuild& a_build) { BuildWorldSteps(a_build); });
	}

	void NoteWorldBegin()
	{
		World().described = WorldFieldsNow();
	}

	WorldScope WorldStepScope()
	{
		const auto& world = World();
		if (!IS().on || !world.group.Registered())
			return WorldScope::None;
		return world.scope;
	}

	bool StageWorldKey(const StepKey& a_key, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups)
	{
		auto& state = IS();
		auto& world = World();
		const auto parity = static_cast<std::uint16_t>(Frame::Driver::Current().parity);
		const auto what = [&] { return fmt::format("world step {} (variant {:#x})", kEffects[a_effect].effectName, a_key.variant); };
		const auto find = world.group.Find(a_key);
		// Behind: the engine draws for variables the build the frame runs was not made for, such as a new size.
		if (!world.group.Draws(find, Frame::SegmentId::Deferred, what, "in a RenderWorld scope"))
			return true;
		const auto entry = find.at.entry;
		const auto& part = find.Part();
		const bool water = a_key.scope == WorldScope::WaterBlend;
		auto& client = state.post[static_cast<std::size_t>(world.group.PartOf(find.at.part))];
		// Under water the water blend is a step of the sun stage.
		const auto segment = StageOf(client.id, Frame::SegmentId::Deferred);
		if (!RowOn(segment, part.RowOf(entry))) {
			// The description at Begin has it on, so the build the frame runs was made for a key without it: lag. So is a step the
			// engine turned on after Begin (the first world frame sets the composite's state late); the next Begin reads it. Else a mismatch.
			if (water || WorldStepOn(a_key, world.described, parity, false) || WorldStepOn(a_key, WorldFieldsNow(), parity, false))
				Frame::Driver::NoteStepLag(segment, client.id, what());
			else
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NotInDescription, segment,
					fmt::format("{} is drawn, and the scopes' state the frame's description read at Begin has it off", what()));
			return true;
		}
		if (!part.Made(entry)) {
			// Its graph build left the pass out (MakePass says why).
			Frame::Driver::NoteStepLag(segment, client.id, what());
			return true;
		}
		return StageStep(client, entry, part.SpecOf(entry), a_effect, a_compute, a_groups);
	}

	bool TakeWorldStep(WorldScope a_scope, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups)
	{
		auto& world = World();
		const auto id = kEffects[a_effect].id;
		using E = Effects;
		std::uint16_t variant = 0;
		const auto parity = static_cast<std::uint16_t>(Frame::Driver::Current().parity);
		switch (id) {
		case E::ISDownsampleIgnoreBrightest:
		case E::ISDownsampleIgnoreBrightestCS:
			variant = Variant::Parity(EngineNormalsParity());
			break;
		case E::ISReflectionsRayTracing:
			{
				static REL::Relocation<const bool*> downsample{ REL::RelocationID(513568, 391448) };
				static REL::Relocation<const std::int32_t*> mode{ REL::RelocationID(513454, 391287) };
				// Only the raster downsample (divider 2 or 3) moves the ray march's input to the mask.
				variant = (*downsample.get() && *mode.get() > 1 && *mode.get() != 4) ? Variant::kRayMarchMask : Variant::Parity(EngineNormalsParity());
				break;
			}
		case E::ISMinify:
		case E::ISMinifyContrast:
			// RenderSSAO draws levels 1 to count - 1 in order, once each.
			variant = static_cast<std::uint16_t>(++world.minifyLevel);
			break;
		case E::ISSAORawAO:
		case E::ISSAORawAONoTemporal:
			variant = Variant::SaoRawAo(EngineNormalsParity(), parity);
			break;
		case E::ISSAOBlurH:
			variant = Variant::SaoBlurH(parity);
			break;
		case E::ISSAOCompositeSAO:
		case E::ISSAOCompositeSAOFog:
		case E::ISSAOCompositeFog:
			{
				static REL::Relocation<const bool*> blur{ REL::RelocationID(528114, 415059) };
				const std::uint16_t form = id == E::ISSAOCompositeSAO ? 0 : id == E::ISSAOCompositeSAOFog ? 1 : 2;
				variant = Variant::SaoComposite(form, *blur.get(), EngineNormalsParity());
				break;
			}
		case E::ISCopy:
			variant = Variant::kSaoCompositeCopy;
			break;
		case E::ISWaterBlend:
			variant = Variant::WaterBlend(EngineFrameCounter() & 1u, EngineNormalsParity());
			break;
		default:
			break;
		}
		return StageWorldKey({ a_scope, id, variant }, a_effect, a_compute, a_groups);
	}
}
