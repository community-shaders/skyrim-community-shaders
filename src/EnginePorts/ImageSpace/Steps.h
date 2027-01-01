#pragma once

// A step is one engine ImageSpace effect draw as a CS pass. CS computes its rows and stages them for the pass (StepInput). A StepGroup holds the
// clients and builds of one kind of steps.
// The state here and Chain(), World(), Menu(), Start() and NativePost::R() are the render owner's: the game thread hands over its
// values in the snapshot's ImageSpace block. So is IS(), but for what Setup sets on the main thread. A StepGroup's
// builds are made on the render thread.

#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StepKeys.h"
#include "EnginePorts/Targets/TargetRef.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Fatal.h"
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
	enum class StepArea : std::uint8_t
	{
		Full,
		Render,  // the output too (Spec::latchViewport)
	};

	/** @brief Engine numbers. Address: 0 clamp, 3 wrap, 4 border, 5 mirror. Filter: 0 point, 1 linear without mips, 2 trilinear. */
	struct StepSampler
	{
		std::uint8_t address = 0;
		std::uint8_t filter = 0;
	};

	/**
	* @brief A CS texture the steps use instead of an engine target. A kept one is declared once (Frame/Declare.h). A transient one is made for each
	* registration.
	*/
	struct OwnedTarget
	{
		GraphResources::Texture2D* texture = nullptr;  // the twin passes declare
		Frame::DeclaredTexture2D declared;             // a kept texture's
		std::shared_ptr<GraphResources::Texture2D> transient;
		rhi::Format format = rhi::Format::Unknown;
		// The extent in the registration being built.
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

	struct StepDesc
	{
		std::string name;
		Effects::ImageSpaceEffectEnum effect = Effects::ISCopy;
		StepTexture output;
		StepTexture output1;
		StepTexture output2;
		std::array<StepTexture, kMaxSlots> inputs{};
		std::array<StepSampler, kMaxSlots> samplers{};
		std::uint32_t blend = PackBlend(0, 0, 2, 0);  // no blending, all channels written
		StepArea area = StepArea::Full;
		std::uint32_t latched = 0;
		std::uint32_t permutation = 0;  // Spec::permutation

		void Read(std::size_t a_slot, const StepTexture& a_texture, StepSampler a_sampler)
		{
			inputs[a_slot] = a_texture;
			samplers[a_slot] = a_sampler;
		}
	};

	std::int32_t EffectIndexOf(Effects::ImageSpaceEffectEnum a_effect);

	/** @brief The shape at a revision's values. Fatal when there is none. */
	Engine::Targets::Shape RevisionShapeOf(const Frame::Inputs& a_in, std::uint32_t a_index);

	/**
	* @brief The extent in the revision that the build is for. An import's current version is the adopted one, which that revision may replace. An
	* owned target has its registration's extent. Outside a build, the current version's.
	*/
	std::pair<std::uint32_t, std::uint32_t> StepOutputExtent(const StepTexture& a_output, const FrameAnchors::Texture& a_import);

	/** @brief In texels, as the constants take it. */
	using Extent = std::pair<float, float>;

	/** @brief The size of input a_slot at the mip it binds, or 1 x 1. */
	Extent InputExtentOf(const Spec& a_spec, std::uint32_t a_slot);

	Extent OutputExtentOf(const Spec& a_spec);

	/** @brief Null with a_error when the engine has not made one of its targets. */
	std::shared_ptr<const Spec> MakeStepSpec(const StepDesc& a_desc, std::uint32_t a_entry, std::string& a_error);

	inline constexpr std::uint16_t kNoCopy = 0xffff;

	/** @brief Its client (the part) and its gate entry there. */
	struct StepEntry
	{
		std::uint8_t part = 0;
		std::uint32_t entry = 0;
	};

	/** @brief One client's passes in a group build, by gate entry. */
	struct StepPart
	{
		std::uint32_t count = 0;
		std::uint32_t rowBase = 0;  // first row in its stage
		std::array<StepKey, kGateEntries> keys{};
		std::array<std::shared_ptr<const Spec>, kGateEntries> specs{};
		// ChainGroup. Zero outside the post chain.
		std::array<std::uint8_t, kGateEntries> group{};
		std::array<std::uint8_t, kGateEntries> route{};
		std::array<bool, kGateEntries> copy{};
		std::array<std::uint16_t, kGateEntries> copyBack{};
		// Set on the build thread when a graph build makes the pass.
		std::array<std::atomic<bool>, kGateEntries> made{};

		StepPart()
		{
			copyBack.fill(kNoCopy);
		}

		bool Made(std::uint32_t a_entry) const { return a_entry < count && made[a_entry].load(std::memory_order_acquire); }
		const Spec* SpecOf(std::uint32_t a_entry) const { return a_entry < kGateEntries ? specs[a_entry].get() : nullptr; }
		std::uint32_t RowOf(std::uint32_t a_entry) const { return rowBase + a_entry; }
	};

	/** @brief What a build's rows, make functions and hooks read. It holds nothing of the registrations, so they may capture it. */
	template <std::size_t Parts>
	struct StepTable
	{
		std::array<StepPart, Parts> parts;
		// Drawn steps only.
		std::map<StepKey, StepEntry> entries;
	};

	/** @brief A group's registrations for a key. The clients' state (Frame::Held). */
	template <class Key, std::size_t Parts>
	struct StepBuild
	{
		static constexpr std::size_t kParts = Parts;
		Key key{};
		std::array<std::optional<FrameAnchors::ClientDesc>, Parts> descs;
		std::shared_ptr<StepTable<Parts>> table = std::make_shared<StepTable<Parts>>();
	};

	/** @brief For a client whose passes only work where their gate entry is open. */
	void AllRows(const StepPart& a_part, std::array<std::uint64_t, 4>& a_rows);

	/** @brief In the frame's schedule. Render owner. */
	bool RowOn(Frame::SegmentId a_segment, std::uint32_t a_row);

	/** @brief A hook's draw against the build the frame runs. */
	enum class StepFound : std::uint8_t
	{
		Draw,     // the held build has its pass
		NotHeld,  // no build of its client is on now: the placement says why
		Behind,   // the engine draws for newer variables: lagged work
		NoPass,   // the build is for the newest variables: a mismatch
	};

	template <class Build>
	struct StepFind
	{
		StepFound found = StepFound::NoPass;
		std::shared_ptr<Build> build;
		StepEntry at;
		FrameAnchors::Placement place;  // where it was looked for

		const StepPart& Part() const { return build->table->parts[at.part]; }
	};

	/**
	* @brief One CS client per part, all declared on one key and built together, so a new key registers them again with a revision. Each
	* registration's state is its build (Frame::DeclareClient<Key, State>), so a hook matches the engine's draw against the build the frame runs
	* (Frame::Held), never the newest. A part without passes for the key has no client.
	*/
	template <class Build>
	class StepGroup
	{
	public:
		using Key = decltype(Build::key);
		static constexpr std::size_t kParts = Build::kParts;
		using KeyFn = std::function<std::optional<Key>(const Frame::Inputs&)>;
		using BuildFn = std::function<void(Build&)>;

		/** @brief Setup. Declares a client per part on a_dependencies and the programs. */
		void Declare(const std::array<PostPart, kParts>& a_parts, const Frame::Dependencies& a_dependencies, KeyFn a_key, BuildFn a_build)
		{
			parts = a_parts;
			keyOf = std::move(a_key);
			build = std::move(a_build);
			// A build that misses a program is made again once it is built. No revision starts until then (DeclareStartCheck).
			auto dependencies = a_dependencies;
			for (const auto& dependency : ProgramDependencies())
				dependencies.push_back(dependency);
			Frame::DeclareStartCheck(Id(0), dependencies, [this](const Frame::Inputs& a_in) {
				const auto key = keyOf(a_in);
				return !key || For(*key, a_in);
			});
			for (std::size_t part = 0; part < kParts; ++part) {
				clients[part] = Frame::DeclareClient<Key, Build>(
					std::string(Id(part)), dependencies,
					[this, part](const Frame::Inputs& a_in) -> std::optional<Key> {
						auto key = keyOf(a_in);
						if (!key)
							return std::nullopt;
						const auto made = For(*key, a_in);
						// The registration stays as it is until the next revision.
						if (!made)
							return clients[part].Registered() ? registered[part] : std::nullopt;
						if (!made->descs[part])
							return std::nullopt;
						return key;
					},
					[this, part](const Key& a_key, FrameAnchors::ClientDesc& a_out) -> std::shared_ptr<Build> {
						const auto made = Kept(a_key);
						if (!made || !made->descs[part])
							return nullptr;
						a_out = *made->descs[part];
						registered[part] = a_key;
						return made;
					});
			}
		}

		const char* Id(std::size_t a_part) const { return IS().post[static_cast<std::size_t>(parts[a_part])].id; }

		bool Registered() const
		{
			return std::ranges::any_of(clients, [](const Frame::DeclaredClientOf<Build>& a_client) { return a_client.Registered(); });
		}

		/** @brief Render owner. The build a run of a_anchor uses now. With Anchor::Count, the build of any open stage that holds the client. */
		Frame::Held<Build> Held(std::size_t a_part, Anchor a_anchor = Anchor::Count) const { return clients[a_part].Held(a_anchor); }

		/**
		* @brief Whether the newest written variables, or the adopted revision's, give another key than a_key (null: any key). A draw without a pass
		* is then lag. The adopted revision can be ahead of its build: one whose programs are not built yet keeps the earlier registration.
		*/
		bool Ahead(const Key* a_key) const
		{
			const auto differs = [&](const Frame::Inputs& a_values) {
				const auto key = keyOf(a_values);
				return key && (!a_key || !(*key == *a_key));
			};
			return differs(Frame::Inputs(nullptr)) || differs(Frame::Revision::Adopted().Values());
		}

		/** @brief For a draw that no build has a pass for. */
		bool AheadOfNewest() const { return Ahead(builds.empty() ? nullptr : &builds.back()->key); }

		/** @brief Render owner. The pass for a_key in the build the frame runs. */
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

		/** @brief Render owner. The size in the build the frame runs, for the step's constants. 1 x 1 when that build has no such step. */
		Extent InputExtent(const StepKey& a_key, std::uint32_t a_slot) const
		{
			const auto find = Find(a_key);
			const auto* spec = find.found == StepFound::Draw ? find.Part().SpecOf(find.at.entry) : nullptr;
			return spec ? InputExtentOf(*spec, a_slot) : Extent{ 1.0f, 1.0f };
		}

		Extent OutputExtent(const StepKey& a_key) const
		{
			const auto find = Find(a_key);
			const auto* spec = find.found == StepFound::Draw ? find.Part().SpecOf(find.at.entry) : nullptr;
			return spec ? OutputExtentOf(*spec) : Extent{ 1.0f, 1.0f };
		}

		PostClient& ClientOf(const StepFind<Build>& a_find) const { return IS().post[static_cast<std::size_t>(parts[a_find.at.part])]; }

		/**
		* @brief Render owner. The step's pass when it can run now. Otherwise empty, and why is noted in its client's stage (a_stage while no stage
		* holds the client). a_what names the step and a_where its place. a_described says whether the frame's description at Begin has the step
		* on: a build with its row off is then lag, else a mismatch.
		*/
		template <class What, class Described>
		std::optional<StepFind<Build>> Take(const StepKey& a_key, Frame::SegmentId a_stage, const What& a_what, std::string_view a_where, const Described& a_described) const
		{
			auto find = Find(a_key);
			const auto* id = Id(find.at.part);
			switch (find.found) {
			case StepFound::Behind:
				return std::nullopt;
			case StepFound::NoPass:
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, a_stage, fmt::format("{} {} has no CS pass; it draws nothing", a_what(), a_where));
				return std::nullopt;
			case StepFound::NotHeld:
				Frame::Driver::NoteStepLag(a_stage, id, a_what());
				return std::nullopt;
			case StepFound::Draw:
				break;
			}
			const auto stage = find.place.stage < static_cast<std::uint32_t>(Frame::SegmentId::Count) ? static_cast<Frame::SegmentId>(find.place.stage) : a_stage;
			const bool on = RowOn(stage, find.Part().RowOf(find.at.entry));
			if (on && find.Part().Made(find.at.entry))
				return find;
			if (on || a_described())
				Frame::Driver::NoteStepLag(stage, id, a_what());
			else
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NotInDescription, stage,
					fmt::format("{} is drawn, and the frame's description at Begin has it off", a_what()));
			return std::nullopt;
		}

	private:
		/** @brief A revision's adoption asks a client's key again, and finds its build here. */
		static constexpr std::size_t kKeptBuilds = 4;

		/** @brief Render thread. */
		std::shared_ptr<Build> Kept(const Key& a_key) const
		{
			for (const auto& kept : builds)
				if (kept->key == a_key)
					return kept;
			return nullptr;
		}

		/** @brief Render thread. A kept build, else a new one with a_in's programs. Null when a_in lacks one, which is then wanted (SpecProgram). */
		std::shared_ptr<Build> For(const Key& a_key, const Frame::Inputs& a_in)
		{
			if (auto kept = Kept(a_key))
				return kept;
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

		std::array<PostPart, kParts> parts{};
		std::array<Frame::DeclaredClientOf<Build>, kParts> clients;
		std::array<std::optional<Key>, kParts> registered;  // by part
		KeyFn keyOf;
		BuildFn build;
		std::vector<std::shared_ptr<Build>> builds;  // oldest first
	};

	/** @brief Returns the pass's entry. The step lists are fixed, so a full part is fatal. */
	template <std::size_t Parts>
	std::uint32_t AddStep(StepTable<Parts>& a_table, std::uint8_t a_part, const StepKey& a_key, std::shared_ptr<const Spec> a_spec, bool a_drawn = true)
	{
		auto& part = a_table.parts[a_part];
		const auto entry = part.count;
		if (entry >= kGateEntries || part.rowBase + entry >= 256)
			RenderGraph::Fatal("ImageSpace", fmt::format("the steps do not fit a part's {} gate entries and its stage's 256 rows", kGateEntries));
		++part.count;
		part.keys[entry] = a_key;
		part.specs[entry] = std::move(a_spec);
		if (a_drawn)
			a_table.entries.try_emplace(a_key, StepEntry{ a_part, entry });
		return entry;
	}

	/** @brief Made at a graph build on the render thread (MakePass). Recorded at execution, so an unused step skips and folds its barriers. */
	template <std::size_t Parts>
	FrameAnchors::PassDesc StepPassDesc(const std::shared_ptr<StepTable<Parts>>& a_table, std::uint8_t a_part, std::uint32_t a_entry, const PostClient& a_client,
		const std::shared_ptr<const Spec>& a_spec)
	{
		return { .name = fmt::format("{}.{}", a_client.id, a_spec->name),
			.anchor = Anchor::ImageSpace,
			.order = static_cast<std::int32_t>(a_entry),
			.kind = kEffects[a_spec->key.effect].compute ? FrameAnchors::PassKind::Compute : FrameAnchors::PassKind::Render,
			.make =
				[table = a_table, a_part, a_entry, spec = a_spec, latch = std::shared_ptr<const org::LatchBlock>(a_client.latch),
					gate = std::shared_ptr<const RunGate>(a_client.gate), id = a_client.id] {
					auto pass = MakePass(spec, latch, gate, id);
					table->parts[a_part].made[a_entry].store(pass != nullptr, std::memory_order_release);
					return pass;
				},
			.atExecution = true,
			.row = static_cast<std::int16_t>(a_table->parts[a_part].RowOf(a_entry)) };
	}

	struct KeyedStep
	{
		StepKey key;
		StepDesc desc;
	};

	/** @brief Adds a step and returns its pass. None, and logged with a_kind, when this setup has no pass for it. */
	template <std::size_t Parts>
	std::optional<FrameAnchors::PassDesc> AddStepPass(const std::shared_ptr<StepTable<Parts>>& a_table, std::uint8_t a_part, const KeyedStep& a_step,
		const PostClient& a_client, std::string_view a_kind)
	{
		std::string error;
		auto spec = MakeStepSpec(a_step.desc, a_table->parts[a_part].count, error);
		if (!spec) {
			logger::info("[ORG] ImageSpace: {} step {} has no pass in this setup ({})", a_kind, a_step.desc.name, error);
			return std::nullopt;
		}
		const auto entry = AddStep(*a_table, a_part, a_step.key, spec);
		return StepPassDesc(a_table, a_part, entry, a_client, spec);
	}

	/**
	* @brief Post part a_part's client: its gate, the shared constants, and a commit that opens what its batch staged. The caller adds rows,
	* resources, repeats and stage flags.
	*/
	FrameAnchors::ClientDesc PartClientDesc(std::size_t a_part, std::vector<FrameAnchors::PassDesc> a_passes);

	/** @brief Stages a step's constants. a_spec is the entry's spec in the build the frame runs, or null for a copy. Missing constants are fatal. */
	void StageStep(PostClient& a_client, std::uint32_t a_entry, const Spec* a_spec, std::size_t a_effect, const StepInput& a_input);
}
