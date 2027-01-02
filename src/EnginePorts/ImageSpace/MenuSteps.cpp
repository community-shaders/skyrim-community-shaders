#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/UiTargets.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "State.h"
#include "Utils/Logging.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		/** @brief In the order of MenuBuild's parts. */
		constexpr std::array<PostPart, 5> kMenuParts{ PostPart::Menu, PostPart::Frozen, PostPart::FaceTint, PostPart::BookPages, PostPart::LocalMap };

		/** @brief Parts of one entry each. */
		constexpr std::uint8_t kFrozenPart = 1;
		constexpr std::uint8_t kTintPart = 2;

		/** @brief One entry per kBOOK_TEXT target. */
		constexpr std::uint8_t kBookPart = 3;

		constexpr std::uint8_t kLocalMapPart = 4;

		/** @brief None while the engine is not ready. */
		template <class Values>
		std::optional<MenuKey> MenuKeyOf(const Values& a_values)
		{
			const auto shape = ReadyShape(a_values);
			if (!shape)
				return std::nullopt;
			return MenuKey{ a_values.Get(Frame::Vars::DisplaySize()), shape->luminanceLevels, shape->effects, shape->states,
				Engine::UiTargets::With(a_values.Get(Frame::Vars::HdrEnabled())).hdr };
		}

		/** @brief First in the UI stage. */
		constexpr StepKey FrozenKey()
		{
			return { WorldScope::MenuCopy, Effects::ISCopy, { .in = RE::RENDER_TARGET::kMENUBG, .out = RE::RENDER_TARGET::kFRAMEBUFFER } };
		}

		/** @brief A step of both the pre-depth stage and the UI stage. */
		constexpr StepKey TintKey()
		{
			return { WorldScope::MenuCopy, Effects::ISAlphaBlend };
		}

		/** @brief BookMenu::PreDisplay (AE 51052) draws up to four pages, into kBOOK_TEXT_0 + page. */
		constexpr std::uint32_t kBookPages = 4;

		constexpr StepKey BookKey(std::uint32_t a_page)
		{
			return { WorldScope::MenuCopy, Effects::ISCopy, { .in = kLoadedSource, .out = RE::RENDER_TARGET::kBOOK_TEXT_0 + static_cast<std::int32_t>(a_page) } };
		}

		/** @brief In the engine's order. Empty before the engine made kMAIN. a_hdr as MenuKey::hdr. */
		std::vector<KeyedStep> MenuStepList(std::uint32_t a_levels, bool a_hdr)
		{
			std::vector<KeyedStep> steps;
			const auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
			if (!targets[RE::RENDER_TARGET::kMAIN].texture)
				return steps;
			using E = Effects;
			using T = RE::RENDER_TARGET;
			const auto engine = [](std::int32_t a_target) { return StepTexture::Engine(a_target); };
			constexpr StepSampler kLinear{ 0, 1 };
			// The engine call's source and destination, which only key the steps: they read the display pair and write the interface's target.
			constexpr std::int32_t kSource = T::kMAIN, kFinal = T::kFRAMEBUFFER;
			const auto interfaceTarget = engine(a_hdr ? kHdrUiOutput : kFinal);
			const std::uint32_t permutation = a_hdr ? kHdrUiPermutation : 0u;
			const auto display = StepTexture::Engine(kDisplayMain);
			const auto add = [&](const StepKey& a_key, StepDesc a_desc) {
				a_desc.effect = a_key.effect;
				steps.push_back({ a_key, std::move(a_desc) });
			};
			// A menu scene's HDR effect.
			if (HdrLevelsFit(a_levels)) {
				const HdrPlace kPlace{ .menu = true, .source = kSource, .final = kFinal };
				StepDesc down{ .name = "hdr.downsample", .output = engine(T::kHDR_DOWNSAMPLE0) };
				down.Read(0, display, kLinear);
				add(HdrStepOf(kPlace, E::ISHDRDownSample4, 0)->key, std::move(down));
				AddHdrSteps(kPlace, a_levels,
					{ .adapted = { engine(HdrLastTarget(a_levels, 0)), engine(HdrLastTarget(a_levels, 1)) }, .bloomSwap = engine(T::kHDR_BLURSWAP), .bloom = engine(T::kHDR_BLOOM) },
					[&](const HdrStep& a_step, StepDesc a_desc) { add(a_step.key, std::move(a_desc)); });
				for (const bool fade : { false, true })
					for (std::uint16_t p = 0; p < 2; ++p) {
						StepDesc d{ .name = fmt::format("tonemap{}.p{}", fade ? ".fade" : "", p), .output = interfaceTarget, .permutation = permutation };
						d.Read(0, engine(T::kHDR_BLOOM), kLinear);
						d.inputs[1] = display;
						d.Read(2, engine(HdrLastTarget(a_levels, p)), kLinear);
						add(HdrStepOf(kPlace, fade ? E::ISHDRTonemapBlendCinematicFade : E::ISHDRTonemapBlendCinematic, p)->key, std::move(d));
					}
			}
			// The copy hides the whole scene. kMAIN's alpha does not say that: a loading screen's model is drawn over a clear to alpha 0.
			StepDesc copy{ .name = "copy.main", .output = interfaceTarget, .permutation = permutation };
			copy.inputs[0] = display;
			add({ WorldScope::MenuCopy, E::ISCopy, { .in = kSource, .out = kFinal } }, std::move(copy));
			if (!a_hdr) {
				// Alpha write mode 1 (SE 100412).
				StepDesc d{ .name = "copy.frozen", .output = interfaceTarget, .blend = PackBlend(0, 0, 1, 0) };
				d.inputs[0] = engine(T::kMENUBG);
				add(FrozenKey(), std::move(d));
			}

			// LocalMapRenderer::Render (AE 16335), after the local map's batches in the UI stage and before the displays that read it.
			if (targets[T::kLOCAL_MAP].texture && targets[T::kLOCAL_MAP_SWAP].texture) {
				StepDesc d{ .name = "localmap", .output = engine(T::kLOCAL_MAP) };
				d.inputs[0] = engine(T::kLOCAL_MAP_SWAP);
				add({ WorldScope::MenuCopy, E::ISLocalMap, { .in = T::kLOCAL_MAP_SWAP, .out = T::kLOCAL_MAP } }, std::move(d));
			}

			// BookMenu::PreDisplay's RenderEffect texture form (effect 0x22). Point sampling and clamp are the call's ImageSpaceTexture defaults.
			for (std::uint32_t page = 0; page < kBookPages; ++page) {
				const auto target = T::kBOOK_TEXT_0 + static_cast<std::int32_t>(page);
				if (!targets[target].texture)
					continue;
				StepDesc d{ .name = fmt::format("book.page{}", page), .output = engine(target), .latched = 1, .permutation = kLoadedSourcePermutation };
				add(BookKey(page), std::move(d));
			}

			// Sixteen loaded tint masks blended over grey.
			if (targets[T::kPLAYER_FACEGEN_TINT].texture) {
				StepDesc d{ .name = "facetint", .output = engine(T::kPLAYER_FACEGEN_TINT), .latched = 0xFFFF };
				add(TintKey(), std::move(d));
			}
			return steps;
		}

		void BuildMenuSteps(MenuBuild& a_build)
		{
			auto& state = IS();
			const auto& table = a_build.table;
			const auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
			if (!targets[RE::RENDER_TARGET::kMAIN].texture)
				return;

			for (const auto part : kMenuParts)
				state.post[static_cast<std::size_t>(part)].batch.clear();
			std::array<std::vector<FrameAnchors::PassDesc>, kMenuParts.size()> partPasses;
			for (const auto& step : MenuStepList(a_build.key.levels, a_build.key.hdr)) {
				// The menu client's steps take its next entry. The others have the entry their part says.
				const bool book = step.key.scope == WorldScope::MenuCopy && step.key.effect == Effects::ISCopy && step.key.variant.in == kLoadedSource;
				const auto p = static_cast<std::uint8_t>(step.key == FrozenKey() ? kFrozenPart : step.key == TintKey()              ? kTintPart :
																							 book                                   ? kBookPart :
																							 step.key.effect == Effects::ISLocalMap ? kLocalMapPart :
																																	  0);
				auto& owner = state.post[static_cast<std::size_t>(kMenuParts[p])];
				if (p != 0 && p != kBookPart && table->parts[p].count != 0)
					continue;
				// Every UI stage hook runs before its commit, so an unused step skips and folds its barriers.
				if (auto pass = AddStepPass(table, p, step, owner, "menu")) {
					// No rows: the engine opens the passes it draws.
					pass->row = -1;
					partPasses[p].push_back(std::move(*pass));
				}
			}
			for (std::size_t part = 0; part < kMenuParts.size(); ++part) {
				if (partPasses[part].empty())
					continue;
				auto& desc = a_build.descs[part].emplace(PartClientDesc(static_cast<std::size_t>(kMenuParts[part]), std::move(partPasses[part])));
				// Each engine call of a frame is its own tap.
				desc.repeats = true;
			}
			if (!a_build.descs[kFrozenPart] && !a_build.key.hdr)
				logger::info("[ORG] ImageSpace: the frozen composite has no pass; a menu over a frozen world draws no frozen frame");
			logger::info(
				"[ORG] ImageSpace: the menus' and the loading screen's composites are CS passes: {} passes ({} luminance levels), built "
				"for the revision starting now",
				table->parts[0].count, a_build.key.levels);
		}

		struct LoadedSources
		{
			SourcesAt sources{};
			std::shared_ptr<const void> owners;
		};

		/**
		* @brief The loaded textures of a_slots, held with the run. An unset slot and one that can never be read get the null texture.
		* @return False while a texture is still loading. These steps' results are kept (a baked face, a page of a book), so the caller asks again.
		*/
		bool ResolveLoadedSources(std::uint32_t a_slots, const std::array<ID3D11ShaderResourceView*, kMaxSlots>& a_views, LoadedSources& a_out)
		{
			auto owners = std::make_shared<std::vector<std::shared_ptr<const void>>>();
			a_out.sources = {};
			for (std::uint32_t slot = 0; slot < kMaxSlots; ++slot) {
				if (!(a_slots & (1u << slot)))
					continue;
				auto* view = a_views[slot];
				auto& textures = ::DCLF::GpuTextures::Get();
				auto resolved = textures.ResolveBinding(view, kImageSpaceTag);
				if (resolved.State().answer == Util::Answer::Never) {
					static Util::ReasonLog s_unread("[ORG] ImageSpace: a loaded-texture step reads the null texture", spdlog::level::warn);
					s_unread.Report("a texture could not be taken over", ::DCLF::GpuTextures::DescribeFailure(view, slot, resolved.State()));
				}
				::DCLF::GpuTextures::Binding binding;
				const auto outcome = textures.OrNull(std::move(resolved)).Take(binding);
				if (outcome.Waits())
					return false;
				a_out.sources[slot] = binding.index;
				if (binding.owner)
					owners->push_back(std::move(binding.owner));
			}
			a_out.owners = std::move(owners);
			return true;
		}
	}

	MenuSteps& Menu()
	{
		static MenuSteps menu;
		return menu;
	}

	void DeclareMenuSteps()
	{
		const auto dependencies = Frame::DependsOn(Frame::Vars::DisplaySize(), Frame::Vars::EngineTargetShapes(), Frame::Vars::EngineImageSpace(), Frame::Vars::HdrEnabled());
		Menu().group.Declare(kMenuParts, dependencies, [](const Frame::Inputs& a_in) { return MenuKeyOf(a_in); }, [](MenuBuild& a_build) { BuildMenuSteps(a_build); });
	}

	void WantMenuPrograms(const Frame::Vars::ImageSpaceShape& a_shape)
	{
		if (!IS().on || a_shape.effects == 0)
			return;
		// For the HDR state the frames start with. The other state's are built before the revision that switches HDR.
		const bool hdr = Engine::UiTargets::With(Frame::Vars::Written(Frame::Vars::HdrEnabled())).hdr;
		std::size_t made = 0;
		for (const auto& step : MenuStepList(a_shape.luminanceLevels, hdr)) {
			std::string error;
			made += MakeStepSpec(step.desc, 0, error) ? 1 : 0;
		}
		logger::info("[ORG] ImageSpace: the composites' programs are wanted for {} steps ({} luminance levels), before their first revision", made,
			a_shape.luminanceLevels);
	}

	bool StageMenuCopy(std::int32_t a_source, std::int32_t a_destination, ID3D11ShaderResourceView* a_view)
	{
		const std::array<ID3D11ShaderResourceView*, kMaxSlots> sources{ a_view };
		return StageMenuKey({ WorldScope::MenuCopy, Effects::ISCopy, { .in = a_source, .out = a_destination } }, { .sources = &sources });
	}

	bool StageMenuKey(const StepKey& a_key, const StepInput& a_input)
	{
		auto& menu = Menu();
		// A menu can draw before the first revision, such as the first loading screen.
		if (!menu.group.Registered())
			return false;
		const auto effect = NativePost::EffectIndex(a_key.effect);
		const auto name = kEffects[effect].effectName;
		if (a_key == FrozenKey()) {
			// In a capture frame the post stage left the final image in the final target. Nothing to draw.
			const auto& frame = Frame::Driver::Current();
			if (frame.kind == Frame::Kind::FrozenWorld && frame.capture)
				return true;
			// With HDR on, the scene texture still holds the frozen world, which the HDR composite reads.
			if (Engine::UiTargets::DrawsIntoHdrUi())
				return true;
		}
		const auto find = menu.group.Find(a_key, Anchor::ImageSpace);
		// New sizes whose revision is not adopted yet.
		if (find.found == StepFound::Behind)
			return false;
		if (find.found == StepFound::NoPass) {
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Count,
				fmt::format("{}{} of a menu has no CS pass; it draws nothing", name, VariantText(a_key.variant)));
			return true;
		}
		const bool isTint = find.at.part == kTintPart;
		auto& client = menu.group.ClientOf(find);
		if (!find.place.InStage()) {
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NotDeclared, isTint ? Frame::SegmentId::Count : Frame::SegmentId::Ui,
				fmt::format("{}{} of {} came while no open stage holds the client; it draws nothing", name, VariantText(a_key.variant), client.id));
			return true;
		}
		const auto entry = find.at.entry;
		if (find.found == StepFound::NotHeld || !find.Part().Made(entry)) {
			// Nothing is drawn until the schedule holds the build.
			if (menu.lagged++ == 0)
				logger::info("[ORG] ImageSpace: {} waits for the build with the menu composites; it draws nothing until then (counted)", name);
			return false;
		}
		const auto* spec = find.Part().SpecOf(entry);
		const auto latched = spec ? LatchedSlots(spec->key.effect, spec->permutation) : 0u;
		if (latched && !a_input.sources)
			RenderGraph::Fatal(name, "a step that reads loaded textures was staged without them");
		LoadedSources loaded;
		if (latched && !ResolveLoadedSources(latched, *a_input.sources, loaded))
			return false;
		StageStep(client, entry, spec, effect, a_input);
		if (latched) {
			client.batch.back().sources = loaded.sources;
			client.batch.back().source = std::move(loaded.owners);
		}
		return true;
	}
}
