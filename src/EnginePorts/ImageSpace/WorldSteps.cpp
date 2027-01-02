// The reflections, SAO, snow pass and water blend as CS passes, wherever the deferred+water stage runs. NativeWorld.cpp stages them.

#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Hooks.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "Features/DynamicCubemaps.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WorldPass.h"

#include <OpenRenderGraph/Host/HostOptions.h>
#include <rhi_helpers.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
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
		/** @brief The first level whose source is at most 16 high (RenderSSAO, SE 100520), or 0. */
		std::uint32_t ContrastLevel(const Engine::Targets::Shape& a_main)
		{
			for (std::uint32_t level = 1; level < Targets::kNativeCameraZLevels; ++level)
				if ((a_main.height >> (level - 1)) <= 16)
					return level;
			return 0;
		}

		/** @brief The engine's target for an SAO image. RenderSSAO adds its half-size flag to the index: each _DOWNSCALED target follows its full one. */
		RE::RENDER_TARGET SaoTarget(RE::RENDER_TARGET a_full, bool a_half)
		{
			static_assert(RE::RENDER_TARGET::kSAO_DOWNSCALED == RE::RENDER_TARGET::kSAO + 1);
			static_assert(RE::RENDER_TARGET::kSAO_RAWAO_DOWNSCALED == RE::RENDER_TARGET::kSAO_RAWAO + 1);
			static_assert(RE::RENDER_TARGET::kSAO_TEMP_BLUR_DOWNSCALED == RE::RENDER_TARGET::kSAO_TEMP_BLUR + 1);
			return static_cast<RE::RENDER_TARGET>(static_cast<std::int32_t>(a_full) + (a_half ? 1 : 0));
		}

		/** @brief None while the engine is not ready. */
		template <class Values>
		std::optional<WorldKey> WorldKeyOf(const Values& a_values)
		{
			const auto shape = ReadyShape(a_values);
			if (!shape)
				return std::nullopt;
			// The setting counts only while Dynamic Cubemaps is loaded.
			const auto& dynamicCubemaps = globals::features::dynamicCubemaps;
			const std::uint32_t ssr = dynamicCubemaps.loaded && a_values.Get(dynamicCubemaps.settings.EnabledSSR) ? 1u : 0u;
			return WorldKey{ Frame::Vars::WorldSize(a_values), shape->effects, shape->states, ssr, shape->sao, shape->saoHalf,
				HasFocusDistance(a_values.Get(Frame::Vars::DisplaySize())) };
		}

		/**
		* @brief Whether a scope step is on in a frame whose description read a_fields at Begin. For a build key, every step whose choice is made late is on.
		*/
		bool WorldStepOn(const StepKey& a_key, const PostChain::WorldFields& a_fields, std::uint16_t a_parity, bool a_buildKey)
		{
			switch (a_key.scope) {
			case WorldScope::Reflections:
				if (!a_fields.ssr)
					return false;
				switch (a_key.effect) {
				case Effects::ISDownsampleIgnoreBrightest:
					return a_fields.ssrDownsample == 1;
				case Effects::ISReflectionsRayTracing:
					// The masked step reads the downsampled mask, the others the normals of their parity. Divider 4 takes one of the others: the
					// engine's compute downsample there writes a mask its ray march does not read (AE 107146), so CS leaves it out.
					return a_key.variant.masked == (a_fields.ssrDownsample == 1);
				case Effects::ISReflectionBlurHCS:
				case Effects::ISReflectionBlurVCS:
					return a_fields.ssrBlur;
				default:
					return true;
				}
			case WorldScope::Ssao:
				// A build keeps the focus for the first frame whose depth of field follows the depth.
				if (a_key.effect == kFocusDepthEffect)
					return a_fields.saoFocus || a_buildKey;
				if (!a_fields.saoDraws)
					return false;
				if ((a_key.effect == Effects::ISSAORawAO && !a_fields.saoTemporal) || (a_key.effect == Effects::ISSAORawAONoTemporal && a_fields.saoTemporal))
					return false;
				if (a_key.effect == Effects::ISSAORawAO || a_key.effect == Effects::ISSAORawAONoTemporal || a_key.effect == Effects::ISSAOBlurH)
					return a_buildKey || a_key.variant.parity == a_parity;
				return true;
			case WorldScope::Snow:
				return a_buildKey || a_fields.saoComposite;
			case WorldScope::SsaoComposite:
				{
					// A build keeps the form with fog for the first frame that needs it.
					const auto form = a_key.variant.form;
					const std::uint32_t fogged = a_fields.saoForm < 2 ? 1 : 2;
					const bool drawn = a_fields.saoComposite && form == a_fields.saoForm;
					return (drawn || (a_buildKey && form == fogged)) && a_key.variant.blurred == a_fields.ssrBlur;
				}
			default:
				return true;
			}
		}

		/**
		* @brief The scope passes this frame has on, read at Begin. Variants picked late, like the normals parity, are both on and the hook opens the
		* one drawn.
		*/
		void WorldScopeRows(const StepPart& a_part, std::array<std::uint64_t, 4>& a_rows)
		{
			const auto fields = PostChain::ReadWorld();
			const auto parity = static_cast<std::uint16_t>(FrameAnchors::DescribedParity());
			const bool key = FrameAnchors::DescribingKey();
			for (std::uint32_t entry = 0; entry < a_part.count; ++entry)
				if (const auto row = a_part.RowOf(entry); row < 256 && WorldStepOn(a_part.keys[entry], fields, parity, key))
					a_rows[row / 64] |= 1ull << (row % 64);
		}

		/** @brief The world steps in Main::RenderWorld's order. Each Add appends one scope's steps. */
		class WorldStepList
		{
		public:
			explicit WorldStepList(const WorldBuild& a_build) :
				world(World()), key(a_build.key), build(a_build) {}

			void AddReflections()
			{
				for (std::uint16_t p = 0; p < 2; ++p) {
					StepDesc d{ .name = fmt::format("ssr.downsample.n{}", p), .output = Owned(world.ssrMask), .area = StepArea::Render };
					d.Read(0, Normals(p), { 4, 1 });
					Add(WorldScope::Reflections, E::ISDownsampleIgnoreBrightest, { .normals = p }, std::move(d));
				}
				for (std::uint32_t v = 0; v < 3; ++v) {
					StepDesc d{ .name = v == 2 ? std::string("ssr.raymarch.mask") : fmt::format("ssr.raymarch.n{}", v), .output = Engine(T::kSSR_RAW), .area = StepArea::Render };
					d.inputs[0] = v == 2 ? Owned(world.ssrMask) : Normals(v);
					d.inputs[1] = Engine(T::kMAIN);
					d.inputs[2] = mainDepth;
					// The engine binds kMAIN_ONLY_ALPHA, which nothing draws into here.
					d.Read(3, StepTexture::Engine(kDefaultTextureInput | 0), { 0, 1 });
					d.inputs[4] = reflections;
					d.samplers[1] = { 0, 1 };
					d.permutation = key.ssr ? kSsrPermutation : 0u;
					Add(WorldScope::Reflections, E::ISReflectionsRayTracing, { .normals = v == 2 ? 0u : v, .masked = v == 2 }, std::move(d));
				}
				StepDesc h{ .name = "ssr.blur.h", .output = Engine(T::kSSR_BLURRED0) };
				h.inputs[0] = Engine(T::kSSR_RAW);
				Add(WorldScope::Reflections, E::ISReflectionBlurHCS, {}, std::move(h));
				StepDesc v{ .name = "ssr.blur.v", .output = Engine(T::kSSR) };
				v.inputs[0] = Engine(T::kSSR_BLURRED0);
				Add(WorldScope::Reflections, E::ISReflectionBlurVCS, {}, std::move(v));
			}

			void AddSao()
			{
				// kSAO_CAMERAZ stays an engine target because Upscaling's depth upscale writes it too. Levels are point filtered up to level 4 and
				// linear after, as in RenderSSAO.
				StepDesc camera{ .name = "sao.cameraz", .output = Engine(T::kSAO_CAMERAZ, 0), .area = StepArea::Render };
				camera.inputs[0] = depthCopy;
				Add(WorldScope::Ssao, E::ISSAOCameraZ, {}, std::move(camera));
				for (std::uint32_t level = 1; level < Targets::kNativeCameraZLevels; ++level)
					for (const bool contrast : { false, true }) {
						if (contrast && level != build.contrastLevel)
							continue;
						StepDesc d{ .name = fmt::format("sao.minify{}{}", contrast ? ".contrast" : "", level), .output = Engine(T::kSAO_CAMERAZ, level) };
						d.Read(0, Engine(T::kSAO_CAMERAZ, level - 1), { 0, static_cast<std::uint8_t>(level > 4 ? 1 : 0) });
						Add(WorldScope::Ssao, contrast ? E::ISMinifyContrast : E::ISMinify, { .index = level }, std::move(d));
					}
				// The depth of field's focus distance (WorldSteps::focus), with or without SAO.
				if (key.focus) {
					StepDesc d{ .name = "sao.focus", .output = Owned(world.focus) };
					d.inputs[0] = depthCopy;
					Add(WorldScope::Ssao, kFocusDepthEffect, {}, std::move(d));
				}
				// Without SAO its textures are one texel.
				if (!key.sao)
					return;
				// The temporal form reads the other history.
				for (const bool temporal : { true, false })
					for (std::uint16_t h = 0; h < 2; ++h)
						for (std::uint16_t p = 0; p < 2; ++p) {
							StepDesc d{ .name = fmt::format("sao.rawao{}.h{}.n{}", temporal ? "" : ".notemporal", h, p), .output = Owned(world.saoHistory[h]), .area = StepArea::Render };
							d.inputs[0] = Engine(T::kSAO_CAMERAZ);
							d.inputs[1] = Normals(p);
							if (temporal)
								d.Read(2, Owned(world.saoHistory[1 - h]), { 0, 1 });
							d.Read(3, Engine(T::kMOTION_VECTOR), { 0, 1 });
							d.samplers[0] = { 0, 2 };
							d.samplers[1] = { 0, 1 };
							Add(WorldScope::Ssao, temporal ? E::ISSAORawAO : E::ISSAORawAONoTemporal, { .parity = h, .normals = p }, std::move(d));
						}
				for (std::uint16_t h = 0; h < 2; ++h) {
					StepDesc d{ .name = fmt::format("sao.blur.h{}", h), .output = Owned(world.saoTemp), .area = StepArea::Render };
					d.Read(0, Owned(world.saoHistory[h]), { 0, 3 });
					Add(WorldScope::Ssao, E::ISSAOBlurH, { .parity = h }, std::move(d));
				}
				StepDesc blur{ .name = "sao.blur.v", .output = Owned(world.sao), .area = StepArea::Render };
				blur.Read(0, Owned(world.saoTemp), { 0, 3 });
				Add(WorldScope::Ssao, E::ISSAOBlurV, {}, std::move(blur));
			}

			void AddSnow()
			{
				StepDesc d{ .name = "snow.copy", .output = Engine(T::kSNOW_SWAP) };
				d.inputs[0] = Engine(T::kMAIN);
				Add(WorldScope::Snow, E::ISCopySubRegionCS, {}, std::move(d));
			}

			void AddComposite()
			{
				// Form 3, with neither SAO nor fog, would copy kMAIN to itself, so it has no pass.
				constexpr std::array<E::ImageSpaceEffectEnum, 3> kComposite{ E::ISSAOCompositeSAO, E::ISSAOCompositeSAOFog, E::ISSAOCompositeFog };
				for (std::uint16_t form = key.sao ? 0 : 2; form < 3; ++form)
					for (const bool blur : { false, true })
						for (std::uint16_t p = 0; p < 2; ++p) {
							StepDesc d{ .name = fmt::format("sao.composite{}{}.n{}", form, blur ? ".blurred" : "", p), .output = Engine(T::kMAIN), .area = StepArea::Render };
							d.inputs[0] = Engine(T::kSNOW_SWAP);
							if (form < 2)
								d.inputs[1] = Owned(world.sao);
							d.inputs[2] = depthCopy;
							d.inputs[3] = Normals(p);
							d.Read(4, Engine(blur ? T::kSSR : T::kSSR_RAW), { 0, 1 });
							Add(WorldScope::SsaoComposite, kComposite[form], { .normals = p, .form = form, .blurred = blur }, std::move(d));
						}
			}

			/** @brief The water client's. */
			void AddWaterBlend()
			{
				// Odd history parity writes kWATER_2 and reads kWATER_1. They stay engine targets because the skeleton's clears and the deferred path
				// name them. The normals alternate with the snapshot's frame counter, and only while SSR runs, so the history parity cannot name
				// them.
				for (std::uint16_t h = 0; h < 2; ++h)
					for (std::uint16_t n = 0; n < 2; ++n) {
						StepDesc d{ .name = fmt::format("water.blend.h{}.n{}", h, n), .output = Engine(T::kMAIN), .output1 = Engine(h ? T::kWATER_2 : T::kWATER_1), .area = StepArea::Render };
						d.inputs[0] = Engine(T::kRAW_WATER);
						d.Read(1, Engine(h ? T::kWATER_1 : T::kWATER_2), { 0, 1 });
						d.inputs[2] = Engine(T::kMOTION_VECTOR);
						d.inputs[3] = mainDepth;
						d.inputs[4] = Normals(n);
						Add(WorldScope::WaterBlend, E::ISWaterBlend, { .parity = h, .normals = n }, std::move(d));
					}
			}

			std::vector<KeyedStep> steps;

		private:
			using E = Effects;
			using T = RE::RENDER_TARGET;

			static StepTexture Engine(T a_target, std::uint32_t a_mip = AnchorPasses::kAllMips)
			{
				return StepTexture::Engine(a_mip == AnchorPasses::kAllMips ? static_cast<std::int32_t>(a_target) : WithMip(static_cast<std::int32_t>(a_target), a_mip));
			}

			static StepTexture Normals(std::uint32_t a_parity) { return Engine(a_parity ? T::kNORMAL_TAAMASK_SSRMASK_SWAP : T::kNORMAL_TAAMASK_SSRMASK); }

			static StepTexture Owned(const OwnedTarget& a_target) { return StepTexture::Owned(a_target); }

			void Add(WorldScope a_scope, E::ImageSpaceEffectEnum a_effect, const StepVariant& a_variant, StepDesc a_desc)
			{
				a_desc.effect = a_effect;
				steps.push_back({ { a_scope, a_effect, a_variant }, std::move(a_desc) });
			}

			const WorldSteps& world;
			const WorldKey& key;
			const WorldBuild& build;
			const StepTexture mainDepth = StepTexture::Engine(kDepthInput | 0);
			const StepTexture depthCopy = StepTexture::Engine(kDepthInput | 7);
			const StepTexture reflections = StepTexture::Engine(kCubeInput | 0);  // CS binds it with its own sampler
		};

		/** @brief Sets a_build's contrast level and textures. */
		void MakeWorldTargets(WorldBuild& a_build)
		{
			auto& world = World();
			// NativeCameraZExtent sizes the camera depth.
			a_build.contrastLevel = ContrastLevel(RevisionShapeOf(*ProgramInputs(), RE::RENDER_TARGET::kSAO_CAMERAZ));
			MakeTransient(world.ssrMask, RE::RENDER_TARGET::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED, "ImageSpace::SSRMaskDownsampled");
			const bool half = a_build.key.saoHalf;
			if (a_build.key.sao)
				MakeTransient(world.saoTemp, SaoTarget(RE::RENDER_TARGET::kSAO_TEMP_BLUR, half), "ImageSpace::SAOBlurTemp");
			KeptExtentLike(world.sao, SaoTarget(RE::RENDER_TARGET::kSAO, half));
			for (auto& history : world.saoHistory)
				KeptExtentLike(history, SaoTarget(RE::RENDER_TARGET::kSAO_RAWAO, half));
		}

		/** @brief Registers the water blend client (a_water) or the scopes client. */
		void RegisterWorldPart(WorldBuild& a_build, bool a_water, const std::vector<KeyedStep>& a_steps)
		{
			const auto& table = a_build.table;
			const auto p = static_cast<std::uint8_t>(a_water ? 1 : 0);
			const auto partIndex = static_cast<std::size_t>(a_water ? PostPart::WorldWater : PostPart::WorldScopes);
			auto& client = IS().post[partIndex];
			client.batch.clear();
			auto& part = table->parts[p];
			// The water client's rows follow the scopes'.
			if (a_water)
				part.rowBase = table->parts[0].count;
			std::vector<FrameAnchors::PassDesc> passes;
			for (const auto& step : a_steps) {
				if ((step.key.scope == WorldScope::WaterBlend) != a_water)
					continue;
				if (auto pass = AddStepPass(table, p, step, client, "world"))
					passes.push_back(std::move(*pass));
			}
			auto desc = PartClientDesc(partIndex, std::move(passes));
			if (!a_water)
				desc.registerResources = [](org::RenderGraph& a_graph) {
					const auto& current = World();
					for (const auto* target : { &current.sao, &current.saoHistory[0], &current.saoHistory[1] })
						if (*target)
							target->texture->Register(a_graph);
				};
			// The registration's own table, never a newer one's.
			const std::shared_ptr<const StepTable<2>> rows = table;
			if (a_water)
				// Both history parities. The hook opens the frame's.
				desc.rows = [rows](std::array<std::uint64_t, 4>& a_rows) { AllRows(rows->parts[1], a_rows); };
			else
				desc.rows = [rows](std::array<std::uint64_t, 4>& a_rows) { WorldScopeRows(rows->parts[0], a_rows); };
			desc.repeats = true;
			if (!desc.passes.empty())
				a_build.descs[p] = std::move(desc);
		}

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
			logger::info(
				"[ORG] ImageSpace: the RenderWorld scopes are CS passes: {} scope passes ({} SAO levels, contrast level {}), {} water blend passes "
				"(render-size viewports latched per draw), built for the revision starting now",
				table->parts[0].count, Targets::kNativeCameraZLevels, a_build.contrastLevel, table->parts[1].count);
		}
	}

	WorldSteps& World()
	{
		static WorldSteps world;
		return world;
	}

	std::uint16_t EngineNormalsParity()
	{
		// What the game half took the world pass's target from.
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
		REX::W32::AsReal(target.texture)->GetDesc(&a_desc);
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
			REX::W32::AsReal(target.RTV)->GetDesc(&view);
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

	bool HistoryDescLike(std::int32_t a_like, bool a_kept, D3D11_TEXTURE2D_DESC& a_desc, const Frame::Inputs& a_in)
	{
		if (!OwnedDescLike(a_like, a_desc, &a_in))
			return false;
		if (!a_kept)
			a_desc.Width = a_desc.Height = 1;
		return true;
	}

	void MakeTransient(OwnedTarget& a_out, const D3D11_TEXTURE2D_DESC& a_desc, std::string_view a_name)
	{
		// One per name while its description holds, so a registration does not leave a copy alive in older builds.
		static std::map<std::string, std::shared_ptr<GraphResources::Texture2D>, std::less<>> textures;
		auto& texture = textures[std::string(a_name)];
		if (!texture || std::memcmp(&texture->Desc(), &a_desc, sizeof(a_desc)) != 0)
			texture = std::make_shared<GraphResources::Texture2D>(a_desc, std::string(a_name), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
		if (!*texture)
			RenderGraph::Fatal("ImageSpace", fmt::format("the texture {} could not be made ({}x{}, format {})", a_name, a_desc.Width, a_desc.Height, static_cast<int>(a_desc.Format)));
		a_out.transient = texture;
		a_out.texture = a_out.transient.get();
		// Not from an import: the engine target may have no memory.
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
		a_out.declared = Frame::DeclareTexture2D(std::string(a_name), std::move(a_dependencies), [a_desc, first](const Frame::Inputs& a_in) {
				D3D11_TEXTURE2D_DESC desc = first;
				if (!a_desc(a_in, desc)) {
					desc = first;
					desc.Width = desc.Height = 1;
				}
				desc.Format = first.Format;
				return desc; }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::History, .birth = Frame::Birth::Zero() });
		a_out.texture = a_out.declared.Get();
		a_out.format = rhi::helpers::ToRHI(first.Format);
		a_out.width = first.Width;
		a_out.height = first.Height;
	}

	void DeclareKept(OwnedTarget& a_out, RE::RENDER_TARGET a_like, std::string_view a_name)
	{
		const auto like = static_cast<std::int32_t>(a_like);
		DeclareKept(a_out, a_name, Frame::DependsOn(Frame::Vars::EngineTargetShapes()),
			[like](const Frame::Inputs& a_in, D3D11_TEXTURE2D_DESC& a_desc) { return OwnedDescLike(like, a_desc, &a_in); });
	}

	void KeptExtentLike(OwnedTarget& a_target, std::int32_t a_like)
	{
		D3D11_TEXTURE2D_DESC desc{};
		const bool found = OwnedDescLike(a_like, desc);
		a_target.width = found ? desc.Width : 1u;
		a_target.height = found ? desc.Height : 1u;
	}

	void DeclareWorldSteps()
	{
		auto& world = World();
		// One texel until the SAO is on. Its steps switch in with the same revision.
		const auto declareSao = [](OwnedTarget& a_out, RE::RENDER_TARGET a_like, std::string_view a_name) {
			DeclareKept(a_out, a_name, Frame::DependsOn(Frame::Vars::EngineTargetShapes(), Frame::Vars::EngineImageSpace()),
				[a_like](const Frame::Inputs& a_in, D3D11_TEXTURE2D_DESC& a_desc) {
					const auto shape = a_in.Get(Frame::Vars::EngineImageSpace());
					return HistoryDescLike(SaoTarget(a_like, shape.saoHalf), shape.sao, a_desc, a_in);
				});
		};
		declareSao(world.sao, RE::RENDER_TARGET::kSAO, "ImageSpace::SAO");
		declareSao(world.saoHistory[0], RE::RENDER_TARGET::kSAO_RAWAO, "ImageSpace::SAORawAO0");
		declareSao(world.saoHistory[1], RE::RENDER_TARGET::kSAO_RAWAO, "ImageSpace::SAORawAO1");
		// Kept, so a frame without a focus step reads the last distance.
		const auto camera = static_cast<std::int32_t>(RE::RENDER_TARGET::kSAO_CAMERAZ);
		DeclareKept(world.focus, "ImageSpace::Focus", Frame::DependsOn(Frame::Vars::DisplaySize()), [camera](const Frame::Inputs&, D3D11_TEXTURE2D_DESC& a_desc) {
			if (!OwnedDescLike(camera, a_desc, nullptr))
				return false;
			a_desc.Width = a_desc.Height = a_desc.MipLevels = 1;
			a_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			a_desc.MiscFlags = 0;
			return true;
		});
		// EnabledSSR picks the SSR raymarch's program. The steps' outputs follow the render size. The ratios are no dependency: the render-size
		// viewports are latched at each draw.
		const auto dependencies = Frame::DependsOn(Frame::Vars::DisplaySize(), Frame::Vars::RenderSize(), Frame::Vars::EngineTargetShapes(),
			Frame::Vars::EngineImageSpace(), globals::features::dynamicCubemaps.settings.EnabledSSR);
		world.group.Declare({ PostPart::WorldScopes, PostPart::WorldWater }, dependencies, [](const Frame::Inputs& a_in) { return WorldKeyOf(a_in); }, [](WorldBuild& a_build) { BuildWorldSteps(a_build); });
	}

	void NoteWorldBegin()
	{
		World().described = PostChain::ReadWorld();
	}

	bool StageWorldKey(const StepKey& a_key, std::size_t a_effect, const StepInput& a_input)
	{
		auto& world = World();
		const auto parity = static_cast<std::uint16_t>(Frame::Driver::Current().parity);
		const auto what = [&] { return fmt::format("world step {}{}", kEffects[a_effect].effectName, VariantText(a_key.variant)); };
		const auto find = world.group.Take(a_key, Frame::SegmentId::Deferred, what, "in a RenderWorld scope", [&] {
			// A step turned on after Begin counts as described: the first world frame sets the composite's state late.
			return a_key.scope == WorldScope::WaterBlend || WorldStepOn(a_key, world.described, parity, false) || WorldStepOn(a_key, PostChain::ReadWorld(), parity, false);
		});
		if (!find)
			return false;
		StageStep(world.group.ClientOf(*find), find->at.entry, find->Part().SpecOf(find->at.entry), a_effect, a_input);
		return true;
	}
}
