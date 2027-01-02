
#include "Features/PhysicalSky/CloudMaps.h"
#include "RenderGraph/Fatal.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/CloudInputs.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"
#include "Utils/Logging.h"

#include <ORGModuleServices/Passes/GenerateMipsPass.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/LatchBlock.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <unordered_set>

CloudMaps::CloudMaps() = default;
CloudMaps::~CloudMaps() = default;

namespace
{
	using Bind = RenderGraph::AnchorPasses::Bind;
	using Program = CloudMaps::Program;

	constexpr const char* kClientId = "cs.physical-sky.cloud-maps";
	// Below the cloud renderer's 160.
	constexpr std::int32_t kClientOrder = 150;
	constexpr std::int32_t kRendererOrder = 160;

	struct ProgramDesc
	{
		const char* source;
		const wchar_t* entry;
		std::uint32_t words;  // of the push block
	};

	// In Program order (validate-shaders.py reports the push blocks' words).
	constexpr std::array<ProgramDesc, static_cast<std::size_t>(Program::Count)> kPrograms{ {
		{ "PhysicalSky/NdfNoise.cs.hlsl", L"main", 3 },
		{ "PhysicalSky/NdfGenerate.cs.hlsl", L"main", 13 },
		{ "PhysicalSky/MidCloudGenerate.cs.hlsl", L"main", 10 },
		{ "PhysicalSky/CirrusGenerate.cs.hlsl", L"generateWeather", 10 },
		{ "PhysicalSky/LocalNdf.cs.hlsl", L"main", 10 },
		{ "PhysicalSky/StormNdf.cs.hlsl", L"main", 11 },
		{ "PhysicalSky/CloudNoiseGenerate.cs.hlsl", L"generateShape", 7 },
		{ "PhysicalSky/CloudNoiseGenerate.cs.hlsl", L"generateShapeMip", 7 },
		{ "PhysicalSky/CloudNoiseGenerate.cs.hlsl", L"generateAdjustment", 7 },
		{ "PhysicalSky/CloudNoiseGenerate.cs.hlsl", L"generateAdjustmentMip", 7 },
		{ "PhysicalSky/CloudCrossSection.cs.hlsl", L"main", 9 },
	} };

	constexpr auto kOwners = static_cast<std::size_t>(CloudMaps::Owner::Count);

	using MapPtr = std::shared_ptr<const GraphResources::Resource>;

	/** @brief One registered step. Two equal descs are the same pass. */
	struct StepDesc
	{
		std::string name;
		Program program = Program::Count;
		std::vector<CloudMaps::Input> inputs;
		std::uint32_t latchBytes = 0;
		bool operator==(const StepDesc&) const = default;
	};
	using StepList = std::shared_ptr<const std::vector<StepDesc>>;

	/** @brief The client's key. It holds every map and file that a step uses or the cloud renderer reads. */
	struct StepSet
	{
		std::array<StepList, kOwners> lists;
		std::vector<MapPtr> read;
		bool operator==(const StepSet&) const = default;
	};

	struct Registration
	{
		struct Placed
		{
			std::uint32_t entry = 0;
			std::uint32_t offset = 0;
		};
		std::array<StepList, kOwners> lists;
		std::array<std::vector<Placed>, kOwners> placed;
		std::shared_ptr<RenderGraph::RunGate> gate;
		std::shared_ptr<org::LatchBlock> latch;
	};

	/** @brief What a step runs with. */
	struct StepValues
	{
		std::vector<std::byte> constants;
		std::array<std::uint32_t, 3> groups{ 1, 1, 1 };
	};

	// Every live map.
	std::vector<std::weak_ptr<const GraphResources::Resource>> s_maps;
	// Held by the latest registration.
	std::unordered_set<MapPtr> s_registered;
	// The maps that a step wrote. The contents of the others are undefined.
	std::set<std::weak_ptr<const GraphResources::Resource>, std::owner_less<>> s_written;
	// What Gather read last stays registered, though no step uses it.
	std::vector<MapPtr> s_read;
	// Whether the key may differ from the one observed last.
	bool s_changed = false;
}

struct CloudMaps::Impl
{
	std::array<RenderGraph::Programs::Fixed<ComputeProgram>, static_cast<std::size_t>(Program::Count)> programs;
	RenderGraph::Programs::Fixed<ComputeProgram> mips;
	std::array<org::OwnedDescriptorBinding, static_cast<std::size_t>(Sampler::Count)> samplers;

	struct Manager
	{
		StepList steps;
		std::vector<std::optional<StepValues>> waiting;  // by step, until its run was submitted
		bool committed = false;                          // the frame's commit took them

		bool Waits() const
		{
			return std::ranges::any_of(waiting, [](const auto& a_values) { return a_values.has_value(); });
		}
	};
	std::array<Manager, kOwners> managers;

	RenderGraph::Frame::Observed<StepSet> stepSet{ "PhysicalSky.CloudMaps.Steps" };
	RenderGraph::Frame::DeclaredClient client;

	// Whether the frame's description has the client on.
	bool declared = false;

	bool Pending() const
	{
		return std::ranges::any_of(managers, [](const Manager& a_manager) { return !a_manager.committed && a_manager.Waits(); });
	}

	/** @brief At the frame's start. What a dropped run took has to run again. */
	bool Declare()
	{
		for (auto& manager : managers)
			manager.committed = false;
		return declared = Pending();
	}

	/**
	* @brief Runs the waiting steps of each manager whose list the registration holds. A manager also waits while a map that its steps
	* read is still to be written by an earlier one that waits, as its steps would run once, from the old contents.
	*/
	void Commit(const Registration& a_registration)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		const auto run = org::host::CurrentRun(*host);
		std::unordered_set<MapPtr> late;
		for (std::size_t owner = 0; owner < kOwners; ++owner) {
			auto& manager = managers[owner];
			if (!manager.Waits())
				continue;
			bool waits = a_registration.lists[owner] != manager.steps;
			std::vector<MapPtr> writes;
			for (std::size_t i = 0; i < manager.waiting.size(); ++i) {
				if (!manager.waiting[i])
					continue;
				for (const auto& input : (*manager.steps)[i].inputs) {
					if (input.Writes())
						writes.push_back(input.texture.map);
					else
						waits |= late.contains(input.texture.map);
				}
			}
			if (waits) {
				late.insert(writes.begin(), writes.end());
				continue;
			}
			manager.committed = true;
			for (std::size_t i = 0; i < manager.waiting.size(); ++i) {
				const auto& values = manager.waiting[i];
				if (!values)
					continue;
				const auto& step = (*manager.steps)[i];
				const auto& placed = a_registration.placed[owner][i];
				if (step.latchBytes)
					a_registration.latch->Write(run, placed.offset, std::span(values->constants).first((std::min)(values->constants.size(), std::size_t(step.latchBytes))));
				// The mips' group counts are their constants.
				if (step.program != Program::Mips)
					a_registration.gate->OpenDispatch(placed.entry, values->groups[0], values->groups[1], values->groups[2]);
			}
		}
	}

	/** @brief After the committed run was submitted. */
	void Executed()
	{
		for (auto& manager : managers) {
			if (!std::exchange(manager.committed, false))
				continue;
			for (std::size_t i = 0; i < manager.waiting.size(); ++i) {
				if (!std::exchange(manager.waiting[i], std::nullopt))
					continue;
				for (const auto& input : (*manager.steps)[i].inputs)
					if (input.Writes())
						s_written.insert(input.texture.map);
			}
		}
	}
};

namespace
{
	/** @brief A name no live map has, as the graph registers resources by name. */
	std::string UniqueName(std::string_view a_name)
	{
		std::string name(a_name);
		const auto taken = [&](const auto& a_map) {
			const auto map = a_map.lock();
			return map && map->Name() == name;
		};
		for (std::uint32_t i = 1; std::ranges::any_of(s_maps, taken); ++i)
			name = std::format("{}#{}", a_name, i);
		return name;
	}

	/** @brief A texture's graph handle, null for an empty one. Clears a_ok when a pass can't read it yet. a_byStep: a cloud map step writes it. */
	FrameAnchors::Texture HandleOf(const CloudTexture& a_texture, bool& a_ok, bool a_byStep = true)
	{
		if (a_texture.file)
			return a_texture.file->texture;
		if (!a_texture.map)
			return {};
		s_read.push_back(a_texture.map);
		// The next registration adds it.
		if (!s_registered.contains(a_texture.map)) {
			a_ok = false;
			s_changed = true;
		}
		if (a_byStep && !s_written.contains(a_texture.map))
			a_ok = false;
		return RenderGraph::AnchorPasses::TextureOf(*a_texture.map);
	}

	/** @brief a_latch is the offset of the step's constants. */
	Bind BindOf(const CloudMaps::Input& a_input, std::span<const org::OwnedDescriptorBinding> a_samplers, std::uint32_t a_latch)
	{
		using Kind = CloudMaps::Input::Kind;
		const auto& [map, file] = a_input.texture;
		switch (a_input.kind) {
		case Kind::Srv:
			if (map)
				return Bind::Srv(*map, a_input.mip);
			if (file)
				return file->dimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? Bind::SrvArray(file->texture) : Bind::Srv(file->texture);
			return Bind::Handle(DCLF::GpuTextures::Get().NullIndex());
		case Kind::Uav:
			return Bind::Uav(*map, a_input.mip);
		case Kind::UavArray:
			return Bind::UavArray(RenderGraph::AnchorPasses::TextureOf(*map));
		case Kind::Sampler:
			return Bind::Handle(a_samplers[a_input.value].Index());
		case Kind::Latch:
			return Bind::Latch(a_latch);
		default:
			return Bind::Handle(a_input.value);
		}
	}

	template <class Texture, class Desc>
	std::shared_ptr<const Texture> MakeMap(Desc a_desc, UINT a_depth, const char* a_name, bool a_array = false,
		GraphResources::Export a_d3d11 = GraphResources::Export::None)
	{
		a_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		a_desc.MiscFlags = a_desc.CPUAccessFlags = 0;
		a_desc.Usage = D3D11_USAGE_DEFAULT;
		if (!a_desc.MipLevels)
			a_desc.MipLevels = static_cast<UINT>(std::bit_width((std::max)({ a_desc.Width, a_desc.Height, a_depth, 1u })));
		const auto expired = [](const auto& a_map) { return a_map.expired(); };
		std::erase_if(s_maps, expired);
		std::erase_if(s_written, expired);
		const auto name = UniqueName(a_name);
		auto map = std::make_shared<const Texture>(a_desc, name,
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent, .d3d11 = a_d3d11, .array = a_array });
		if (!map->Graph())
			RenderGraph::Fatal(CloudMaps::kName, fmt::format("{} could not be made on the render graph", name));
		s_maps.push_back(map);
		return map;
	}
}

CloudMap2D CloudMaps::MakeTexture2D(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name, bool a_array, GraphResources::Export a_d3d11)
{
	return MakeMap<GraphResources::Texture2D>(a_desc, 1, a_name, a_array, a_d3d11);
}

CloudMap3D CloudMaps::MakeTexture3D(const D3D11_TEXTURE3D_DESC& a_desc, const char* a_name)
{
	return MakeMap<GraphResources::Texture3D>(a_desc, a_desc.Depth, a_name);
}

FrameAnchors::Texture CloudMaps::Registered(const CloudTexture& a_map)
{
	return s_registered.contains(a_map.map) && s_written.contains(a_map.map) ? RenderGraph::AnchorPasses::TextureOf(*a_map.map) : FrameAnchors::Texture{};
}

void CloudMaps::Setup(const PhysicalSky& a_feature)
{
	if (!BeginSetup())
		return;
	auto next = std::make_shared<Impl>();
	for (std::size_t i = 0; i < kPrograms.size(); ++i) {
		const auto& program = kPrograms[i];
		next->programs[i] = RenderGraph::Programs::Queue("CloudMaps", ComputeProgram::Desc{ .source = program.source, .entry = program.entry, .constantWords = program.words });
	}
	next->mips = RenderGraph::Programs::Queue("CloudMaps", ComputeProgram::GenerateMips(false));
	next->samplers = { ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearWrap), ShaderBindings::Sampler(ShaderBindings::SamplerPreset::LinearClamp) };
	if (!std::ranges::all_of(next->samplers, [](const auto& a_sampler) { return static_cast<bool>(a_sampler); }))
		Fatal("the samplers could not be made");
	using namespace RenderGraph::Frame;
	const auto makeClient = [](const std::shared_ptr<Impl>& a_state, const StepSet& a_set, FrameAnchors::ClientDesc& a_client) {
		auto registration = std::make_shared<Registration>();
		registration->lists = a_set.lists;
		std::uint32_t entries = 0, bytes = 0;
		for (std::size_t owner = 0; owner < kOwners; ++owner) {
			if (!a_set.lists[owner])
				continue;
			for (const auto& step : *a_set.lists[owner]) {
				registration->placed[owner].push_back({ entries++, bytes });
				bytes += (step.latchBytes + 15u) & ~15u;
			}
		}
		registration->gate = RenderGraph::RunGate::Create(std::format("{}.gate", kClientId), (std::max)(entries, 1u));
		registration->latch = RenderGraph::MakeLatch(std::format("{}.latch", kClientId), (std::max)(bytes, 16u));

		namespace AnchorPasses = RenderGraph::AnchorPasses;
		const auto base = (std::min)(kClientOrder, kRendererOrder - 1 - static_cast<std::int32_t>(entries));
		AnchorPasses::Builder builder(FrameAnchors::Anchor::Prepass, kClientId, base, registration->latch, registration->gate);
		std::unordered_set<MapPtr> maps(a_set.read.begin(), a_set.read.end());
		for (std::size_t owner = 0; owner < kOwners; ++owner) {
			for (std::size_t i = 0; i < registration->placed[owner].size(); ++i) {
				const auto& step = (*a_set.lists[owner])[i];
				const auto& placed = registration->placed[owner][i];
				for (const auto& input : step.inputs)
					if (input.texture.map)
						maps.insert(input.texture.map);
				if (step.program == Program::Mips) {
					builder.Add(step.name, FrameAnchors::PassKind::Compute,
						[program = org::services::GenerateMipsProgram{ a_state->mips.Get(), false }, texture = step.inputs.front().texture.map->Graph(), latch = registration->latch,
							offset = placed.offset]() {
							return org::services::MakeGenerateMipsPass(program, texture, { latch, offset });
						});
					continue;
				}
				std::vector<Bind> bindings;
				for (const auto& input : step.inputs)
					bindings.push_back(BindOf(input, a_state->samplers, placed.offset));
				builder.Add(AnchorPasses::Dispatch{ .name = step.name,
					.program = a_state->programs[static_cast<std::size_t>(step.program)].Get(),
					.bindings = std::move(bindings),
					.gate = placed.entry });
			}
		}

		a_client.id = kClientId;
		a_client.passes = builder.TakeOrFatal(kName);
		a_client.registerResources = [maps](org::RenderGraph& a_graph) {
			for (const auto& map : maps)
				map->Register(a_graph);
		};
		logger::info("[ORG] Physical Sky cloud maps: {} registered with {} steps, {} maps and {} latch bytes", kClientId, entries, maps.size(), bytes);
		s_registered = std::move(maps);
		const std::weak_ptr<Impl> weak = a_state;
		// The maps rarely change. In the other frames the passes record only their barriers. Work submitted after a frame started waits.
		a_client.declared = [weak] {
			const auto state = weak.lock();
			return state && state->Declare();
		};
		a_client.active = [weak] {
			const auto state = weak.lock();
			return state && state->declared && state->Pending();
		};
		a_client.commit = [weak, registration](const FrameAnchors::Point&) {
			if (const auto state = weak.lock())
				state->Commit(*registration);
		};
		a_client.executed = [weak](const FrameAnchors::Point&) {
			if (const auto state = weak.lock())
				state->Executed();
		};
	};
	const auto& settings = a_feature.settings;
	const std::weak_ptr<Impl> weak = next;
	next->client = DeclareClient<StepSet>(
		kClientId, DependsOn(settings.enabled, settings.enableVolumetricClouds, next->stepSet.Var()),
		[weak](const Inputs& a_in) -> std::optional<StepSet> {
			const auto state = weak.lock();
			const auto& sky = globals::features::physicalSky.settings;
			if (!state || !a_in.Get(sky.enabled) || !a_in.Get(sky.enableVolumetricClouds))
				return std::nullopt;
			const auto* set = state->stepSet.Get(a_in);
			if (!set || std::ranges::none_of(set->lists, [](const StepList& a_list) { return bool(a_list); }))
				return std::nullopt;
			return *set;
		},
		[weak, makeClient](const StepSet& a_set, FrameAnchors::ClientDesc& a_client) {
			const auto state = weak.lock();
			if (!state)
				return false;
			makeClient(state, a_set, a_client);
			return true;
		});
	impl = std::move(next);
	logger::info("[ORG] Physical Sky cloud maps: the generators run on the render graph ({}, Prepass)", kClientId);
}

CloudMaps::Step CloudMaps::MipsOf(std::string a_name, const CloudMap2D& a_map)
{
	const auto& desc = a_map->Desc();
	const auto groups = org::services::PlanGenerateMipsGroups(desc.Width, desc.Height, desc.MipLevels, 1);
	const auto bytes = std::as_bytes(std::span(groups));
	Step step{ .name = std::move(a_name), .program = Program::Mips, .inputs = { Input::Uav(a_map) } };
	step.constants.assign(bytes.begin(), bytes.end());
	// The pass reads this many, also those that no mip needs.
	step.constants.resize((std::max)(desc.MipLevels, 2u) * sizeof(org::services::GenerateMipsGroups));
	return step;
}

void CloudMaps::Submit(Owner a_owner, std::vector<Step> a_steps)
{
	if (!IsActive())
		return;
	auto& manager = impl->managers[static_cast<std::size_t>(a_owner)];
	auto steps = std::make_shared<std::vector<StepDesc>>();
	std::vector<std::optional<StepValues>> waiting(a_steps.size());
	for (std::size_t i = 0; i < a_steps.size(); ++i) {
		auto& step = a_steps[i];
		if (std::ranges::any_of(step.inputs, [](const Input& a_input) { return a_input.Writes() && !a_input.texture.map; }))
			Fatal(std::format("step {} writes a texture that is not a cloud map", step.name));
		steps->push_back({ std::move(step.name), step.program, std::move(step.inputs), static_cast<std::uint32_t>(step.constants.size()) });
		if (step.due)
			waiting[i] = StepValues{ std::move(step.constants), step.groups };
		else if (i < manager.waiting.size() && (*manager.steps)[i].name == steps->back().name)
			waiting[i] = std::move(manager.waiting[i]);  // it still has to run
	}
	manager.waiting = std::move(waiting);
	manager.committed = false;
	if (!manager.steps || *manager.steps != *steps) {
		manager.steps = std::move(steps);
		s_changed = true;
	}
}

bool CloudMaps::Idle(Owner a_owner) const
{
	return !impl || !impl->managers[static_cast<std::size_t>(a_owner)].Waits();
}

void CloudMaps::EndFrame()
{
	if (!IsActive() || !std::exchange(s_changed, false))
		return;
	StepSet next{ .read = s_read };
	std::ranges::transform(impl->managers, next.lists.begin(), &Impl::Manager::steps);
	impl->stepSet.Observe(next);
}

bool CloudInputs::Gather(const PhysicalSky& a_feature, Inputs& a_out)
{
	a_out = {};
	static Util::ReasonLog s_reasons("[ORG] Physical Sky clouds: no clouds this frame", spdlog::level::warn);
	s_read.clear();
	const auto fail = [](const char* a_reason) {
		s_reasons.Report(a_reason);
		return false;
	};
	auto& maps = CloudMaps::Get();
	if (!maps.IsActive())
		return fail("the cloud maps are not on the render graph");
	bool ok = true;
	const auto& settings = a_feature.settings;
	a_out.shapeNoise = HandleOf(a_feature.baseShapeNoise, ok);
	a_out.profileLut = HandleOf(a_feature.cloudProfileLut, ok);
	a_out.adjustmentLut = HandleOf(a_feature.cloudAdjustmentLut, ok);
	const auto ndf = a_feature.ndfManager.GetNdf();
	if (!ndf)
		return fail("the cloud map is not generated yet");
	a_out.ndfHeight = HandleOf(ndf.height, ok);
	a_out.ndfModeling = HandleOf(ndf.modeling, ok);
	const auto& noise = a_feature.ndfManager.GetNoiseInputs();
	for (std::size_t i = 0; i < a_out.middleNoise.size(); ++i)
		a_out.middleNoise[i] = HandleOf(noise[i + 1], ok);
	if (settings.cloudLayer.middle.enabled)
		a_out.middleWeather = HandleOf(a_feature.midCloudMapManager.Weather(), ok);
	if (settings.cloudLayer.cirrus.enabled) {
		const auto cirrus = a_feature.cirrusMapManager.GetTextures();
		if (cirrus) {
			a_out.cirrusWeather = HandleOf(cirrus.weather, ok);
			a_out.cirrusPatterns = HandleOf(cirrus.patterns, ok);
		}
	}
	const auto local = a_feature.localNdfManager.GetTextures();
	a_out.localHeight = HandleOf(local.height, ok);
	a_out.localModeling = HandleOf(local.modeling, ok);
	a_out.localMaximum = HandleOf(a_feature.localNdfManager.GetMaximum(), ok);
	a_out.stormHeight = HandleOf(a_feature.cloudStormManager.Height(), ok);
	a_out.stormModeling = HandleOf(a_feature.cloudStormManager.Modeling(), ok);
	const auto& voxel = a_feature.voxelCloudManager;
	if (!voxel.Clouds().Empty()) {
		const auto& bindings = voxel.Bindings();
		for (std::uint32_t i = 0; i < VoxelCloudManager::kAssetSlots; ++i) {
			a_out.voxelModeling[i] = HandleOf(bindings[i], ok);
			a_out.voxelDistance[i] = HandleOf(bindings[VoxelCloudManager::kAssetSlots + i], ok);
		}
		a_out.voxelNoise = HandleOf(bindings[VoxelCloudManager::kAssetSlots * 2], ok);
		a_out.voxelLighting = HandleOf(voxel.Lighting(), ok, false);
	}
	// The shaders read one voxel noise volume, and this setting gives it to the NDF clouds.
	if (settings.cloudNoise.useVoxelNoise)
		a_out.voxelNoise = HandleOf(voxel.LoadedNoise(), ok);
	if (!ok)
		return fail("a map is not made yet");
	return true;
}
