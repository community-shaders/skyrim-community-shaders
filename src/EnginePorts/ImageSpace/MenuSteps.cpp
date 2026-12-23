// The menu and loading screen composites as CS passes (MenuSteps.h).

#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/StepSource.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/UiTargets.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/PostChain.h"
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
		/** @brief The composites' clients, in their declarations' order. */
		constexpr std::array<PostPart, 5> kMenuParts{ PostPart::Menu, PostPart::Frozen, PostPart::FaceTint, PostPart::BookPages, PostPart::LocalMap };

		/** @brief The part of the book page copies, one entry per kBOOK_TEXT target. */
		constexpr std::uint8_t kBookPart = 3;

		/** @brief The part of the local map's effect. */
		constexpr std::uint8_t kLocalMapPart = 4;

		/** @brief The composites' key at a revision's values, or none while the engine is not ready for them. */
		template <class Values>
		std::optional<MenuKey> MenuKeyOf(const Values& a_values)
		{
			const auto shape = ReadyShape(a_values);
			if (!shape || !IS().on)
				return std::nullopt;
			return MenuKey{ a_values.Get(Frame::Vars::DisplaySize()), shape->luminanceLevels, shape->effects, shape->states,
				Engine::UiTargets::With(a_values.Get(Frame::Vars::HdrEnabled())).hdr };
		}

		void BuildMenuSteps(MenuBuild& a_build);

		/** @brief Its own client, first in the UI stage. */
		constexpr StepKey FrozenKey()
		{
			return { WorldScope::MenuCopy, Effects::ISCopy, Variant::InOut(RE::RENDER_TARGET::kMENUBG, RE::RENDER_TARGET::kFRAMEBUFFER) };
		}

		/** @brief Its own client, a step of both the pre-depth stage and the UI stage. */
		constexpr StepKey TintKey()
		{
			return { WorldScope::MenuCopy, Effects::ISAlphaBlend, 0 };
		}

		/** @brief The kBOOK_TEXT targets BookMenu::PreDisplay (AE 51052) draws pages into: kBOOK_TEXT_0 + page, for up to four pages. */
		constexpr std::uint32_t kBookPages = 4;

		/** @brief Its own client's entry a_page: the page texture copied into kBOOK_TEXT_0 + a_page. */
		constexpr StepKey BookKey(std::uint32_t a_page)
		{
			return { WorldScope::MenuCopy, Effects::ISCopy, Variant::InOut(kLoadedSource, RE::RENDER_TARGET::kBOOK_TEXT_0 + static_cast<std::int32_t>(a_page)) };
		}

		/** @brief One composite step, before its spec is made. */
		struct MenuStep
		{
			StepKey key;
			StepDesc desc;
		};

		/**
		* @brief The composites' steps for a_levels luminance levels, in the engine's order. Empty before the engine made kMAIN.
		* @param a_hdr The interface draws into HDR's UI texture (MenuKey::hdr).
		*/
		std::vector<MenuStep> MenuStepList(std::uint32_t a_levels, bool a_hdr)
		{
			std::vector<MenuStep> steps;
			const auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
			if (!targets[RE::RENDER_TARGET::kMAIN].texture)
				return steps;
			using E = Effects;
			using T = RE::RENDER_TARGET;
			const auto engine = [](std::int32_t a_target) { return StepTexture::Engine(a_target); };
			constexpr StepSampler kLinear{ 0, 1 };
			// The engine call's source and destination, which key the steps. The steps read the scene from the display pair and write the
			// interface's target.
			constexpr std::int32_t kSource = T::kMAIN, kFinal = T::kFRAMEBUFFER;
			const auto interfaceTarget = engine(a_hdr ? kHdrUiOutput : kFinal);
			const std::uint32_t permutation = a_hdr ? kHdrUiPermutation : 0u;
			const auto display = StepTexture::Engine(kDisplayMain);
			const auto add = [&](WorldScope a_scope, E::ImageSpaceEffectEnum a_effect, std::uint16_t a_variant, StepDesc a_desc) {
				a_desc.effect = a_effect;
				steps.push_back({ { a_scope, a_effect, a_variant }, std::move(a_desc) });
			};
			// A menu scene's HDR effect on the engine's own targets, ending with the tonemap into the final target.
			const auto levels = a_levels;
			if (HdrLevelsFit(levels)) {
				const HdrPlace kPlace{ .menu = true, .source = kSource, .final = kFinal };
				{
					StepDesc d{ .name = "hdr.downsample", .output = engine(T::kHDR_DOWNSAMPLE0) };
					d.inputs[0] = display;
					d.samplers[0] = kLinear;
					const auto step = *HdrStepOf(kPlace, E::ISHDRDownSample4, 0);
					add(step.key.scope, step.key.effect, step.key.variant, std::move(d));
				}
				AddHdrSteps(kPlace, levels,
					{ .adapted = { engine(HdrLastTarget(levels, 0)), engine(HdrLastTarget(levels, 1)) }, .bloomSwap = engine(T::kHDR_BLURSWAP), .bloom = engine(T::kHDR_BLOOM) },
					[&](const HdrStep& a_step, StepDesc a_desc) { add(a_step.key.scope, a_step.key.effect, a_step.key.variant, std::move(a_desc)); });
				for (const bool fade : { false, true })
					for (std::uint16_t p = 0; p < 2; ++p) {
						StepDesc d{ .name = fmt::format("tonemap{}.p{}", fade ? ".fade" : "", p), .output = interfaceTarget, .permutation = permutation };
						d.inputs[0] = engine(T::kHDR_BLOOM);
						d.inputs[1] = display;
						d.inputs[2] = engine(HdrLastTarget(levels, p));
						d.samplers[0] = kLinear;
						d.samplers[2] = kLinear;
						const auto step = *HdrStepOf(kPlace, fade ? E::ISHDRTonemapBlendCinematicFade : E::ISHDRTonemapBlendCinematic, p);
						add(step.key.scope, step.key.effect, step.key.variant, std::move(d));
					}
			}
			// kMAIN with every channel written, and kMENUBG with alpha write mode 1 (SE 0x1412e2550).
			{
				// The copy hides the whole scene. kMAIN's alpha is not that: a loading screen's model is drawn over a clear to alpha 0.
				StepDesc d{ .name = "copy.main", .output = interfaceTarget, .permutation = permutation };
				d.inputs[0] = display;
				add(WorldScope::MenuCopy, E::ISCopy, Variant::InOut(T::kMAIN, kFinal), std::move(d));
				// With HDR on, the composite takes the frozen world from the scene texture (StageMenuKey).
				if (!a_hdr) {
					StepDesc f{ .name = "copy.frozen", .output = interfaceTarget, .blend = PackBlend(0, 0, 1, 0) };
					f.inputs[0] = engine(T::kMENUBG);
					add(WorldScope::MenuCopy, E::ISCopy, Variant::InOut(T::kMENUBG, kFinal), std::move(f));
				}
			}

			// The local map (LocalMapRenderer::Render, AE 16335): ISLocalMap from kLOCAL_MAP_SWAP, which its batches drew, into kLOCAL_MAP, which
			// the map menu's displays read. After the local map's batches in the UI stage, before the displays.
			if (targets[T::kLOCAL_MAP].texture && targets[T::kLOCAL_MAP_SWAP].texture) {
				StepDesc d{ .name = "localmap", .output = engine(T::kLOCAL_MAP) };
				d.inputs[0] = engine(T::kLOCAL_MAP_SWAP);
				add(WorldScope::MenuCopy, E::ISLocalMap, Variant::InOut(T::kLOCAL_MAP_SWAP, T::kLOCAL_MAP), std::move(d));
			}

			// The book's page texture into each page's target (BookMenu::PreDisplay's RenderEffect texture form, effect 0x22). t0 is the loaded
			// texture, read by heap index; point sampling and clamp, as the call's ImageSpaceTexture defaults.
			for (std::uint32_t page = 0; page < kBookPages; ++page) {
				const auto target = T::kBOOK_TEXT_0 + static_cast<std::int32_t>(page);
				if (!targets[target].texture)
					continue;
				StepDesc d{ .name = fmt::format("book.page{}", page), .output = engine(target), .latched = 1, .permutation = kLoadedSourcePermutation };
				const auto key = BookKey(page);
				add(key.scope, key.effect, key.variant, std::move(d));
			}

			// Sixteen loaded tint masks blended over grey, each read by heap index.
			if (targets[T::kPLAYER_FACEGEN_TINT].texture) {
				StepDesc d{ .name = "facetint", .output = engine(T::kPLAYER_FACEGEN_TINT), .latched = 0xFFFF };
				add(WorldScope::MenuCopy, E::ISAlphaBlend, 0, std::move(d));
			}
			return steps;
		}

		/**
		* @brief The UI stage's composite clients' registrations for a_build's key, in the engine's order. Their declarations register them
		* when the revision starts, and the revision switches their builds in. Render thread.
		*/
		void BuildMenuSteps(MenuBuild& a_build)
		{
			auto& state = IS();
			const auto& table = a_build.table;
			const auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
			if (!targets[RE::RENDER_TARGET::kMAIN].texture)
				return;
			// The sizes the revision this build is for makes: the engine's records and the imports keep the adopted ones until then.
			const auto display = ProgramInputs()->Get(Frame::Vars::DisplaySize());
			a_build.width = display.width;
			a_build.height = display.height;
			const auto framebuffer = RevisionShapeOf(*ProgramInputs(), RE::RENDER_TARGET::kFRAMEBUFFER);
			a_build.finalWidth = framebuffer.width;
			a_build.finalHeight = framebuffer.height;
			a_build.levels = a_build.key.levels;
			auto steps = MenuStepList(a_build.levels, a_build.key.hdr);

			for (const auto part : kMenuParts)
				state.post[static_cast<std::size_t>(part)].batch.clear();
			std::array<std::vector<FrameAnchors::PassDesc>, kMenuParts.size()> partPasses;
			for (auto& step : steps) {
				// The frozen composite, the face tint and the local map's effect are entry 0 of their own clients, the book pages entries of
				// theirs. Other steps take the menu client's next entry.
				const bool book = step.key.scope == WorldScope::MenuCopy && step.key.effect == Effects::ISCopy && Variant::InOf(step.key.variant) == kLoadedSource;
				const auto p = static_cast<std::uint8_t>(step.key == FrozenKey() ? 1 : step.key == TintKey() ? 2 : book ? kBookPart : step.key.effect == Effects::ISLocalMap ? kLocalMapPart : 0);
				auto& owner = state.post[static_cast<std::size_t>(kMenuParts[p])];
				const auto entry = table->parts[p].count;
				if (entry >= kGateEntries || (p != 0 && p != kBookPart && entry != 0))
					continue;
				std::string error;
				auto spec = MakeStepSpec(step.desc, entry, error);
				if (!spec) {
					logger::info("[ORG] ImageSpace: menu step {} has no pass ({})", step.desc.name, error);
					continue;
				}
				AddStep(*table, p, step.key, spec);
				// Every UI stage hook runs before its commit, so a step the engine did not draw skips and folds its barriers.
				auto pass = StepPassDesc(table, p, entry, owner, spec);
				// The composites have no rows: every pass is on, and the engine opens the ones it draws.
				pass.row = -1;
				partPasses[p].push_back(std::move(pass));
			}
			const auto makeDesc = [](PostPart a_part, std::vector<FrameAnchors::PassDesc> a_passes) {
				auto desc = PartClientDesc(static_cast<std::size_t>(a_part), std::move(a_passes));
				// A frame's composites are several engine calls, each its own tap.
				desc.repeats = true;
				// A composite outside the stage windows is a mismatch.
				desc.segmentOnly = true;
				return desc;
			};
			// An empty client is no client. Its declaration then registers none.
			for (std::size_t part = 0; part < kMenuParts.size(); ++part)
				if (!partPasses[part].empty())
					a_build.descs[part] = makeDesc(kMenuParts[part], std::move(partPasses[part]));
			if (!a_build.descs[1] && !a_build.key.hdr)
				logger::info("[ORG] ImageSpace: the frozen composite has no pass; a menu over a frozen world draws no frozen frame");
			logger::info("[ORG] ImageSpace: the menus' and the loading screen's composites are CS passes: {} passes ({} luminance levels), {}x{} into {}x{}, built "
						 "for the revision starting now",
				table->parts[0].count, a_build.levels, a_build.width, a_build.height, a_build.finalWidth, a_build.finalHeight);
		}

		/** @brief A step's loaded textures by heap index, and what keeps them. */
		struct LoadedSources
		{
			SourcesAt sources{};
			std::shared_ptr<const void> owners;
		};

		/**
		* @brief The loaded textures of a_slots by heap index, held with the run: the sixteen tint masks, or a book page copy's t0. An
		* unset slot reads the null texture. A slot holding an engine render target reads the null texture, since the graph has no declared
		* read of it. Logged once. A texture that can never be read reads the null texture too.
		* @return False while a texture is still loading. These steps' results are kept (a baked face, a page of a book), so the step is not
		* drawn with a texture missing: whoever asked for it asks again.
		*/
		bool ResolveLoadedSources(std::uint32_t a_slots, LoadedSources& a_out)
		{
			auto owners = std::make_shared<std::vector<std::shared_ptr<const void>>>();
			SourcesAt sources{};
			std::string targets;
			for (std::uint32_t slot = 0; slot < kMaxSlots; ++slot) {
				if (!(a_slots & (1u << slot))) {
					sources[slot] = 0;
					continue;
				}
				ID3D11ShaderResourceView* view = nullptr;
				std::int32_t target = -1;
				StepSource::SlotSource(slot, target, view);
				if (target >= 0)
					targets += fmt::format("{}t{} {}", targets.empty() ? "" : ", ", slot, NameForLog(target));
				auto& textures = ::DCLF::GpuTextures::Get();
				auto resolved = textures.ResolveBinding(target < 0 ? view : nullptr, kImageSpaceTag);
				if (resolved.State().answer == Util::Answer::Never) {
					static Util::ReasonLog s_unread("[ORG] ImageSpace: a loaded-texture step reads the null texture", spdlog::level::warn);
					s_unread.Report("a texture was rejected", ::DCLF::GpuTextures::DescribeFailure(view, slot, resolved.State()));
				}
				::DCLF::GpuTextures::Binding binding;
				const auto outcome = textures.OrNull(std::move(resolved)).Take(binding);
				if (outcome.Waits())
					return false;
				if (!outcome.Ready())
					RenderGraph::Fatal("ImageSpace", "the zero Texture2D view could not be made");
				sources[slot] = binding.index;
				if (binding.owner)
					owners->push_back(std::move(binding.owner));
			}
			if (!targets.empty()) {
				static std::uint64_t count = 0;
				if (count++ == 0)
					logger::info("[ORG] ImageSpace: a loaded-texture step's slots {} hold engine targets; they read the null texture (counted, logged once)", targets);
			}
			a_out.sources = sources;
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
		Menu().group.Declare(kMenuParts, dependencies, [](const Frame::Inputs& a_in) { return MenuKeyOf(a_in); },
			[](MenuBuild& a_build) { BuildMenuSteps(a_build); });
	}

	void WantMenuPrograms(const Frame::Vars::ImageSpaceShape& a_shape)
	{
		if (!IS().on || a_shape.effects == 0)
			return;
		// For the HDR state the frames start with. Turning HDR on or off builds the other's with its revision.
		const bool hdr = Engine::UiTargets::With(Frame::Vars::Written(Frame::Vars::HdrEnabled())).hdr;
		std::size_t made = 0;
		for (const auto& step : MenuStepList(a_shape.luminanceLevels, hdr)) {
			std::string error;
			made += MakeStepSpec(step.desc, 0, error) ? 1 : 0;
		}
		logger::info("[ORG] ImageSpace: the composites' programs are wanted for {} steps ({} luminance levels), before their first revision", made,
			a_shape.luminanceLevels);
	}

	bool MenuStepNow(std::size_t a_effect)
	{
		const auto& menu = Menu();
		const auto id = kEffects[a_effect].id;
		return IS().on && (!menu.calls.empty() || id == Effects::ISAlphaBlend);
	}

	bool TakeMenuStep(std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups)
	{
		using E = Effects;
		auto& menu = Menu();
		// The first revision registers the group; a menu can draw before it, such as the first loading screen.
		if (!menu.group.Registered()) {
			return true;
		}
		const auto id = kEffects[a_effect].id;
		StepKey key{};
		bool known = false;
		if (id == E::ISAlphaBlend) {
			key = { WorldScope::MenuCopy, id, 0 };
			known = true;
		} else if (!menu.calls.empty() && menu.calls.back().effect == static_cast<std::uint32_t>(RE::ImageSpaceManager::GetCurrentIndex(id))) {
			const auto& call = menu.calls.back();
			key = { WorldScope::MenuCopy, id, Variant::InOut(call.source, call.destination) };
			known = call.source >= 0 && call.destination >= 0;
		}
		return StageMenuKey(key, known, a_effect, a_compute, a_groups);
	}

	bool StageMenuKey(const StepKey& a_key, bool a_known, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups)
	{
		auto& state = IS();
		auto& menu = Menu();
		const auto& key = a_key;
		const bool known = a_known;
		// In a capture frame the post stage already copied the final image into kMENUBG and left it in the final target. Nothing to draw.
		if (known && key == FrozenKey() && Frame::Driver::Current().kind == Frame::Kind::FrozenWorld && Frame::Driver::Current().capture)
			return true;
		// With HDR on, the scene texture still holds the frozen world, and the HDR composite draws the interface over it.
		if (known && key == FrozenKey() && Engine::UiTargets::DrawsIntoHdrUi())
			return true;
		const auto find = known ? menu.group.Find(key, Anchor::ImageSpace) : StepFind<MenuBuild>{ .found = menu.group.AheadOfNewest() ? StepFound::Behind : StepFound::NoPass };
		if (find.found == StepFound::Behind) {
			// The engine may draw for new sizes before the revision with their registration is adopted.
			return true;
		}
		if (find.found == StepFound::NoPass) {
			const auto& call = menu.calls.empty() ? MenuSteps::EffectCall{} : menu.calls.back();
			const auto where = fmt::format(" (RenderEffect {} from rt{} into rt{})", call.effect, call.source, call.destination);
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Count,
				fmt::format("{} (variant {:#x}){} outside the world chain has no CS pass; it draws nothing", kEffects[a_effect].effectName, key.variant, where));
			return true;
		}
		const bool isTint = find.at.part == 2;
		auto& client = state.post[static_cast<std::size_t>(menu.group.PartOf(find.at.part))];
		if (!find.place.InStage()) {
			Frame::Driver::NoteTapError(Frame::Driver::TapError::NotDeclared, isTint ? Frame::SegmentId::Count : Frame::SegmentId::Ui,
				fmt::format("{} (variant {:#x}) of {} came while no open stage holds the client; it draws nothing", kEffects[a_effect].effectName, key.variant, client.id));
			return true;
		}
		const auto entry = find.at.entry;
		if (find.found == StepFound::NotHeld || !find.Part().Made(entry)) {
			// The build runs off the render thread, so nothing is drawn until the schedule holds it.
			if (menu.lagged++ == 0)
				logger::info("[ORG] ImageSpace: {} waits for the build with the menu composites; it draws nothing until then (counted)", kEffects[a_effect].effectName);
			return true;
		}
		const auto before = client.batch.size();
		const auto* spec = find.Part().SpecOf(entry);
		const auto latched = spec ? LatchedSlots(spec->key.effect, spec->permutation) : 0u;
		LoadedSources loaded;
		// Before the step is staged, so a step that has to wait is not counted as taken.
		if (latched && !ResolveLoadedSources(latched, loaded))
			return true;
		StageStep(client, entry, spec, a_effect, a_compute, a_groups);
		if (latched && client.batch.size() > before) {
			client.batch.back().sources = loaded.sources;
			client.batch.back().source = std::move(loaded.owners);
		}
		return true;
	}
}
