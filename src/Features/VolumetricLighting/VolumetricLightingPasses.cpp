#include "VolumetricLightingPasses.h"
#include "Snapshot/EngineReads.h"

#include <winrt/base.h>

#include "EnginePorts/Pipeline/Descriptions.h"
#include "Feature.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/InteriorSun.h"
#include "Features/InteriorSunWindowEntries.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/VolumetricCloudsPasses.h"
#include "Features/SkySync.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/TerrainShadowsPasses.h"
#include "Features/VolumetricLighting.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/CommonDefines.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Simulation/Step.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/Logging.h"

#include <Resources/ExternalTextureResource.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace
{
	using Anchor = FrameAnchors::Anchor;
	using RenderTarget = RE::RENDER_TARGETS::RENDER_TARGET;
	using DepthTarget = RE::RENDER_TARGETS_DEPTHSTENCIL::RENDER_TARGET_DEPTHSTENCIL;
	namespace AnchorPasses = RenderGraph::AnchorPasses;
	namespace Pipeline = RenderGraph::Engine::Pipeline;
	namespace WindowEntries = DCLF::Integrations::InteriorSun::WindowEntries;

	constexpr const char* kClientId = "cs.volumetric-lighting";
	constexpr Anchor kAnchor = Anchor::VolumetricLighting;
	constexpr const char* kLogPrefix = "[ORG] Volumetric Lighting";
	// The size SetComputeShaderConstants uses for the density generation's PerTechnique block.
	constexpr std::size_t kGenerateBytes = 0x180;
	constexpr std::uint32_t kGenerateRows = static_cast<std::uint32_t>(kGenerateBytes / 16);

	// The apply writes one of the first two and reads the other, swapping by frame. The blurs end in the one it read.
	constexpr std::uint32_t kVolumetricTarget = RenderTarget::kIMAGESPACE_VOLUMETRIC_LIGHTING;
	constexpr std::uint32_t kPreviousTarget = RenderTarget::kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS;
	constexpr std::uint32_t kSwapTarget = RenderTarget::kIMAGESPACE_VOLUMETRIC_LIGHTING_COPY;

#include "Common/VolumetricLightingConstants.hlsli"

	using Float4 = std::array<float, 4>;

	/** @brief An engine sampler's shadow state address and filter modes. */
	struct SamplerModes
	{
		std::uint32_t address = 0, filter = 0;
	};
	// From the VL render (SE 100307) and the apply (SE 100475).
	constexpr SamplerModes kClampPoint{ 0, 0 }, kClampLinear{ 0, 1 }, kNoiseModes{ 5, 1 }, kWrapPoint{ 3, 0 };

	/** @brief In texels. */
	struct VolumeSize
	{
		std::uint32_t width = 0, height = 0, depth = 0;
		auto operator<=>(const VolumeSize&) const = default;
		explicit operator bool() const { return width >= 32 && height >= 32 && depth > 0; }
	};

	/** @brief The engine's format for the density volume. */
	D3D11_TEXTURE3D_DESC VolumeDesc(const VolumeSize& a_size)
	{
		return CD3D11_TEXTURE3D_DESC(DXGI_FORMAT_R16_FLOAT, (std::max)(a_size.width, 1u), (std::max)(a_size.height, 1u), (std::max)(a_size.depth, 1u), 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
	}

	VolumeSize SizeOf(const VolumetricLighting::TextureSize& a_size)
	{
		return { static_cast<std::uint32_t>((std::max)(a_size.Width, 0)), static_cast<std::uint32_t>((std::max)(a_size.Height, 0)),
			static_cast<std::uint32_t>((std::max)(a_size.Depth, 0)) };
	}

	/** @brief The VL descriptor (SE 100297, AE 107014). +0x00 intensity, +0x2C repartition range factor, +0x30 to +0x38 volume size. */
	const std::byte* Descriptor()
	{
		static REL::Relocation<const std::byte* (*)()> descriptor{ REL::RelocationID(100297, 107014) };
		return descriptor();
	}

	/** @brief SE 100298, AE 107015. The weather's value while it has one, else 0. */
	float TemporalFactor()
	{
		static REL::Relocation<float (*)()> temporal{ REL::RelocationID(100298, 107015) };
		return temporal();
	}

	/** @brief The sky's noise gradient, as the apply binds it (SE 100475, AE 107193). Null before it loads. */
	ID3D11ShaderResourceView* NoiseGradientView()
	{
		CS_ENGINE_READ_MARK(ShaderManagerState);
		const auto* holder = *reinterpret_cast<const std::byte* const*>(REL::RelocationID(525022, 411504).address());
		if (!holder)
			return nullptr;
		const auto* texture = *reinterpret_cast<const std::byte* const*>(holder + 0x48);
		return texture ? *reinterpret_cast<ID3D11ShaderResourceView* const*>(texture + 0x10) : nullptr;
	}

	/** @brief From the INI settings the VL render's first call uses to create the volume. */
	VolumeSize NoiseSize()
	{
		const auto setting = [](const char* a_name) -> std::uint32_t {
			auto* iniSettings = CS_ENGINE_READ(Ini, globals::game::iniSettingCollection);
			RE::Setting* found = iniSettings ? iniSettings->GetSetting(a_name) : nullptr;
			if (!found)
				if (auto* iniPrefSettings = CS_ENGINE_READ(Ini, globals::game::iniPrefSettingCollection))
					found = iniPrefSettings->GetSetting(a_name);
			return found ? static_cast<std::uint32_t>((std::max)(found->GetInteger(), 0)) : 0u;
		};
		return { setting("iVolumetricLightingNoiseTextureWidth:Display"), setting("iVolumetricLightingNoiseTextureHeight:Display"),
			setting("iVolumetricLightingNoiseTextureDepth:Display") };
	}

	/** @brief The render size and its last pixel. */
	VolumetricLightingBlurConstants BlurArea()
	{
		const float2 size = Util::RenderSize();
		const auto x = (std::max)(1, static_cast<std::int32_t>(size.x));
		const auto y = (std::max)(1, static_cast<std::int32_t>(size.y));
		return { { x, y }, { x - 1, y - 1 } };
	}

	// TG_DIM and WINDOW of ISVolumetricLightingBlurCS.
	constexpr std::uint32_t kBlurGroup = 256;
	constexpr std::uint32_t kBlurWindow = static_cast<std::uint32_t>(VolumetricLighting::BlurWindow);

	/** @brief A run's values, from Run to the prepares. */
	struct VLRun
	{
		std::uint32_t output = 0;  // the target the apply writes: 0 is kVolumetricTarget
		VolumeSize size;
		VolumetricLightingGenerateConstants generate{};
		VolumetricLightingApplyConstants apply{};
		VolumetricLightingBlurConstants blur{};
		RenderGraph::Frame::TemporalHistory::Key history{};  // what the run's result fits as the next render's history
	};

	using Block = VolumetricLightingPasses::Block;

	template <class T>
	T& Global(REL::RelocationID a_id)
	{
		return *reinterpret_cast<T*>(a_id.address());
	}

	/** @brief The sun shadow light's NiLight, from BSShaderManager::State::shadowSceneNode[0]. Null without a sun. */
	const RE::NiLight* SunShadowLight()
	{
		const auto* node = Global<const RE::ShadowSceneNode*>(REL::RelocationID(513211, 390951));
		const auto* sun = node ? node->GetRuntimeData().sunShadowDirLight : nullptr;
		return sun ? sun->light.get() : nullptr;
	}

	// The descriptor's floats are the weather's render data.
	using RenderData = RE::BSVolumetricLightingRenderData;
	static_assert(sizeof(RenderData) == sizeof(Block::descriptor));

	const RenderData& DataOf(const std::array<float, 12>& a_descriptor)
	{
		return *reinterpret_cast<const RenderData*>(a_descriptor.data());
	}

	// Not in CommonLib: DrawWorld's switch that, with the INI's, turns VL off, and the apply effect's request for a frame without the
	// temporal blend.
	constexpr std::size_t kDrawWorldNoVL = 0x51;
	constexpr std::size_t kApplyNoTemporal = 0x9;

	/** @brief What the block carries from update to update. Game thread. */
	struct GameState
	{
		std::array<float, 12> descriptor{};
		bool descriptorRead = false;
		std::array<float, 3> noiseOffset{};
		std::uint32_t noTemporal = 0;
		std::minstd_rand random{ 0x5eed };
	};

	GameState& Game()
	{
		static GameState state;
		return state;
	}

	/** @brief What the VL render (AE 107023, SE 100306 and its parts) reads of game data, and its noise step. Game thread. */
	void CaptureBlock(Snapshot::Builder& a_builder)
	{
		auto& game = Game();
		Block block;
		// CS never gives the engine its settings, so with the feature on its own switch counts.
		bool enabled = Global<bool>(REL::RelocationID(527940, 414913));
		if (auto& feature = globals::features::volumetricLighting; feature.loaded) {
			const auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
			const auto* cell = tes ? tes->interiorCell : nullptr;
			enabled = feature.NativeEnabled(cell != nullptr, cell && InteriorSun::CellHasSun(cell));
		}
		// The VL render's test.
		static REL::Relocation<const std::uint8_t* (*)()> drawWorld{ REL::RelocationID(100403, 107121) };
		const auto* world = drawWorld();
		block.renders = enabled && !((world && world[kDrawWorldNoVL] && Global<bool>(REL::RelocationID(513414, 391215))) || Global<bool>(REL::RelocationID(528107, 415052)));
		if (!std::exchange(game.descriptorRead, true))
			std::memcpy(game.descriptor.data(), Descriptor(), sizeof(game.descriptor));
		// The VL render copies the weather's render data into its descriptor while the copy switch is on.
		if (block.renders && Global<bool>(REL::RelocationID(527941, 414914)))
			std::memcpy(game.descriptor.data(), &Global<float>(REL::RelocationID(527717, 414627)), sizeof(game.descriptor));
		block.descriptor = game.descriptor;
		if (const auto* niLight = SunShadowLight()) {
			// A light shines along its world X axis, the rotation's first column.
			const auto& rotation = niLight->world.rotate.entry;
			const float x = rotation[0][0], y = rotation[1][0], z = rotation[2][0];
			const float length = std::sqrt(y * y + x * x + z * z);
			if (length > 1.0e-6f) {
				const float inverse = 1.0f / length;
				block.sunDirection = { inverse * x, inverse * y, inverse * z };
			}
			const auto& diffuse = niLight->GetLightRuntimeData().diffuse;
			block.sunDiffuse = { diffuse.red, diffuse.green, diffuse.blue };
			block.sunWorking = globals::features::linearLighting.IsSunlightOverridden(niLight);
		}
		// For NativeColour.
		const auto& linear = globals::features::linearLighting;
		block.linearLighting = linear.loaded && linear.IsLinearLightingActive();
		block.acescg = block.linearLighting && linear.IsACEScgActive();
		block.cascadeFlag = Global<std::int32_t>(REL::RelocationID(513334, 391108)) == 1;
		block.temporal = TemporalFactor();
		block.noiseGradient = NoiseGradientView();
		// The apply effect's no-temporal request, taken here.
		if (const auto* manager = Global<const RE::ImageSpaceManager*>(REL::RelocationID(527731, 414660)); block.renders && manager)
			if (auto* apply = reinterpret_cast<std::byte*>(manager->GetRuntimeData().BSImagespaceShaderISApplyVolumetricLighting.get()); apply && *reinterpret_cast<const bool*>(apply + kApplyNoTemporal)) {
				*reinterpret_cast<bool*>(apply + kApplyNoTemporal) = false;
				++game.noTemporal;
			}
		block.noTemporal = game.noTemporal;
		// The noise scroll, as the engine's generate steps it, but once per game update.
		if (block.renders) {
			const auto& density = DataOf(game.descriptor).density;
			const float step = Simulation::FrameSeconds() * density.size;
			const float scale = Global<float>(REL::RelocationID(513203, 390935));
			const float angle = Global<float>(REL::RelocationID(527660, 414577));
			std::uniform_real_distribution<float> unit(0.0f, 1.0f);
			const float r0 = unit(game.random), r1 = unit(game.random), r2 = unit(game.random);
			game.noiseOffset[1] += step * (std::cos(angle) * density.windSpeed * scale * r1);
			game.noiseOffset[2] += step * (r2 * density.fallingSpeed);
			game.noiseOffset[0] -= r0 * (std::sin(angle) * density.windSpeed * scale) * step;
		}
		block.noiseOffset = game.noiseOffset;
		a_builder.Set(block);
	}

	/** @brief The generate's constants, laid out as the engine's. a_counter is the VL counter before this render. */
	std::array<Float4, kGenerateRows> GenerateRows(const Block& a_block, const Snapshot::CameraView& a_camera, const VolumeSize& a_size, std::uint32_t a_counter)
	{
		std::array<Float4, kGenerateRows> rows{};
		const auto& data = DataOf(a_block.descriptor);
		const auto transpose = [&](std::size_t a_row, const std::array<float, 16>& a_m) {
			for (std::size_t r = 0; r < 4; ++r)
				rows[a_row + r] = { a_m[r], a_m[4 + r], a_m[8 + r], a_m[12 + r] };
		};
		transpose(0, a_camera.viewProj);
		transpose(4, Snapshot::FrameCamera::Inverse(a_camera.viewProj));
		const float n = a_camera.frustum.fNear, f = a_camera.frustum.fFar;
		const RE::NiPoint3& eye = a_camera.position;
		// The cascade ends are the light's +0x5a4.
		const auto* set = DCLF::Features::Shadows::Native::RenderSet();
		// Without this frame's cascades the splits stay 0, as without a sun.
		if (const auto* sun = set && set->sun.light && DCLF::Features::Shadows::Native::DrewSunMaps() ? &set->sun : nullptr) {
			const auto count = sun->maps;
			const auto split = [&](float a_end) { return (a_end * f - f * n) / ((f - n) * a_end); };
			rows[17][0] = split(sun->end[0]);
			rows[17][1] = split(sun->end[1]);
			// The engine indexes its own row: a third cascade reads the row's z, which nothing writes.
			rows[17][2] = count >= 1 && count <= 3 ? rows[17][count - 1] : 0.0f;
			rows[17][3] = static_cast<float>(count);
			const auto cascades = (std::min)({ count, 2u, static_cast<std::uint32_t>(sun->descriptors.size()) });
			for (std::uint32_t i = 0; i < cascades; ++i) {
				auto m = sun->descriptors[i].lightTransform;
				for (std::size_t j = 0; j < 4; ++j)
					m[12 + j] = ((m[12 + j] + eye.x * m[j]) + eye.y * m[4 + j]) + eye.z * m[8 + j];
				for (std::size_t r = 0; r < 3; ++r)
					rows[8 + i * 3 + r] = { m[r], m[4 + r], m[8 + r], m[12 + r] };
			}
		}
		rows[18][0] = a_block.cascadeFlag ? 1.0f : 0.0f;
		rows[19] = { a_block.sunDirection[0], a_block.sunDirection[1], a_block.sunDirection[2], 0.0f };
		rows[20] = { static_cast<float>(a_size.width), static_cast<float>(a_size.height), static_cast<float>(a_size.depth), 0.0f };
		rows[21] = { a_block.noiseOffset[0] + eye.x, a_block.noiseOffset[1] + eye.y, a_block.noiseOffset[2] + eye.z, 1.0f / data.density.size };
		rows[22] = { eye.x, eye.y, eye.z, static_cast<float>(a_counter & 7) };
		rows[23] = { data.phaseFunction.contribution, data.phaseFunction.scattering, data.density.contribution, 0.0f };
		return rows;
	}
}

struct VolumetricLightingPasses::Impl
{
	RenderGraph::Programs::Fixed<ComputeProgram> noise, generate, blurH, blurV;
	RenderGraph::Programs::Fixed<RasterProgram> apply;
	std::unique_ptr<GraphResources::Texture3D> noiseVolume;
	VolumeSize noiseSize;
	bool noiseDone = false;
	// The feature is off: no feature define, no other feature's input, the engine's volume size.
	bool vanilla = false;
	bool windows = false;  // the generate reads Interior Sun's window entry maps (INTERIOR_SUN_WINDOWS)
	RenderGraph::Frame::DeclaredTexture3D volume;
	RenderGraph::Frame::DeclaredClient client;
	RenderGraph::Frame::Observed<ID3D11ShaderResourceView*> noiseGradient{ "VolumetricLighting.NoiseGradient" };  // the sky's, of the last run's block
	std::optional<VLRun> run;
	RenderGraph::Frame::TemporalHistory history;  // the last run's blurred result, which the next apply blends with
	// The engine's counter (its descriptor's +0x88): the targets' parity and the generate's row 22 w. It counts the runs the graph took: a
	// skipped one leaves the last result and its parity.
	std::uint32_t counter = 0;
	bool drawn = false;  // the targets hold a run's result, and volumetric lighting has been on since
	std::optional<std::uint32_t> noTemporalSeen;
	Util::ReasonLog skipped{ fmt::format("{}: a frame has no volumetric lighting", kLogPrefix) };

	/** @brief The engine's sampler. Fatal when its table has none. The engine fills the table after Setup, so a client's make asks. */
	AnchorPasses::Bind Sampler(SamplerModes a_modes)
	{
		auto* sampler = Pipeline::EngineSamplerState(a_modes.address, a_modes.filter);
		if (!sampler)
			Fatal(fmt::format("the engine's sampler (address {}, filter {}) has no graph form", a_modes.address, a_modes.filter));
		D3D11_SAMPLER_DESC desc{};
		sampler->GetDesc(&desc);
		return AnchorPasses::Bind::Handle(ShaderBindings::CreateSamplerFromD3D11(desc).Index());
	}

	/**
	* @brief The volume's size for a revision's values, none while its location's VL is off. Without the feature the engine sets it from the
	* INI's quality when it makes its ImageSpace, after this setup, and again at a quality change (the console's command).
	*/
	VolumeSize VolumeSizeAt(const RenderGraph::Frame::Inputs& a_in) const
	{
		namespace Vars = RenderGraph::Frame::Vars;
		if (vanilla) {
			const auto engine = a_in.Get(Vars::VolumetricLightingSize());
			return { engine.width, engine.height, engine.depth };
		}
		const auto& feature = globals::features::volumetricLighting;
		const auto& s = feature.settings;
		const bool interior = a_in.Get(Vars::Interior());
		if (!(interior ? a_in.Get(s.InteriorEnabled) : a_in.Get(s.ExteriorEnabled)))
			return {};
		return SizeOf(interior ? feature.VolumeSizeFor(a_in.Get(s.InteriorQuality), a_in.Get(s.InteriorCustomSize)) :
								 feature.VolumeSizeFor(a_in.Get(s.ExteriorQuality), a_in.Get(s.ExteriorCustomSize)));
	}

	/** @brief The sky's noise gradient, null before a VL render has found it. The client and the volume exist from then on. */
	ID3D11ShaderResourceView* GradientAt(const RenderGraph::Frame::Inputs& a_in) const
	{
		const auto* seen = noiseGradient.Get(a_in);
		return seen ? *seen : nullptr;
	}

	void DeclareVolume()
	{
		using namespace RenderGraph::Frame;
		const auto& s = globals::features::volumetricLighting.settings;
		// Written by the generate and read by the apply in the same run, so a transient.
		volume = DeclareTexture3D(
			"VolumetricLighting::Volume",
			vanilla ? DependsOn(Vars::VolumetricLightingSize()) :
					  DependsOn(Vars::Interior(), s.ExteriorEnabled, s.ExteriorQuality, s.ExteriorCustomSize, s.InteriorEnabled, s.InteriorQuality,
						  s.InteriorCustomSize),
			[this](const Inputs& a_in) { return VolumeDesc(VolumeSizeAt(a_in)); }, GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient },
			ExistsWhen(DependsOn(noiseGradient.Var()), [this](const Inputs& a_in) { return GradientAt(a_in) != nullptr; }));
	}

	void DeclareClient()
	{
		using namespace RenderGraph::Frame;
		client = RenderGraph::Frame::DeclareClient<ID3D11ShaderResourceView*>(
			kClientId, DependsOn(noiseGradient.Var()),
			[this](const Inputs& a_in) {
				auto* gradient = GradientAt(a_in);
				return gradient ? std::optional(gradient) : std::nullopt;
			},
			[this](ID3D11ShaderResourceView* a_gradient, FrameAnchors::ClientDesc& a_client) { return MakeClient(a_gradient, a_client); });
	}

	bool MakeClient(ID3D11ShaderResourceView* a_gradient, FrameAnchors::ClientDesc& a_client)
	{
		const auto colour = [](std::uint32_t a_target) { return FrameAnchors::EngineTexture(FrameAnchors::Colour(a_target)); };
		const auto depthOf = [](DepthTarget a_target) { return FrameAnchors::EngineTexture(FrameAnchors::Depth(a_target)); };
		const FrameAnchors::Texture outputs[] = { colour(kVolumetricTarget), colour(kPreviousTarget) };
		const auto swap = colour(kSwapTarget), motionVectors = colour(RenderTarget::kMOTION_VECTOR);
		const auto depth = depthOf(DepthTarget::kMAIN), previousDepth = depthOf(DepthTarget::kMAIN_COPY);
		const auto shadowmap = depthOf(DepthTarget::kSHADOWMAPS_ESRAM), shadowmapVL = depthOf(DepthTarget::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM);
		if (!outputs[0] || !outputs[1] || !swap || !motionVectors || !depth || !previousDepth || !shadowmap || !shadowmapVL)
			Fatal("an engine target or depth could not be imported");
		winrt::com_ptr<ID3D11Resource> resource;
		a_gradient->GetResource(resource.put());
		const auto texture = resource.try_as<ID3D11Texture2D>();
		const FrameAnchors::Texture gradient = texture ? FrameAnchors::ImportTexture("cs.d3d11.volumetric-lighting.noise-gradient", { .texture = texture.get(), .srv = a_gradient, .immutable = true }) : nullptr;
		if (!gradient)
			Fatal("the sky's noise gradient texture could not be imported");

		using AnchorPasses::Bind;
		using AnchorPasses::Dispatch;
		AnchorPasses::Builder passes(kAnchor, kClientId);
		// Set only while Draw taps the client.
		const auto frame = passes.EachRun([this] { return run; });
		// Each list is its shader's resource list.
		passes.Add(Dispatch{ .name = "noise", .program = noise.Get(), .bindings = { Bind::Uav(*noiseVolume), Bind::Latch<PerlinNoiseConstants>() }, .prepare = [this](AnchorPasses::Run<PerlinNoiseConstants>& a_run) {
								if (noiseDone)
									return;
								a_run.Dispatch({ { static_cast<float>(noiseSize.width), static_cast<float>(noiseSize.height), static_cast<float>(noiseSize.depth), 0.0f } },
									{ noiseSize.width >> 5, noiseSize.height >> 5, noiseSize.depth });
								a_run.AfterSubmit([this] {
									// The fill is its only write. From now on ORG may move the volume (ReadOnly).
									if (!std::exchange(noiseDone, true))
										::RenderGraph::Relocation::Seal(noiseVolume->Graph());
								});
							} });
		// The maps are born neutral, and the shader tests each feature's switch in the shared constants. The clouds write theirs after the
		// generate, so it reads last frame's.
		const auto when = [this](const Feature& a_feature, std::string_view a_id) { return !vanilla && a_feature.loaded ? Bind::Published(a_id) : Bind::Unused(); };
		namespace features = globals::features;
		std::vector<Bind> generateBindings{
			Bind::Shared(),
			Sampler(kClampPoint),
			Sampler(kClampLinear),
			Sampler(kNoiseModes),
			Bind::SrvArray(shadowmap),
			Bind::SrvArray(shadowmapVL),
			Bind::Srv(*noiseVolume),
			Bind::Uav(*volume),
			Bind::Latch<VolumetricLightingGenerateConstants>(),
			when(features::terrainShadows, TerrainShadowsPasses::kShadowHeightId),
			when(features::cloudShadows, CloudShadowsPasses::kOcclusionId),
			when(features::physicalSky, VolumetricCloudsPasses::kShadowVolumeId),
			when(features::physicalSky, VolumetricCloudsPasses::kCloudShadowMeanId),
		};
		// The entry maps are one texel outside an interior with mapped windows, which reads as none.
		if (windows)
			for (const auto id : WindowEntries::kEntryIds)
				generateBindings.push_back(Bind::Published(id));
		passes.Add(Dispatch{ .name = "generate", .program = generate.Get(), .bindings = std::move(generateBindings), .prepare = [this, frame](AnchorPasses::Run<VolumetricLightingGenerateConstants>& a_run) {
								// 32x32 threads a group, each walking its whole column of slices and accumulating it.
								a_run.Dispatch(frame->generate, { frame->size.width >> 5, frame->size.height >> 5 });
								a_run.AfterSubmit([this, key = frame->history] { history.Written(key); });
							} });
		// The apply, then the blurs, so each frame's three steps are adjacent.
		for (std::uint32_t o = 0; o < 2; ++o) {
			const auto& output = outputs[o];
			const auto& previous = outputs[1 - o];
			const auto linear = Sampler(kClampLinear);
			// The whole target, of the version each preparation binds. The shader keeps the engine's dynamic-resolution part.
			passes.Add(AnchorPasses::Draw{
				.name = fmt::format("apply.{}", o),
				.program = apply.Get(),
				.bindings = {
					Bind::Shared(),
					Bind::Srv(depth),
					Bind::Srv(previous),
					Bind::Srv(*volume),
					Bind::Srv(gradient),
					Bind::Srv(motionVectors),
					Bind::Srv(previousDepth),
					linear,
					linear,
					linear,
					Sampler(kWrapPoint),
					linear,
					linear,
					Bind::Latch<VolumetricLightingApplyConstants>(),
				},
				.target = output,
				.prepare = [frame, o](AnchorPasses::DrawRun<VolumetricLightingApplyConstants>& a_run) {
					if (frame->output == o)
						a_run.Draw(frame->apply);
				},
			});
			// One group per row or column, each covering kBlurGroup - 2 * kBlurWindow pixels.
			constexpr std::uint32_t span = kBlurGroup - 2 * kBlurWindow;
			const auto blur = Bind::Latch<VolumetricLightingBlurConstants>();
			passes.Add(Dispatch{ .name = fmt::format("blur-h.{}", o),
				.program = blurH.Get(),
				.bindings = { Bind::Shared(), Bind::Srv(output), Bind::Srv(depth), Bind::Uav(swap), blur },
				.prepare = [frame, o](AnchorPasses::Run<VolumetricLightingBlurConstants>& a_run) {
					const auto& area = frame->blur.screenSize;
					if (frame->output == o)
						a_run.Dispatch(frame->blur, { Util::DivideRoundUp(static_cast<std::uint32_t>(area.x), span), static_cast<std::uint32_t>(area.y) });
				} });
			passes.Add(Dispatch{ .name = fmt::format("blur-v.{}", o),
				.program = blurV.Get(),
				.bindings = { Bind::Shared(), Bind::Srv(swap), Bind::Srv(depth), Bind::Uav(previous), blur },
				.prepare = [frame, o](AnchorPasses::Run<VolumetricLightingBlurConstants>& a_run) {
					const auto& area = frame->blur.screenSize;
					if (frame->output == o)
						a_run.Dispatch(frame->blur, { static_cast<std::uint32_t>(area.x), Util::DivideRoundUp(static_cast<std::uint32_t>(area.y), span) });
				} });
		}
		// The main depth goes into kMAIN_COPY, which next frame's apply reads at t6.
		passes.Add(AnchorPasses::Copy{ .name = "depth-copy", .source = depth, .target = previousDepth, .prepare = [](AnchorPasses::CopyRun& a_run) { a_run.Copy(); } });
		passes.Finish(a_client);
		return true;
	}

	Result Run()
	{
		const auto* block = Snapshot::CurrentBlock<Block>();
		const auto size = VolumeSizeAt(RenderGraph::Frame::Revision::Adopted().Values());
		// The adopted settings can have no volume already while the snapshot still has volumetric lighting on.
		if (!block || !block->renders || !size) {
			drawn = false;
			return {};
		}
		noiseGradient.Observe(block->noiseGradient);
		// A request for no temporal blend applies to the first render after it.
		const bool noTemporal = noTemporalSeen && *noTemporalSeen != block->noTemporal;
		noTemporalSeen = block->noTemporal;
		if (client.MayRun())
			Draw(*block, size, noTemporal ? 0.0f : block->temporal);
		else
			skipped.Report("the client is not registered yet (the first revision after a VL render found the sky's noise gradient registers it)");
		// RenderPostProcess: ~counter & 1 is the target it reads.
		return { .drawn = drawn, .parity = ~counter & 1u };
	}

	void Draw(const Block& a_block, const VolumeSize& a_size, float a_temporal)
	{
		// The volume follows the drawn view.
		const auto& camera = Snapshot::FrameCamera::View();
		if (!camera.valid)
			Fatal("a world frame's snapshot has no main camera");
		const auto& settings = DataOf(a_block.descriptor);
		const float rangeFactor = settings.samplingRepartition.rangeFactor;
		// The apply writes the target the counter's parity names once the run counts.
		VLRun next{ .output = (counter + 1) & 1u, .size = a_size };
		next.blur = BlurArea();
		// The apply blends with the last render's result at the last render's camera, so only a run without a gap or a cut has a history.
		next.history = { static_cast<std::uint32_t>(next.blur.screenSize.x), static_cast<std::uint32_t>(next.blur.screenSize.y) };
		next.apply.IntensityTemporal = float4{ settings.intensity / static_cast<float>(a_size.depth), history.Valid(next.history) ? a_temporal : 0.0f, 0.0f, 0.0f };
		next.apply.Repartition = float4{ rangeFactor, 0.0f, 0.0f, 0.0f };
		const auto rows = GenerateRows(a_block, camera, a_size, counter);
		static_assert(sizeof(next.generate) == sizeof(rows) + sizeof(float4));
		std::memcpy(next.generate.Rows, rows.data(), sizeof(rows));
		next.generate.Rows[kGenerateRows] = float4{ rangeFactor != 0.0f ? 1.0f / rangeFactor : 0.0f, 0.0f, 0.0f, 0.0f };
		run = next;
		const auto result = FrameAnchors::Tap(kClientId);
		run.reset();
		if (!result)
			skipped.Report("the anchor's run did not submit", fmt::format("status {}", static_cast<std::uint32_t>(result.status)));
		else if (!result.committed)
			skipped.Report("the frame's graph does not hold the client yet (until the revision that registered it is adopted)");
		else {
			++counter;
			drawn = true;
		}
	}
};

VolumetricLightingPasses::VolumetricLightingPasses() = default;
VolumetricLightingPasses::~VolumetricLightingPasses() = default;

void VolumetricLightingPasses::Install()
{
	Snapshot::RegisterCapture(&CaptureBlock);
	logger::info("{}: its capture is installed", kLogPrefix);
}

void VolumetricLightingPasses::Setup()
try {
	if (!BeginSetup())
		return;
	auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
	if (!renderer)
		Fatal("there is no renderer");
	auto made = std::make_unique<Impl>();
	const auto& targets = renderer->GetRuntimeData().renderTargets;
	const auto formatOf = [&](std::uint32_t a_target) {
		D3D11_RENDER_TARGET_VIEW_DESC view{};
		if (!targets[a_target].RTV)
			return rhi::Format::Unknown;
		REX::W32::AsReal(targets[a_target].RTV)->GetDesc(&view);
		return rhi::helpers::ToRHI(view.Format);
	};
	const auto outputFormat = formatOf(kVolumetricTarget);
	if (outputFormat == rhi::Format::Unknown || outputFormat != formatOf(kPreviousTarget))
		Fatal("the VL targets have no render target view, or two formats");

	made->vanilla = !globals::features::volumetricLighting.loaded;
	made->windows = !made->vanilla && globals::features::interiorSun.HasShaderDefine(RE::BSShader::Type::ImageSpace) && globals::features::interiorSun.loaded;
	std::vector<std::pair<std::wstring, std::wstring>> defines;
	if (!made->vanilla)
		defines.emplace_back(RenderGraph::CommonDefines::kImageSpaceFeatures, L"");
	auto computeDefines = defines;
	computeDefines.emplace_back(L"CSHADER", L"");
	const auto compute = [&](const char* a_source, std::uint32_t a_words) {
		return RenderGraph::Programs::Queue("VolumetricLighting",
			ComputeProgram::Desc{ .source = a_source, .constantWords = a_words, .defines = computeDefines });
	};
	made->noise = compute("ISPerlinNoiseCS.hlsl", 3);
	made->generate = compute("ISVolumetricLightingAccumulateCS.hlsl", SharedConstants::kWords + 13 + (made->windows ? WindowEntries::kCascades : 0));
	computeDefines.emplace_back(L"WINDOW", std::to_wstring(VolumetricLighting::BlurWindow));
	made->blurV = compute("ISVolumetricLightingBlurCS.hlsl", SharedConstants::kWords + 5);
	computeDefines.emplace_back(L"HORIZONTAL", L"");
	made->blurH = compute("ISVolumetricLightingBlurCS.hlsl", SharedConstants::kWords + 5);
	RasterProgram::Desc apply{};
	apply.pixelSource = "ISApplyVolumetricLighting.hlsl";
	// An FXC-era source.
	apply.languageVersion = L"2018";
	apply.constantWords = SharedConstants::kWords + 14;
	apply.defines = defines;
	apply.targets = { { .format = outputFormat } };
	made->apply = RenderGraph::Programs::Queue("VolumetricLighting", std::move(apply));

	// As the engine makes its own (AE 107023), filled once by ISPerlinNoiseCS.
	made->noiseSize = NoiseSize();
	if (!made->noiseSize)
		Fatal("the noise volume's INI size (iVolumetricLightingNoiseTexture*:Display) is not readable");
	CD3D11_TEXTURE3D_DESC noise(DXGI_FORMAT_R8_UNORM, made->noiseSize.width, made->noiseSize.height, made->noiseSize.depth, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
	made->noiseVolume = std::make_unique<GraphResources::Texture3D>(noise, "VolumetricLighting::Noise", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });

	// Before the client, whose key reads it.
	made->DeclareVolume();
	made->DeclareClient();
	impl = std::move(made);
	logger::info("{}: on{}; noise volume {}x{}x{}; the volume and the client follow the frame revisions", kLogPrefix,
		impl->vanilla ? ", the feature off: the engine's volumetric lighting" : "", impl->noiseSize.width, impl->noiseSize.height,
		impl->noiseSize.depth);
} catch (const std::exception& e) {
	Fatal(std::format("its setup threw ({})", e.what()));
}

std::array<float, 3> VolumetricLightingPasses::NativeColour()
{
	// AE 107017: the sun shadow light's diffuse blended toward the descriptor's colour by its blend factor, in Linear Lighting's
	// working space.
	const auto* block = Snapshot::CurrentBlock<Block>();
	if (!block)
		return {};
	const auto& data = DataOf(block->descriptor);
	auto sun = block->sunDiffuse;
	const float blend = data.customColor.contribution;
	std::array<float, 3> custom{ data.color.red, data.color.green, data.color.blue };
	if (block->sunWorking) {
		// Physical Sky's sun is in the working space already. With Linear Lighting its diffuse is the sunlight's illuminance, and without
		// it the light a white surface reflects, which is the illuminance over pi. The shafts take the second, so that they and the
		// sunlit surfaces keep their proportion at any illuminance. The weather's colour is made for a sun near 1, so it is scaled by
		// the sun's luminance.
		const float toReflected = block->linearLighting ? 1.0f / RE::NI_PI : 1.0f;
		sun = { sun[0] * toReflected, sun[1] * toReflected, sun[2] * toReflected };
		// The luminance weights of ACEScg (AP1) or Rec. 709.
		const float luminance = block->acescg ? 0.2722287f * sun[0] + 0.6740818f * sun[1] + 0.0536895f * sun[2] :
		                                        0.2126f * sun[0] + 0.7152f * sun[1] + 0.0722f * sun[2];
		if (block->linearLighting)
			LinearLighting::SRGBToWorking(custom.data(), block->acescg);
		custom = { custom[0] * luminance, custom[1] * luminance, custom[2] * luminance };
	}
	std::array<float, 3> colour{ (custom[0] - sun[0]) * blend + sun[0], (custom[1] - sun[1]) * blend + sun[1], (custom[2] - sun[2]) * blend + sun[2] };
	// An engine sun and the weather's colour blend in game units.
	if (!block->sunWorking && block->linearLighting)
		LinearLighting::SRGBToWorking(colour.data(), block->acescg);
	return colour;
}

VolumetricLightingPasses::Result VolumetricLightingPasses::Run()
{
	return impl ? impl->Run() : Result{};
}
