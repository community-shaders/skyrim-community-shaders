#pragma once

#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Engine/Targets/TargetRef.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RunGate.h"

#include <Render/LatchBlock.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	// The RenderWorld scopes as CS passes, wherever the deferred+water stage runs. Included by ImageSpace.cpp.
	// ChainSteps.cpp reuses its step helpers for the post chain.
	//
	// The reflections, SAO, snow pass and water blend are passes CS declares here from its ports of the effect shaders.
	// The engine's draw is withheld. Its hook only stages the constants the engine computed (TakeWorldStep).

	/** @brief Set by the scopes' hooks. */
	enum class WorldScope : std::uint8_t
	{
		None,
		Reflections,    // 100428 / 107146
		Ssao,           // RenderSSAO's first call (100520 / 107245)
		Snow,           // RenderSnowSSS (100537 / 107267), or the kMAIN copy into kSNOW_SWAP
		SsaoComposite,  // RenderSSAO's second call
		WaterBlend,
		// The world post chain's steps (ChainSteps.cpp).
		Composite,   // 99024 / 105675
		PreSlot,     // 99023 / 105674
		HdrCopy,     // when HDR is off
		Hdr,         // downsample, luminance, adaptation, bright pass and blur
		Tonemap,
		Taa,
		Screenshot,
		LdrSlot,     // after the tonemap (usesLDR)
		Upsample,
		LensFlare,   // BSLensFlare's frame function (SE 100274), before the composites
		Iblf,        // the image-based lens flares (AE 0x1414d21b0), inside the composites
		SaoCs,       // the compute SAO (100526 / 107252), from Main::Draw before the post chain
		// The start stage's water effects (StartSteps.cpp).
		WaterDisplacement,  // 31385 / 32176
		FlowCopy,           // 35561 / 36560
		UnderwaterMask,     // ISUnderwaterMask over each water shape near the camera (AE 32225, from Main::RenderWaterEffects)
		// The menu and loading screen composites (MenuSteps.cpp).
		MenuHdr,   // inside UI3DSceneManager::Render
		MenuCopy,  // ImageSpaceManager::RenderEffect with ISCopy
	};

	enum class StepArea : std::uint8_t
	{
		Full,
		Render,  // the output scaled by the engine's dynamic-resolution ratios at each draw, through the latch
		// As Render, but the whole output while dynamic resolution is locked, as Renderer::UpdateViewPort(0, 0, false) gives it. The
		// end-of-frame effects whose shaders scale their UVs by the ratios draw there (RenderEndOfFrameEffects sets that viewport and
		// the effect keeps it, +0x88), so the image stays in the top-left part until the upsample: the tonemap or its copy, refraction,
		// the world map, the depth of field's downsample and composites, the radial blur and get hit's double vision.
		Dynamic,
	};

	/** @brief Engine mode numbers. Address 0 clamp, 3 wrap, 4 border, 5 mirror. Filter 0 point, 1 linear without mips, 2 trilinear. */
	struct StepSampler
	{
		std::uint8_t address = 0;
		std::uint8_t filter = 0;
	};

	/**
	* @brief A CS texture the steps use instead of an engine target. A kept one is declared once (Frame/Declare.h), so a new size is
	* a new version of its slot. A transient one is made for each registration.
	*/
	struct OwnedTarget
	{
		GraphResources::Texture2D* texture = nullptr;  // the twin passes declare
		Frame::DeclaredTexture2D declared;              // a kept texture's
		std::shared_ptr<GraphResources::Texture2D> transient;
		rhi::Format format = rhi::Format::Unknown;
		// The extent of the registration being built, which the revision that switches the registration in binds.
		std::uint32_t width = 0, height = 0;
		explicit operator bool() const { return texture && *texture; }
	};

	struct StepTexture
	{
		std::int32_t engine = -1;
		const OwnedTarget* owned = nullptr;
		std::uint32_t mip = AnchorPasses::kAllMips;

		static StepTexture Engine(std::int32_t a_name) { return { a_name, nullptr, MipOfName(a_name) }; }
		static StepTexture Owned(const OwnedTarget& a_target) { return { -1, &a_target, AnchorPasses::kAllMips }; }
		explicit operator bool() const { return engine >= 0 || owned; }
	};

	/** @brief One engine effect step as a CS pass. Its constants are the engine's blocks for this step, staged by the step's hook. */
	struct StepDesc
	{
		std::string name;
		Effects::ImageSpaceEffectEnum effect = Effects::ISCopy;
		StepTexture output;
		StepTexture output1;
		StepTexture output2;  // a dispatch's third UAV
		std::array<StepTexture, kMaxSlots> inputs{};
		std::array<StepSampler, kMaxSlots> samplers{};
		std::uint32_t blend = PackBlend(0, 0, 2, 0);  // no blending, all channels written
		StepArea area = StepArea::Full;
		std::uint32_t latched = 0;
		std::uint32_t permutation = 0;  // Spec::permutation
		// An engine depth-stencil target (kDepthInput | index) the draw tests against, with the engine's depth and stencil modes.
		StepTexture depth;
		std::uint32_t depthMode = 0, stencilMode = 0, stencilRef = 0;
	};

	std::int32_t EffectIndexOf(Effects::ImageSpaceEffectEnum a_effect);

	/** @brief a_effect's row in kEffects. Fatal for an effect the table does not cover. */
	const EffectInfo& CoveredEffect(Effects::ImageSpaceEffectEnum a_effect);

	/** @brief An engine colour target's shape in a_in, a revision's values. Fatal when it has none. */
	Engine::Targets::Shape RevisionShapeOf(const Frame::Inputs& a_in, std::uint32_t a_index);

	/**
	* @brief A step output's extent in the revision its build is for. An import's current version is the adopted one, which that
	* revision may replace (a new display size), so engine targets take their shape and HDR Display's scene texture the display size
	* from the revision's values. An owned target has its registration's extent. Outside a build, the current version's.
	*/
	std::pair<std::uint32_t, std::uint32_t> StepOutputExtent(const StepTexture& a_output, const FrameAnchors::Texture& a_import);

	/** @brief Null with a_error when the effect is not covered or a texture is missing. */
	std::shared_ptr<const Spec> MakeStepSpec(const StepDesc& a_desc, std::uint32_t a_entry, std::string& a_error);

	struct StepKey
	{
		WorldScope scope = WorldScope::None;
		Effects::ImageSpaceEffectEnum effect = Effects::ISCopy;
		std::uint16_t variant = 0;

		friend auto operator<=>(const StepKey&, const StepKey&) = default;
	};

	/** @brief No copy entry. */
	inline constexpr std::uint16_t kNoCopy = 0xffff;

	/** @brief Where a step's pass is in a group build: its client (the part) and its gate entry there. */
	struct StepEntry
	{
		std::uint8_t part = 0;
		std::uint32_t entry = 0;
	};

	/** @brief One client's passes in a group build, by gate entry. */
	struct StepPart
	{
		std::uint32_t count = 0;
		std::uint32_t rowBase = 0;  // the client's first row in its stage
		std::array<StepKey, kGateEntries> keys{};
		std::array<std::shared_ptr<const Spec>, kGateEntries> specs{};
		// The post chain's (ChainSteps.cpp). Zero elsewhere.
		std::array<std::uint8_t, kGateEntries> group{};
		std::array<std::uint8_t, kGateEntries> route{};
		std::array<bool, kGateEntries> copy{};
		std::array<std::uint16_t, kGateEntries> copyBack{};
		// A writer's copy of the image into the scratch target, opened in a frame whose draw covers only the dynamic-resolution part,
		// so the copy back leaves the rest of the image as it was.
		std::array<std::uint16_t, kGateEntries> preCopy{};
		// Set on the build thread when a graph build makes the pass. A pass MakePass left out stays false.
		std::array<std::atomic<bool>, kGateEntries> made{};

		StepPart()
		{
			copyBack.fill(kNoCopy);
			preCopy.fill(kNoCopy);
		}

		bool Made(std::uint32_t a_entry) const { return a_entry < count && made[a_entry].load(std::memory_order_acquire); }
		const Spec* SpecOf(std::uint32_t a_entry) const { return a_entry < kGateEntries ? specs[a_entry].get() : nullptr; }
		std::uint32_t RowOf(std::uint32_t a_entry) const { return rowBase + a_entry; }
	};

	/**
	* @brief A group build's step table: what its rows, its passes' make functions and the hooks read. It holds nothing of its
	* registrations, so those may capture it.
	*/
	template <std::size_t Parts>
	struct StepTable
	{
		std::array<StepPart, Parts> parts;
		// Drawn steps only. Copies are reached through the steps that write their source.
		std::map<StepKey, StepEntry> entries;
	};

	/** @brief One build of a step group for a key: its clients' registrations and its step table. The clients' state (Frame::Held). */
	template <class Key, std::size_t Parts>
	struct StepBuild
	{
		static constexpr std::size_t kParts = Parts;
		Key key{};
		std::array<std::optional<FrameAnchors::ClientDesc>, Parts> descs;
		std::shared_ptr<StepTable<Parts>> table = std::make_shared<StepTable<Parts>>();
	};

	/** @brief Whether the frame's schedule of a_segment has a_row on. Render owner. */
	bool RowOn(Frame::SegmentId a_segment, std::uint32_t a_row);

	/** @brief The open stage that holds client a_id now, or a_fallback when none does. Render owner. */
	Frame::SegmentId StageOf(std::string_view a_id, Frame::SegmentId a_fallback);

	/** @brief How a hook's draw stands against the build the frame runs (StepGroup::Find). */
	enum class StepFound : std::uint8_t
	{
		Draw,     // the held build has its pass
		NotHeld,  // the frame holds no build of its client on now: the placement says why
		Behind,   // the engine draws for newer variables than the held build's: lagged work
		NoPass,   // the held build is for the newest variables and has no pass for it: a mismatch
	};

	template <class Build>
	struct StepFind
	{
		StepFound found = StepFound::NoPass;
		std::shared_ptr<Build> build;  // the held build, when found
		StepEntry at;
		FrameAnchors::Placement place;  // where the held build was looked for

		const StepPart& Part() const { return build->table->parts[at.part]; }
	};

	/**
	* @brief A step group (WorldSteps, ChainSteps, StartSteps, MenuSteps): one CS client per part, all declared on one key and
	* built together for it. Each registration's state is its build (Frame::DeclareClient<Key, State>), so a hook matches the
	* engine's draw against the build the frame runs (Frame::Held), never the newest.
	*/
	template <class Build>
	class StepGroup
	{
	public:
		using Key = decltype(Build::key);
		static constexpr std::size_t kParts = Build::kParts;
		using KeyFn = std::function<std::optional<Key>(const Frame::Inputs&)>;
		using BuildFn = std::function<void(Build&)>;

		/**
		* @brief Setup. Declares a client per part on a_dependencies and the programs. A part's key is the group's while its build has
		* passes for it, else it has no client.
		*/
		void Declare(const std::array<PostPart, kParts>& a_parts, const Frame::Dependencies& a_dependencies, KeyFn a_key, BuildFn a_build)
		{
			parts = a_parts;
			keyOf = std::move(a_key);
			build = std::move(a_build);
			// A build that missed a program is made again by the revision that has it.
			auto dependencies = a_dependencies;
			for (const auto& dependency : ProgramDependencies())
				dependencies.push_back(dependency);
			for (std::size_t part = 0; part < kParts; ++part) {
				clients[part] = Frame::DeclareClient<Key, Build>(
					std::string(Id(part)), dependencies,
					[this, part](const Frame::Inputs& a_in) -> std::optional<Key> {
						auto key = keyOf(a_in);
						if (!key)
							return std::nullopt;
						const auto made = For(*key, a_in);
						// A program the revision has not built: the registration stays as it is until the next revision.
						if (!made)
							return clients[part].Registered() ? registered[part] : std::nullopt;
						if (!made->descs[part])
							return std::nullopt;
						return key;
					},
					[this, part](const Key& a_key, FrameAnchors::ClientDesc& a_out) -> std::shared_ptr<Build> {
						// The key function just made or found it.
						const auto made = Kept(a_key);
						if (!made || !made->descs[part])
							return nullptr;
						a_out = *made->descs[part];
						registered[part] = a_key;
						return made;
					});
			}
		}

		/** @brief The part's client id. */
		const char* Id(std::size_t a_part) const { return IS().post[static_cast<std::size_t>(parts[a_part])].id; }

		PostPart PartOf(std::size_t a_part) const { return parts[a_part]; }

		/** @brief Whether a client of the group is registered. */
		bool Registered() const
		{
			return std::ranges::any_of(clients, [](const Frame::DeclaredClientOf<Build>& a_client) { return a_client.Registered(); });
		}

		/**
		* @brief The build a run of a_anchor uses now for the part's client. Render owner. With Anchor::Count, the build of any open stage
		* that holds the client: a hook's draws run at the next tap of whichever stage that is.
		*/
		Frame::Held<Build> Held(std::size_t a_part, Anchor a_anchor = Anchor::Count) const { return clients[a_part].Held(a_anchor); }

		/** @brief The newest build, or null. For what is not drawn by a held build, such as the hooks' scopes. Render thread. */
		std::shared_ptr<const Build> Newest() const { return builds.empty() ? nullptr : builds.back(); }

		/**
		* @brief Whether the newest written variables give another key than a_key (null: any key). The engine then draws for values
		* the build the frame runs was not made for, and a draw it has no pass for is lag.
		*/
		bool Ahead(const Key* a_key) const
		{
			const auto key = keyOf(Frame::Inputs(nullptr));
			return key && (!a_key || !(*key == *a_key));
		}

		/** @brief Ahead of the newest build: a draw no build has a pass for is lag while the newest variables give a newer key. */
		bool AheadOfNewest() const { return Ahead(builds.empty() ? nullptr : &builds.back()->key); }

		/**
		* @brief Render owner. The pass for a_key in the build the frame runs for its client. The part comes from the builds that have
		* the key. A held build without the key is lag while the newest variables give a newer key, else a mismatch.
		*/
		StepFind<Build> Find(const StepKey& a_key, Anchor a_anchor = Anchor::Count) const
		{
			StepFind<Build> out;
			std::optional<std::uint8_t> part;
			for (auto it = builds.rbegin(); it != builds.rend() && !part; ++it)
				if (const auto found = (*it)->table->entries.find(a_key); found != (*it)->table->entries.end())
					part = found->second.part;
			if (!part) {
				out.found = AheadOfNewest() ? StepFound::Behind : StepFound::NoPass;
				return out;
			}
			out.at.part = *part;
			const auto held = Held(*part, a_anchor);
			out.place = held.Placement();
			if (!held) {
				out.found = StepFound::NotHeld;
				return out;
			}
			out.build = held.Shared();
			const auto& entries = out.build->table->entries;
			const auto found = entries.find(a_key);
			if (found == entries.end() || found->second.part != *part) {
				out.found = Ahead(&out.build->key) ? StepFound::Behind : StepFound::NoPass;
				return out;
			}
			out.at = found->second;
			out.found = StepFound::Draw;
			return out;
		}

		/**
		* @brief Whether a_find has a pass to draw. Otherwise notes why not in a_segment: lag while the engine draws for newer variables
		* or the frame holds no build of the client, a tap error when the held build has no pass. a_what names the draw, a_where its place.
		*/
		template <class What>
		bool Draws(const StepFind<Build>& a_find, Frame::SegmentId a_segment, const What& a_what, std::string_view a_where) const
		{
			switch (a_find.found) {
			case StepFound::Behind:
				return false;
			case StepFound::NoPass:
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, a_segment, fmt::format("{} {} has no CS pass; it draws nothing", a_what(), a_where));
				return false;
			case StepFound::NotHeld:
				Frame::Driver::NoteStepLag(a_segment, Id(a_find.at.part), a_what());
				return false;
			case StepFound::Draw:
				break;
			}
			return true;
		}

	private:
		/** @brief Builds kept for their keys. A revision's adoption asks a client's key again, which then finds its build here. */
		static constexpr std::size_t kKeptBuilds = 4;

		/** @brief Render thread. The kept build for a_key, or null. */
		std::shared_ptr<Build> Kept(const Key& a_key) const
		{
			for (const auto& kept : builds)
				if (kept->key == a_key)
					return kept;
			return nullptr;
		}

		/**
		* @brief Render thread. The build for a_key: a kept one, else one made now with a_in's programs. Null when a_in has no build of
		* one of them: it is wanted (SpecProgram), so the next revision has it and makes the build again.
		*/
		std::shared_ptr<Build> For(const Key& a_key, const Frame::Inputs& a_in)
		{
			if (auto kept = Kept(a_key)) {
				ImportEngineOwned(*kept);
				return kept;
			}
			auto made = std::make_shared<Build>();
			made->key = a_key;
			SpecProgramsMissing() = false;
			ProgramInputs() = &a_in;
			build(*made);
			ProgramInputs() = nullptr;
			if (std::exchange(SpecProgramsMissing(), false))
				return nullptr;
			builds.push_back(made);
			if (builds.size() > kKeptBuilds)
				builds.erase(builds.begin());
			return made;
		}

		/**
		* @brief Imports again the engine targets a kept build's steps name. The engine's own (mip-generating) targets are imports, and an
		* import takes the engine's new texture only when it is imported inside the adoption point. A new build imports them as it makes
		* its specs; a kept one made none, so after a new display size its passes would keep the old texture.
		*/
		static void ImportEngineOwned(const Build& a_build)
		{
			const auto import = [](std::int32_t a_name) {
				if (a_name >= 0 && !(a_name & kKindBits))
					(void)ImportOf(ImportOfName(a_name));
			};
			for (const auto& part : a_build.table->parts)
				for (std::uint32_t entry = 0; entry < part.count; ++entry)
					if (const auto* spec = part.SpecOf(entry)) {
						import(spec->key.output);
						import(spec->key.output1);
						import(spec->key.output2);
						for (const auto input : spec->key.inputs)
							import(input);
					}
		}

		std::array<PostPart, kParts> parts{};
		std::array<Frame::DeclaredClientOf<Build>, kParts> clients;
		std::array<std::optional<Key>, kParts> registered;  // each part's registered key, set by its make
		KeyFn keyOf;
		BuildFn build;
		std::vector<std::shared_ptr<Build>> builds;  // oldest first
	};

	/** @brief Adds a step's pass to a_table's part at its next entry. The entry, or kGateEntries when the part is full. */
	template <std::size_t Parts>
	std::uint32_t AddStep(StepTable<Parts>& a_table, std::uint8_t a_part, const StepKey& a_key, std::shared_ptr<const Spec> a_spec, bool a_drawn = true)
	{
		auto& part = a_table.parts[a_part];
		const auto entry = part.count;
		if (entry >= kGateEntries || part.rowBase + entry >= 256)
			return kGateEntries;
		++part.count;
		part.keys[entry] = a_key;
		part.specs[entry] = std::move(a_spec);
		if (a_drawn)
			a_table.entries.try_emplace(a_key, StepEntry{ a_part, entry });
		return entry;
	}

	/**
	* @brief A step's pass made at a graph build on the render thread: MakePass, and its made flag in the table. Recorded at
	* execution, so a step the engine did not draw skips and folds its barriers.
	*/
	template <std::size_t Parts>
	FrameAnchors::PassDesc StepPassDesc(const std::shared_ptr<StepTable<Parts>>& a_table, std::uint8_t a_part, std::uint32_t a_entry, const PostClient& a_client,
		const std::shared_ptr<const Spec>& a_spec)
	{
		return { .name = fmt::format("{}.{}", a_client.id, a_spec->name),
			.anchor = Anchor::ImageSpace,
			.order = static_cast<std::int32_t>(a_entry),
			.kind = a_spec->key.compute ? FrameAnchors::PassKind::Compute : FrameAnchors::PassKind::Render,
			.make =
				[table = a_table, a_part, a_entry, spec = a_spec, latch = std::shared_ptr<const org::LatchBlock>(a_client.latch),
					gate = std::shared_ptr<const RunGate>(a_client.gate), id = a_client.id] {
					auto pass = MakePass(spec, latch, gate, id);
					table->parts[a_part].made[a_entry].store(pass != nullptr, std::memory_order_release);
					return pass;
				},
			.atExecution = true,
			.gpuGated = false,
			.row = static_cast<std::int16_t>(a_table->parts[a_part].RowOf(a_entry)) };
	}

	/**
	* @brief Post part a_part's client with a_passes: its gate, the shared constants, and a commit that opens what its batch staged.
	* The caller adds its rows, resources, repeats and stage flags.
	*/
	FrameAnchors::ClientDesc PartClientDesc(std::size_t a_part, std::vector<FrameAnchors::PassDesc> a_passes);

	/**
	* @brief Captures the constants the engine bound for the step and stages them for its pass. Withholds the engine's draw.
	* a_spec is the entry's spec in the build the frame runs, or null for a copy.
	*/
	bool StageStep(PostClient& a_client, std::uint32_t a_entry, const Spec* a_spec, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);

	/**
	* @brief Logs once a session per effect where the engine's state at a draw differs from its step's: the engine targets the step
	* writes (a_targets, -1 to skip one), the blend, the depth-stencil state and the samplers of the slots it reads. The steps' states
	* are read from the engine's code, so a difference means that reading is wrong. Render owner.
	*/
	void CheckStepState(std::size_t a_effect, const Spec& a_spec, const std::array<std::int32_t, kMaxTargets>& a_targets);
}
