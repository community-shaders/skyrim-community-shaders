#include "PostProcessingPasses.h"
#include "Utils/Logging.h"

#include "PostEffect.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Targets/DisplayFill.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/LinearLighting.h"
#include "Features/PostProcessing/ColorGrading.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"
#include "Utils/ColorSpace.h"
#include "Utils/D3D.h"
#include "Utils/Format.h"
#include "Utils/Game.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/LatchBlock.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/ExternalTextureResource.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <variant>

namespace PostChain
{
	namespace
	{
		constexpr const char* kClientId = "cs.pp";
		// After any earlier Tonemap client. The chain's images order its passes among themselves.
		constexpr std::int32_t kOrderBase = 1000;
		constexpr DXGI_FORMAT kInputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
	}

	struct PlannedProgram
	{
		std::string key;
		std::variant<RasterProgram::Desc, ComputeProgram::Desc> desc;
	};

	/** @brief The programs one chain plan lists, by key. Built on the programs lane, read by the build. */
	struct ChainPrograms
	{
		std::unordered_map<std::string, std::shared_ptr<const RasterProgram>> raster;
		std::unordered_map<std::string, std::shared_ptr<const ComputeProgram>> compute;
	};

	/** @brief Immutable once registered. */
	struct BuildState
	{
		const ChainPrograms* programs = nullptr;  // null in a listing, which has no latch, gate or passes either
		std::vector<PlannedProgram> listed;       // in a listing: each program once
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
		std::unique_ptr<RenderGraph::AnchorPasses::Builder> passes;  // until Take
		std::vector<FrameAnchors::PassDesc> descs;
		std::uint32_t latchUsed = 0;
		std::uint32_t conditions = 1;  // the first is the default one
		std::uint32_t gateUsed = 0;

		/** @brief The gate entry of a condition's draws, or of its dispatches of one size. */
		struct Entry
		{
			std::uint32_t condition;
			std::optional<std::array<std::uint32_t, 3>> groups;  // none for the draws
			std::uint32_t index;
		};
		std::vector<Entry> entries;
		std::vector<std::unique_ptr<GraphResources::Texture2D>> images;
		std::vector<std::shared_ptr<org::Resource>> registered;
		std::vector<const GraphResources::Resource*> twins;  // declared, so alive for the session
		std::map<std::string, Image, std::less<>> published;
		std::map<std::string, std::pair<std::uint32_t, std::uint32_t>, std::less<>> publishedLatches;  // offset, size
		Image main;                                                                                    // kMAIN
		Image posted;                                                                                  // Builder::Posted
		Image current;
		std::string failure;  // empty while the build is good

		const std::string& Failure() const { return failure.empty() && passes ? passes->Failure() : failure; }
		bool Failed() const { return !Failure().empty(); }
	};

	namespace
	{
		std::vector<RenderGraph::AnchorPasses::Bind> Bases(const std::vector<Bind>& a_bindings) { return { a_bindings.begin(), a_bindings.end() }; }

		std::string KeyOf(std::string_view a_source, const std::wstring& a_entry, std::uint32_t a_words, const std::vector<std::pair<std::wstring, std::wstring>>& a_defines)
		{
			std::string key = std::format("{}|{}|{}", a_source, Util::WStringToString(a_entry), a_words);
			for (const auto& [name, value] : a_defines)
				key += std::format("|{}={}", Util::WStringToString(name), Util::WStringToString(value));
			return key;
		}

		/** @brief a_key names the program by its desc, so equal keys are one program. */
		template <class Desc, class Map>
		typename Map::mapped_type TakeProgram(BuildState& a_state, Map ChainPrograms::* a_programs, std::string a_key, Desc a_desc)
		{
			if (!a_state.programs) {
				if (std::ranges::find(a_state.listed, a_key, &PlannedProgram::key) == a_state.listed.end())
					a_state.listed.push_back({ std::move(a_key), std::move(a_desc) });
				return nullptr;
			}
			const auto& built = a_state.programs->*a_programs;
			const auto found = built.find(a_key);
			return found != built.end() ? found->second : nullptr;  // null fails the pass
		}
	}

	Builder::Builder(BuildState& a_state, const Shape& a_shape, bool a_linear, Fusion a_fusion, std::string_view a_effect) :
		state(a_state), shape(a_shape), linear(a_linear), fusion(a_fusion), effect(a_effect) {}

	const Image& Builder::Current() const { return state.current; }

	const Image& Builder::Main() const { return state.main; }

	const Image& Builder::Posted() const { return state.posted; }

	void Builder::SetCurrent(const Image& a_image) { state.current = a_image; }

	Image Builder::CreateImage(std::string_view a_name, DXGI_FORMAT a_format, UINT a_bindFlags)
	{
		return CreateImage(a_name, a_format, a_bindFlags, shape.width, shape.height);
	}

	Image Builder::CreateMipChain(std::string_view a_name, DXGI_FORMAT a_format, UINT a_bindFlags, UINT a_mips)
	{
		return CreateImage(a_name, a_format, a_bindFlags, shape.width, shape.height, a_mips);
	}

	Image Builder::CreateImage(std::string_view a_name, DXGI_FORMAT a_format, UINT a_bindFlags, UINT a_width, UINT a_height, UINT a_mips,
		UINT a_slices)
	{
		CD3D11_TEXTURE2D_DESC desc(a_format, a_width, a_height, a_slices, a_mips, D3D11_BIND_SHADER_RESOURCE | a_bindFlags);
		// Transient and not exported, so it aliases with the chain's other images.
		auto texture = std::make_unique<GraphResources::Texture2D>(desc, std::string(a_name), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
		Image image{ texture->Graph(), a_format };
		state.images.push_back(std::move(texture));
		return image;
	}

	void Builder::Register(const GraphResources::Resource& a_resource)
	{
		// A declared twin registers its slot, so its versions need no build. Declarations live for the session.
		// Any other twin is held by its graph resource, since its effect may replace it while an older build still runs.
		if (!a_resource.Versioned()) {
			state.registered.push_back(a_resource.Graph());
			return;
		}
		if (std::ranges::find(state.twins, &a_resource) == state.twins.end())
			state.twins.push_back(&a_resource);
	}

	void Builder::Register(std::shared_ptr<org::Resource> a_resource) { state.registered.push_back(std::move(a_resource)); }

	void Builder::Publish(std::string_view a_name, const Image& a_image) { state.published.insert_or_assign(std::string(a_name), a_image); }

	Image Builder::Find(std::string_view a_name) const
	{
		const auto found = state.published.find(a_name);
		return found != state.published.end() ? found->second : Image{};
	}

	bool Builder::Published(std::string_view a_name) const
	{
		return state.published.find(a_name) != state.published.end() || state.publishedLatches.find(a_name) != state.publishedLatches.end();
	}

	void Builder::PublishLatchBytes(std::string_view a_name, std::uint32_t a_offset, std::uint32_t a_size)
	{
		state.publishedLatches.insert_or_assign(std::string(a_name), std::pair{ a_offset, a_size });
	}

	std::optional<std::uint32_t> Builder::FindLatchBytes(std::string_view a_name, std::uint32_t a_size)
	{
		const auto found = state.publishedLatches.find(a_name);
		if (found == state.publishedLatches.end())
			return std::nullopt;
		if (found->second.second != a_size) {
			Fail(std::format("the latch region {} holds {} bytes, not {}", a_name, found->second.second, a_size));
			return std::nullopt;
		}
		return found->second.first;
	}

	std::uint32_t Builder::Reserve(std::uint32_t a_bytes, std::uint32_t a_alignment)
	{
		const std::uint32_t offset = (state.latchUsed + a_alignment - 1u) & ~(a_alignment - 1u);
		if (offset + a_bytes > kLatchBytes) {
			Fail(std::format("the chain's latch is full ({} bytes)", kLatchBytes));
			return 0;
		}
		state.latchUsed = offset + a_bytes;
		return offset;
	}

	Condition Builder::When() { return { state.conditions++ }; }

	GateEntry Builder::Gate()
	{
		if (state.gateUsed >= kGateEntries) {
			Fail(std::format("the chain's run gate is full ({} entries)", kGateEntries));
			return {};
		}
		return { state.gateUsed++ };
	}

	std::uint32_t Builder::EntryFor(Condition a_when, const std::optional<std::array<std::uint32_t, 3>>& a_groups)
	{
		for (const auto& entry : state.entries) {
			if (entry.condition == a_when.index && entry.groups == a_groups)
				return entry.index;
		}
		return state.entries.emplace_back(a_when.index, a_groups, Gate().index).index;
	}

	std::shared_ptr<const org::LatchBlock> Builder::LatchBlock() const { return state.latch; }

	std::pair<std::shared_ptr<const RenderGraph::RunGate>, std::uint32_t> Builder::RunGate(Condition a_when)
	{
		return { state.gate, EntryFor(a_when, std::array{ 1u, 1u, 1u }) };
	}

	std::shared_ptr<const ComputeProgram> Builder::Program(ComputeProgram::Desc a_desc)
	{
		auto key = KeyOf(a_desc.source, a_desc.entry, a_desc.constantWords, a_desc.defines);
		return TakeProgram(state, &ChainPrograms::compute, std::move(key), std::move(a_desc));
	}

	void Builder::Draw(FullscreenDraw a_draw)
	{
		auto bindings = Bases(a_draw.bindings);
		const auto& blend = a_draw.blend;
		RasterProgram::Desc desc{};
		desc.pixelSource = a_draw.shader.source;
		desc.pixelEntry = a_draw.shader.entry;
		if (!a_draw.vertexEntry.empty()) {
			desc.vertexSource = a_draw.shader.source;
			desc.vertexEntry = a_draw.vertexEntry;
		}
		desc.constantWords = RenderGraph::AnchorPasses::WordCount(bindings);
		desc.defines = RenderGraph::AnchorPasses::Defines(a_draw.shader.defines);
		desc.targets.push_back({ .format = rhi::helpers::ToRHI(a_draw.target.format), .blend = blend });
		auto key = std::format("{}|vs:{}|f{}|b{},{},{},{},{},{},{},{}", KeyOf(desc.pixelSource, desc.pixelEntry, desc.constantWords, desc.defines),
			Util::WStringToString(a_draw.vertexEntry), static_cast<int>(a_draw.target.format), blend.enable, static_cast<int>(blend.srcColor),
			static_cast<int>(blend.dstColor), static_cast<int>(blend.colorOp), static_cast<int>(blend.srcAlpha), static_cast<int>(blend.dstAlpha),
			static_cast<int>(blend.alphaOp), static_cast<int>(blend.writeMask));
		auto program = TakeProgram(state, &ChainPrograms::raster, std::move(key), std::move(desc));
		if (!state.passes)
			return;
		state.passes->Add(RenderGraph::AnchorPasses::Draw{ .name = Step(a_draw.name),
			.program = std::move(program),
			.bindings = std::move(bindings),
			.target = a_draw.target.graph,
			.mip = a_draw.target.mip,
			.slice = a_draw.slice,
			.load = a_draw.load,
			.gate = EntryFor(a_draw.when, std::nullopt),
			.arguments = std::move(a_draw.arguments),
			.argumentsOffset = a_draw.argumentsOffset });
	}

	void Builder::Dispatch(ComputeDispatch a_dispatch)
	{
		auto bindings = Bases(a_dispatch.bindings);
		auto program = Program({ .source = a_dispatch.shader.source,
			.entry = a_dispatch.shader.entry,
			.constantWords = RenderGraph::AnchorPasses::WordCount(bindings),
			.defines = RenderGraph::AnchorPasses::Defines(a_dispatch.shader.defines) });
		if (!state.passes)
			return;
		state.passes->Add(RenderGraph::AnchorPasses::Dispatch{ .name = Step(a_dispatch.name),
			.program = std::move(program),
			.bindings = std::move(bindings),
			.groups = a_dispatch.groups,
			.gate = a_dispatch.gate ? a_dispatch.gate->index : EntryFor(a_dispatch.when, a_dispatch.groups),
			.arguments = std::move(a_dispatch.arguments),
			.argumentsOffset = a_dispatch.argumentsOffset });
	}

	void Builder::Add(std::string_view a_name, FrameAnchors::PassKind a_kind, std::function<std::shared_ptr<org::RenderPass>()> a_make)
	{
		if (state.passes)
			state.passes->Add(Step(a_name), a_kind, std::move(a_make));
	}

	void Builder::Fail(std::string_view a_reason)
	{
		if (state.failure.empty())
			state.failure = std::format("{}: {}", effect, a_reason);
	}

	bool Builder::Failed() const { return state.Failed(); }

	std::string Builder::Step(std::string_view a_step) const { return std::format("{}.{}", effect, a_step); }

	void CommitContext::WriteBytes(std::uint32_t a_offset, const void* a_data, std::size_t a_size) const
	{
		state.latch->Write(run, a_offset, std::span<const std::byte>(static_cast<const std::byte*>(a_data), a_size));
	}

	void CommitContext::Open(Condition a_when) const
	{
		for (const auto& [condition, groups, index] : state.entries) {
			if (condition != a_when.index)
				continue;
			if (groups)
				state.gate->OpenDispatch(index, (*groups)[0], (*groups)[1], (*groups)[2]);
			else
				state.gate->OpenDraw(index);
		}
	}

	void CommitContext::Open(GateEntry a_entry, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z) const { state.gate->OpenDispatch(a_entry.index, a_x, a_y, a_z); }

	Image ImageOf(const GraphResources::Resource& a_twin, DXGI_FORMAT a_format) { return Image{ RenderGraph::AnchorPasses::TextureOf(a_twin), a_format }; }

	std::shared_ptr<org::RunReadback> MakeReadback(std::string_view a_name, std::vector<std::uint32_t> a_parts)
	{
		return org::RunReadback::Create(a_name, std::move(a_parts), RenderGraph::FatalHandler(PostProcessingPasses::kName));
	}

	void Builder::AddReadback(std::string_view a_name, const org::RunReadback& a_readback, std::uint32_t a_part, std::shared_ptr<org::Resource> a_source)
	{
		std::string why;
		if (auto make = a_readback.BufferPass(a_part, std::move(a_source), why))
			Add(a_name, FrameAnchors::PassKind::Copy, std::move(make));
		else
			Fail(std::format("{}: {}", a_name, why));
	}

	void Builder::AddReadback(std::string_view a_name, const org::RunReadback& a_readback, std::uint32_t a_part, std::shared_ptr<org::Resource> a_source,
		std::uint32_t a_width, std::uint32_t a_height)
	{
		std::string why;
		if (auto make = a_readback.TexturePass(a_part, std::move(a_source), a_width, a_height, why))
			Add(a_name, FrameAnchors::PassKind::Copy, std::move(make));
		else
			Fail(std::format("{}: {}", a_name, why));
	}

	FrameAnchors::Texture SceneMain()
	{
		const auto main = RenderGraph::Engine::Targets::Colour(static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN));
		if (auto display = RenderGraph::Engine::Targets::DisplayTwinOf(main))
			return display;
		return FrameAnchors::EngineTexture(main);
	}
}

namespace
{
	using PostChain::Bind;
	using Index = PostProcessing::FeaturePipelineIndex;

	constexpr std::size_t kSlots = static_cast<std::size_t>(Index::COUNT);

	/** @brief An effect's part in the pass names, "cs.pp.<step>.<pass>", and its factory. */
	struct ChainSlot
	{
		const char* step;
		std::unique_ptr<PostChain::Effect> (*make)();
	};

	// In the order of FeaturePipelineIndex.
	constexpr ChainSlot kChainSlots[]{
		{ "dof", PostChain::MakeDoF },
		{ "vignette", PostChain::MakeVignette },
		{ "local-exposure", PostChain::MakeLocalExposure },
		{ "auto-exposure", PostChain::MakeHistogramAutoExposure },
		{ "motion-blur", PostChain::MakeMotionBlur },
		{ "physical-glare", PostChain::MakePhysicalGlare },
		{ "cod-bloom", PostChain::MakeCODBloom },
		{ "lens-flare", PostChain::MakeLensFlare },
		{ "physical-lens", PostChain::MakePhysicalLens },
		{ "composite", PostChain::MakeComposite },
		{ "color-grading", PostChain::MakeColorGrading },
		{ "camera", PostChain::MakeCamera },
		{ "border", PostChain::MakeBorder },
	};
	static_assert(std::size(kChainSlots) == kSlots);

	const char* StepName(Index a_index) { return kChainSlots[static_cast<std::size_t>(a_index)].step; }
}

namespace
{
	/** @brief What BeforeTonemap finds that is no variable yet: the effects that are on, the chain's mode and each effect's Update words. */
	struct ChainSeen
	{
		std::vector<Index> order;
		bool single = false;                                   // the scene is in kMAIN and only there: the world chain's build, which no other scene runs
		bool linear = false;                                   // linear lighting: the scene is stored pre-exposed
		bool gradesByLut = true;                               // Color Grading's Skip LUT is off
		std::array<std::vector<std::uint64_t>, kSlots> words;  // by slot, what the effect's Update appended

		bool operator==(const ChainSeen&) const = default;
	};

	/**
	* @brief How Composite ends a chain with a_order. With linear lighting it ends with Color Grading's LUT, or, with no grading and nothing
	* after it, with the output conversion. Color Grading then only bakes its LUT, so it moves before Composite, which reads it.
	*/
	PostChain::Fusion Fuse(const ChainSeen& a_seen, std::vector<Index>& a_order)
	{
		using PostChain::Fusion;
		const auto composite = std::ranges::find(a_order, Index::Composite);
		if (!a_seen.linear || composite == a_order.end())
			return Fusion::None;
		const auto grading = std::ranges::find(a_order, Index::ColorGrading);
		if (grading == a_order.end())
			return composite + 1 == a_order.end() ? Fusion::Converted : Fusion::None;
		if (!a_seen.gradesByLut)
			return Fusion::None;
		std::rotate(composite, grading, grading + 1);
		return a_order.back() == Index::Composite ? Fusion::GradedLast : Fusion::Graded;
	}

	/** @brief Not Impl's: the ImageSpace steps are declared on it (PostsScene) before the feature sets up. */
	RenderGraph::Frame::Observed<ChainSeen>& ObservedChain()
	{
		static RenderGraph::Frame::Observed<ChainSeen> observed{ "PostProcessing.Chain" };
		return observed;
	}

	/** @brief Whether the chain leaves its result in ImageSpace::PostedScene. Under linear lighting a last Composite always draws. */
	bool PostsSceneOf(bool a_single, PostChain::Fusion a_fusion)
	{
		using PostChain::Fusion;
		return a_single && (a_fusion == Fusion::GradedLast || a_fusion == Fusion::Converted) && RenderGraph::Engine::ImageSpace::PostedScene();
	}

	/** @brief One effect of a chain: what its Key read from the revision, and its Update words. */
	struct EffectWords
	{
		Index index;
		std::vector<std::uint64_t> key, observed;

		bool operator==(const EffectWords&) const = default;
	};

	/** @brief The chain's key: its effects in draw order, its mode and the main targets' shape. */
	struct ChainKey
	{
		std::vector<EffectWords> effects;
		PostChain::Fusion fusion = PostChain::Fusion::None;
		bool single = false, linear = false;  // as in ChainSeen
		PostChain::Shape shape;
		// The engine's slots are stable for the session, so they follow from single and are not compared.
		FrameAnchors::Texture main;
		bool worldAtDisplaySize = false;  // which depth the effects read (Targets::DisplayFill::SceneDepth)
		std::uint64_t generation = 0;     // ClearShaderCache's count, so a reload builds again
		// The programs the plan of this key lists, built on the programs lane. Follows from the rest, so it is not compared.
		std::shared_ptr<const PostChain::ChainPrograms> programs;

		friend bool operator==(const ChainKey& a_left, const ChainKey& a_right)
		{
			return a_left.effects == a_right.effects && a_left.fusion == a_right.fusion && a_left.single == a_right.single && a_left.linear == a_right.linear &&
			       a_left.shape == a_right.shape && a_left.worldAtDisplaySize == a_right.worldAtDisplaySize && a_left.generation == a_right.generation;
		}
	};

	/** @brief The chain's declared program: every program one chain key's build asks for. Equal keys are one plan. */
	struct ProgramPlanKey
	{
		std::uint64_t generation = 0;
		std::vector<std::string> keys;  // sorted
		std::shared_ptr<const std::vector<PostChain::PlannedProgram>> programs;

		friend bool operator==(const ProgramPlanKey& a_left, const ProgramPlanKey& a_right)
		{
			return a_left.generation == a_right.generation && a_left.keys == a_right.keys;
		}
	};

	/** @brief Every program compiled this session, by generation and key, so a plan rebuilds only what is new. Any thread. */
	struct ProgramStore : PostChain::ChainPrograms
	{
		std::mutex mutex;
	};

	/** @brief Render thread. Resolved descs by key: the common defines read State, so they are resolved here, never on the lane. */
	using ResolvedPrograms = std::unordered_map<std::string, decltype(PostChain::PlannedProgram::desc)>;

	/** @brief One build of the chain. Its registration holds it, so a frame whose schedule holds it commits it. */
	struct ChainBuild
	{
		std::shared_ptr<PostChain::BuildState> state;
		std::vector<Index> order;
		std::vector<std::shared_ptr<PostChain::Run>> runs;  // one per order entry
		// Each is there only while the build has its draw.
		std::optional<PostChain::LatchRegion<PostProcessing::CopyCB>> input, output;
		bool single = false;  // ChainSeen::single
		// A chain whose result is in ImageSpace::PostedScene: its copy into kMAIN, for a frame whose tonemap reads kMAIN.
		std::optional<PostChain::Condition> postedToMain;
		PostChain::LatchRegion<PostProcessing::CopyCB> postedCopy;
	};
}

struct PostProcessingPasses::Impl
{
	rhi::Device device;
	std::array<std::unique_ptr<PostChain::Effect>, kSlots> effects;

	// ClearShaderCache's count. With ObservedChain, what both keys read, so it is made before the declarations.
	RenderGraph::Frame::Observed<std::uint64_t> shaderGeneration{ "PostProcessing.ShaderGeneration" };

	// The chain's client and its programs, declared on the effects' settings and on what is observed.
	RenderGraph::Frame::DeclaredClientOf<ChainBuild> declared;
	RenderGraph::Frame::DeclaredProgram<PostChain::ChainPrograms> chainPrograms;
	std::shared_ptr<ProgramStore> store = std::make_shared<ProgramStore>();
	ResolvedPrograms resolved;
	std::uint64_t buildGeneration = 0;  // numbers the builds in the logs
	std::uint64_t programsGeneration = 0;

	// Set by BeforeTonemap for the commit.
	bool ran = false;
	bool posted = false;       // the commit left the result in ImageSpace::PostedScene
	bool readsPosted = false;  // this frame's tonemap can read it there
	bool linear = false;
	bool colorGraded = false;
	bool exposureResolved = true;
	// The build this frame's schedule holds. The run calls its registration's commit.
	std::shared_ptr<ChainBuild> readyBuild;
	// The build the last commit wrote, until its stage is submitted. A second tonemap may clear readyBuild before that.
	std::shared_ptr<ChainBuild> committedBuild;
	float2 displaySize{};
	// A tonemap after the post stage was seen and logged.
	bool passedLogged = false;

	// Empty means on the graph. Logged when it changes.
	std::optional<std::string> reason;

	void SetRunning()
	{
		if (reason && reason->empty())
			return;
		logger::info("[ORG] Post Processing: the chain runs on the render graph ({} passes)", readyBuild->state->descs.size());
		reason = std::string();
	}

	void SetSkipped(std::string_view a_why)
	{
		if (reason && *reason == a_why)
			return;
		logger::info("[ORG] Post Processing: no chain runs this frame: {}", a_why);
		reason = a_why;
	}

	void Declare()
	{
		auto& pp = globals::features::postProcessing;
		RenderGraph::Frame::Dependencies dependencies;
		for (std::size_t i = 0; i < kSlots; ++i) {
			if (!pp.pipeline[i])
				continue;
			dependencies.push_back(RenderGraph::Frame::DependencyOf(pp.pipeline[i]->enabled));
			effects[i]->Declare(*pp.pipeline[i], dependencies);
		}
		dependencies.push_back(RenderGraph::Frame::DependencyOf(ObservedChain().Var()));
		dependencies.push_back(RenderGraph::Frame::DependencyOf(shaderGeneration.Var()));
		dependencies.push_back(RenderGraph::Frame::DependencyOf(RenderGraph::Frame::Vars::DisplaySize()));
		dependencies.push_back(RenderGraph::Frame::DependencyOf(RenderGraph::Frame::Vars::RenderSize()));
		// The first plan is empty (nothing is observed yet), so the declaration builds nothing. Later plans build on the lane.
		chainPrograms = RenderGraph::Frame::DeclareProgram(
			"PostProcessing::Chain", dependencies, [this](const RenderGraph::Frame::Inputs& a_values) { return PlanFor(a_values); },
			[store = store, device = device](const ProgramPlanKey& a_plan) { return BuildPlan(*store, device, a_plan); });
		declared = RenderGraph::Frame::DeclareClient<ChainKey, ChainBuild>(
			PostChain::kClientId, std::move(dependencies), [this](const RenderGraph::Frame::Inputs& a_values) { return Prepare(a_values); },
			[this](const ChainKey& a_key, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<ChainBuild> { return Make(a_key, a_client); });
	}

	/** @brief The chain's key for a_values, without its programs. Nullopt before BeforeTonemap observed the chain. Render thread. */
	std::optional<ChainKey> KeyFor(const RenderGraph::Frame::Inputs& a_values)
	{
		const auto* seen = ObservedChain().Get(a_values);
		if (!seen)
			return std::nullopt;
		namespace Targets = RenderGraph::Engine::Targets;
		const auto mainIndex = static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN);
		const auto mainCopyIndex = static_cast<std::uint32_t>(RE::RENDER_TARGETS::kMAIN_COPY);
		auto& pp = globals::features::postProcessing;
		ChainKey key{ .single = seen->single, .linear = seen->linear, .generation = GenerationOf(a_values) };
		// The chain draws at the display size. The main targets' formats are fixed for the session.
		const auto extent = a_values.Get(RenderGraph::Frame::Vars::DisplaySize());
		key.shape.width = extent.width;
		key.shape.height = extent.height;
		key.shape.mainFormat = Targets::Desc(Targets::Colour(mainIndex)).Format;
		key.shape.mainCopyFormat = seen->single ? key.shape.mainFormat : Targets::Desc(Targets::Colour(mainCopyIndex)).Format;
		key.main = PostChain::SceneMain();
		key.worldAtDisplaySize = Targets::DisplayFill::WorldAtDisplaySize(a_values);
		// kMAIN_COPY is a world target at the render size and the chain's image is the display's, so it gets no output and is not read:
		// scenes after the upscale draw into kMAIN.
		auto order = seen->order;
		// The revision that turns an effect off takes its textures down to one texel, and the tonemap sees the change only later. The camera
		// can turn Auto Exposure on without its setting, and Composite follows the others. Neither has such a texture.
		std::erase_if(order, [&](Index a_index) {
			const auto& effect = *pp.pipeline[static_cast<std::size_t>(a_index)];
			return a_index != Index::AutoExposure && !effect.IsAutoEnabled() && !a_values.Get(effect.enabled);
		});
		key.fusion = Fuse(*seen, order);
		for (const auto index : order) {
			const auto slot = static_cast<std::size_t>(index);
			auto& words = key.effects.emplace_back(EffectWords{ .index = index, .observed = seen->words[slot] });
			effects[slot]->Key(a_values, *pp.pipeline[slot], words.key);
		}
		return key;
	}

	std::uint64_t GenerationOf(const RenderGraph::Frame::Inputs& a_values) const
	{
		const auto* generation = shaderGeneration.Get(a_values);
		return generation ? *generation : 0;
	}

	/** @brief The declared program's key: every program the build of a_values' chain key asks for, in build order. Render thread. */
	ProgramPlanKey PlanFor(const RenderGraph::Frame::Inputs& a_values)
	{
		ProgramPlanKey plan{ .generation = GenerationOf(a_values) };
		const auto key = KeyFor(a_values);
		if (!key)
			return plan;
		auto programs = std::move(Assemble(*key, nullptr)->state->listed);
		for (auto& program : programs) {
			auto found = resolved.find(program.key);
			if (found == resolved.end()) {
				std::visit([](auto& a_desc) { RenderGraph::Programs::ResolveDefines(a_desc); }, program.desc);
				found = resolved.emplace(program.key, program.desc).first;
			}
			program.desc = found->second;
			plan.keys.push_back(program.key);
		}
		std::ranges::sort(plan.keys);
		plan.programs = std::make_shared<const std::vector<PostChain::PlannedProgram>>(std::move(programs));
		return plan;
	}

	/** @brief The declared program's build, on the programs lane. Null, logged, when a program does not build: that is fatal. */
	static std::shared_ptr<const PostChain::ChainPrograms> BuildPlan(ProgramStore& a_store, rhi::Device a_device, const ProgramPlanKey& a_plan)
	{
		auto built = std::make_shared<PostChain::ChainPrograms>();
		if (!a_plan.programs)
			return built;
		std::uint32_t compiled = 0;
		// Takes a program from the store, or compiles and stores it. False, logged, when it does not build.
		const auto take = [&]<class Program>(std::unordered_map<std::string, std::shared_ptr<const Program>>& a_stored,
							  std::unordered_map<std::string, std::shared_ptr<const Program>>& a_built,
							  const typename Program::Desc& a_desc, const std::string& a_source, const std::string& a_key) {
			const auto stored = std::format("{}|{}", a_plan.generation, a_key);
			std::shared_ptr<const Program> program;
			{
				const std::lock_guard lock(a_store.mutex);
				if (const auto found = a_stored.find(stored); found != a_stored.end())
					program = found->second;
			}
			if (!program) {
				program = Program::Load(a_device, a_desc);
				if (!program) {
					logger::critical("[ORG] Post Processing: {} ({}) did not build on the programs lane", a_source, a_key);
					return false;
				}
				++compiled;
				const std::lock_guard lock(a_store.mutex);
				a_stored.emplace(stored, program);
			}
			a_built.emplace(a_key, std::move(program));
			return true;
		};
		for (const auto& planned : *a_plan.programs) {
			const auto* raster = std::get_if<RasterProgram::Desc>(&planned.desc);
			const auto* compute = std::get_if<ComputeProgram::Desc>(&planned.desc);
			if (raster ? !take(a_store.raster, built->raster, *raster, raster->pixelSource, planned.key) :
						 !take(a_store.compute, built->compute, *compute, compute->source, planned.key))
				return nullptr;
		}
		logger::info("[ORG] Post Processing: the chain's {} programs are built on the programs lane ({} new)", a_plan.programs->size(), compiled);
		return built;
	}

	/** @brief The client's key function, when a revision starts. The revision started once its programs were built, so the plan's are there. */
	std::optional<ChainKey> Prepare(const RenderGraph::Frame::Inputs& a_values)
	{
		auto key = KeyFor(a_values);
		if (!key)
			return std::nullopt;
		key->programs = chainPrograms.For(a_values);
		return key;
	}

	/** @brief The chain of a_key: the input copy, the effects in order, the output copy. Without programs it is a listing (PostChain::Builder). */
	std::shared_ptr<ChainBuild> Assemble(const ChainKey& a_key, const PostChain::ChainPrograms* a_programs)
	try {
		const auto& shape = a_key.shape;
		const PostChain::Image main{ a_key.main, shape.mainFormat };
		const auto fusion = a_key.fusion;
		auto next = std::make_shared<PostChain::BuildState>();
		if (a_programs) {
			next->programs = a_programs;
			next->latch = RenderGraph::MakeLatch("cs.pp.latch", PostChain::kLatchBytes);
			next->gate = RenderGraph::RunGate::Create("cs.pp.gate", PostChain::kGateEntries);
			next->passes = std::make_unique<RenderGraph::AnchorPasses::Builder>(FrameAnchors::Anchor::Tonemap, PostChain::kClientId, PostChain::kOrderBase,
				next->latch, next->gate);
		}
		next->main = main;
		if (PostsSceneOf(a_key.single, fusion)) {
			const auto* scene = RenderGraph::Engine::ImageSpace::PostedScene();
			next->posted = { RenderGraph::AnchorPasses::TextureOf(*scene), shape.mainFormat };
			next->twins.push_back(scene);
		}
		auto build = std::make_shared<ChainBuild>();
		build->state = next;
		build->single = a_key.single;

		const auto builderFor = [&](std::string_view a_step) { return PostChain::Builder(*next, shape, a_key.linear, fusion, a_step); };
		// A copy.ps draw, and its constants. A real copy has no run gate, so it would run on frames the chain does not.
		const auto copy = [](PostChain::Builder& a_builder, const char* a_name, const PostChain::Image& a_source, const PostChain::Image& a_target,
							  PostChain::Condition a_when = {}) {
			const auto constants = a_builder.Latch<PostProcessing::CopyCB>();
			a_builder.Draw({ .name = a_name,
				.shader = { PostChain::kCopyShader },
				.bindings = { Bind::Srv(a_source), Bind::Latch(constants) },
				.target = a_target,
				.when = a_when });
			return constants;
		};

		// Without linear lighting the scene is converted into the input image.
		const auto copyInput = [&] {
			auto builder = builderFor("input");
			const auto image = builder.CreateImage("PostProcessing::Input", PostChain::kInputFormat, D3D11_BIND_RENDER_TARGET);
			build->input = copy(builder, "copy", main, image);
			builder.SetCurrent(image);
		};
		// With linear lighting the input conversion is the identity, so where the scene is always in kMAIN the effects read it there. It is
		// copied only when no effect makes an image of its own before a draw that writes kMAIN.
		next->current = main;
		bool readsMain = a_key.single && a_key.linear;
		if (!readsMain)
			copyInput();
		const auto depth = RenderGraph::Engine::Targets::DisplayFill::SceneDepth(a_key.worldAtDisplaySize);
		const auto motion = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGETS::kMOTION_VECTOR));
		if (!motion)
			throw std::runtime_error("the motion vectors cannot be imported");
		for (const auto& [index, key, observed] : a_key.effects) {
			if (next->Failed())
				break;
			if (readsMain && index == Index::Composite && fusion == PostChain::Fusion::Converted && !next->posted) {
				copyInput();
				readsMain = false;
			}
			auto builder = builderFor(StepName(index));
			build->order.push_back(index);
			build->runs.push_back(effects[static_cast<std::size_t>(index)]->BuildRun(builder, { .key = key, .observed = observed, .depth = depth, .motion = motion, .shaderGeneration = a_key.generation }));
			readsMain = readsMain && builder.ReadsMain();
		}
		if (readsMain)
			copyInput();

		// The output, into kMAIN unless Composite wrote it there.
		if (auto builder = builderFor("output"); !builder.ReadsMain()) {
			if (next->posted) {
				// The world's tonemap reads the result where it is. A menu's reads kMAIN.
				build->postedToMain = builder.When();
				build->postedCopy = copy(builder, "main", next->posted, main, *build->postedToMain);
			} else {
				build->output = copy(builder, "main", builder.Current(), main);
			}
		}

		if (next->Failed())
			throw std::runtime_error(next->Failure());
		return build;
	} catch (const std::exception& e) {
		RenderGraph::Fatal(PostProcessingPasses::kName, fmt::format("the chain could not be built: {}", e.what()));
	}

	/** @brief The make function: the build and its registration in a_client. */
	std::shared_ptr<ChainBuild> Make(const ChainKey& a_key, FrameAnchors::ClientDesc& a_client)
	{
		auto build = Assemble(a_key, a_key.programs.get());
		const auto& next = build->state;
		next->descs = next->passes->Take();
		next->programs = nullptr;  // the passes hold theirs

		a_client.id = PostChain::kClientId;
		a_client.passes = next->descs;
		a_client.sharedConstants = next->passes->ReadsSharedConstants();
		a_client.registerResources = [next](org::RenderGraph& a_graph) {
			for (const auto& image : next->images)
				image->Register(a_graph);
			for (const auto* twin : next->twins)
				twin->Register(a_graph);
			for (const auto& resource : next->registered)
				a_graph.RegisterResource(org::ResourceIdentifier(resource->GetName()), resource);
		};
		// A run calls the callbacks of the registration the schedule holds, whose build readyBuild is. active is asked of the newest one.
		a_client.commit = [this](const FrameAnchors::Point&) {
			committedBuild = readyBuild;
			if (readyBuild)
				Commit(*readyBuild);
		};
		a_client.executed = [this](const FrameAnchors::Point&) {
			if (const auto committed = std::exchange(committedBuild, nullptr))
				Executed(*committed);
		};
		a_client.active = [this] { return readyBuild != nullptr; };
		std::string steps = "input";
		for (const auto index : build->order)
			steps += std::format(", {}", StepName(index));
		if (a_key.fusion != PostChain::Fusion::None)
			steps += PostChain::Grades(a_key.fusion) ? " (composite grades)" : " (composite converts into kMAIN)";
		logger::info("[ORG] Post Processing: chain {} built for the next revision ({}, output; {} passes, {} programs, {}x{})", ++buildGeneration, steps,
			next->descs.size(), a_key.programs->raster.size() + a_key.programs->compute.size(), a_key.shape.width, a_key.shape.height);
		return build;
	}

	void Commit(const ChainBuild& a_build)
	{
		auto& pp = globals::features::postProcessing;
		const PostChain::CommitContext commit(*a_build.state, RenderGraph::RunGate::Current(), displaySize);
		commit.Open(PostChain::Condition{});
		if (a_build.input)
			commit.Write(*a_build.input, PostProcessing::CopyCB{ .gamma = linear ? 1.0f : Util::ColorSpace::GAME_GAMMA });
		for (std::size_t i = 0; i < a_build.order.size(); ++i) {
			ZoneScopedN("CS.PP.StepCommit");
			[[maybe_unused]] const char* name = StepName(a_build.order[i]);
			ZoneText(name, std::strlen(name));
			a_build.runs[i]->Commit(commit, *pp.pipeline[static_cast<std::size_t>(a_build.order[i])]);
		}
		if (a_build.output)
			commit.Write(*a_build.output, pp.OutputConversion(colorGraded, exposureResolved));
		posted = a_build.postedToMain && readsPosted;
		if (a_build.postedToMain && !posted) {
			commit.Write(a_build.postedCopy, PostProcessing::CopyCB{});
			commit.Open(*a_build.postedToMain);
		}
		ran = true;
	}

	void Executed(const ChainBuild& a_build)
	{
		for (const auto& run : a_build.runs)
			run->Executed();
	}

	/** @brief The build this frame's schedule holds, or null with the reason in a_why, and the chain draws nothing. */
	std::shared_ptr<ChainBuild> HeldBuild(std::string& a_why)
	{
		const auto held = declared.Held(FrameAnchors::Anchor::Tonemap);
		const auto& place = held.Placement();
		if (place.draws)
			return held.Shared();
		if (place.reason == FrameAnchors::Reason::Unregistered) {
			// Its key needs one observed tonemap. Every later frame has a build.
			a_why = "the chain has no build before its first observed tonemap";
			return nullptr;
		}
		if (!place.InStage()) {
			// A frame kind without a post stage, such as the main menu's, has no place for the chain.
			a_why = fmt::format("this frame has no post stage that holds the chain ({})", FrameAnchors::ReasonName(place.reason));
			return nullptr;
		}
		if (!place.MayLag())
			RenderGraph::Fatal(PostProcessingPasses::kName, fmt::format("the post stage will never hold the chain ({})", FrameAnchors::ReasonName(place.reason)));
		a_why = fmt::format("the post stage has no schedule that holds the chain yet ({})", FrameAnchors::ReasonName(place.reason));
		return nullptr;
	}
};

PostProcessingPasses::PostProcessingPasses() = default;
PostProcessingPasses::~PostProcessingPasses() = default;

void PostProcessingPasses::Setup()
{
	auto* host = BeginSetup();
	if (!host)
		return;
	auto state = std::make_unique<Impl>();
	state->device = org::host::Device(*host);
	std::string ported;
	auto& pp = globals::features::postProcessing;
	for (std::size_t i = 0; i < kSlots; ++i) {
		state->effects[i] = kChainSlots[i].make();
		if (pp.pipeline[i])
			ported += std::format("{}{}", ported.empty() ? "" : ", ", pp.pipeline[i]->GetType());
	}
	state->Declare();
	impl = std::move(state);
	logger::info("[ORG] Post Processing: the tonemap chain runs on the render graph ({}); it follows the frame revisions", ported);
}

void PostProcessingPasses::BeforeTonemap()
{
	if (!impl)
		return;
	auto& s = *impl;
	s.readyBuild.reset();
	s.ran = false;
	s.posted = false;
	// A second tonemap in the frame can come after the post stage has ended: the loading menu's 3D model draws one in every frame of
	// DCLF's load hold. No stage takes it, so no chain runs for it.
	// It leaves the logged state alone, or the chain would seem to leave and rejoin the graph each frame.
	if (FrameAnchors::Place(PostChain::kClientId, FrameAnchors::Anchor::Tonemap).reason == FrameAnchors::Reason::Passed) {
		if (!s.passedLogged) {
			s.passedLogged = true;
			logger::info("[ORG] Post Processing: a tonemap after this frame's post stage, such as a menu scene's, runs no chain (logged once)");
		}
		return;
	}

	auto& pp = globals::features::postProcessing;
	auto* state = globals::state;
	const bool linear = globals::features::linearLighting.IsLinearLightingActive();
	if (state->GetTonemapOwner() != State::TonemapOwner::kPostProcessing) {
		s.SetSkipped("Post Processing does not own the tonemap");
		return;
	}

	pp.UpdatePipeline();
	auto order = pp.ChainOrder();
	// Without Composite the scene stays pre-exposed, so grading is skipped and the output copy divides it out.
	const bool exposureResolved = !linear || state->preExposure == 1.0f || std::ranges::find(order, Index::Composite) != order.end();
	if (!exposureResolved)
		std::erase_if(order, [&](Index a_index) { return a_index == Index::ColorGrading || pp.pipeline[static_cast<std::size_t>(a_index)]->DrawAfterColorGrading(); });

	if (const auto display = RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::DisplaySize()); !display.width || !display.height)
		Fatal("the display size is not known");
	ChainSeen seen;
	for (const auto index : order) {
		const auto slot = static_cast<std::size_t>(index);
		s.effects[slot]->Update(*pp.pipeline[slot], seen.words[slot]);
	}

	// kMAIN is read and written back, and nothing reads kMAIN_COPY after it. Without linear lighting the menus' scenes run this chain too,
	// so there one build serves both.
	// CS's ImageSpace steps keep the world scene in kMAIN, so kMAIN_COPY holds an older copy at best.
	const bool sceneInMain = RenderGraph::Engine::ImageSpace::SceneInMain();
	const bool single = linear && sceneInMain;
	if (!PostChain::SceneMain())
		Fatal("kMAIN has no slot");
	seen.single = single;
	seen.linear = linear;
	seen.gradesByLut = !pp.GetPipelineFeature<ColorGrading>(Index::ColorGrading)->settings.skipLUT;
	seen.order = std::move(order);
	s.displaySize = Util::DisplaySize();

	ObservedChain().Observe(seen);

	std::string why;
	const auto build = s.HeldBuild(why);
	if (!build) {
		s.SetSkipped(why);
		return;
	}
	if (build->single && !single) {
		s.SetSkipped("the build this frame runs reads the world scene only");
		return;
	}

	// The held build can be older than this frame's order, so the output copy goes by what the build draws. A build that grades without
	// Composite has graded the pre-exposed scene, which is the exposure the picture should have. Dividing after its tonemap would undo that.
	const auto draws = [&](Index a_index) { return std::ranges::find(build->order, a_index) != build->order.end(); };
	const bool colorGraded = draws(Index::ColorGrading);
	s.linear = linear;
	s.readsPosted = RenderGraph::Engine::ImageSpace::TonemapReadsPosted();
	s.colorGraded = colorGraded;
	s.exposureResolved = !linear || colorGraded || draws(Index::Composite);
	s.readyBuild = build;
	s.SetRunning();
}

bool PostProcessingPasses::Ran() const
{
	return impl && impl->ran;
}

bool PostProcessingPasses::PostsScene(const RenderGraph::Frame::Inputs& a_values)
{
	const auto* seen = ObservedChain().Get(a_values);
	if (!seen)
		return false;
	// A revision that turns an effect off can post a frame before this says so. The chain then copies the result into kMAIN.
	auto order = seen->order;
	return PostsSceneOf(seen->single, Fuse(*seen, order));
}

RenderGraph::Frame::Dependency PostProcessingPasses::PostsSceneDependency()
{
	return RenderGraph::Frame::DependencyOf(ObservedChain().Var());
}

bool PostProcessingPasses::Posted() const
{
	return impl && impl->posted;
}

void PostProcessingPasses::ClearShaderCache()
{
	if (!impl)
		return;
	{
		const std::lock_guard lock(impl->store->mutex);
		impl->store->raster.clear();
		impl->store->compute.clear();
	}
	impl->resolved.clear();
	impl->shaderGeneration.Observe(++impl->programsGeneration);
}
