#include "ORGVolumetricLighting.h"
#include "Snapshot/EngineReads.h"

#include <winrt/base.h>

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Feature.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/WindowEntries.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/ORGCloudShadows.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/InteriorSun.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "Features/SkySync.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainShadows/ORGTerrainShadows.h"
#include "Features/VolumetricLighting.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/ComputeProgram.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/Relocation/Holders.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Simulation/Step.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/Logging.h"
#include "Utils/NativeHooks.h"
#include "Utils/Switches.h"

#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/LatchBlock.h>
#include <Resources/ExternalTextureResource.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <ranges>
#include <span>
#include <string>
#include <vector>

namespace
{
	using Anchor = FrameAnchors::Anchor;
	using RenderTarget = RE::RENDER_TARGETS::RENDER_TARGET;
	using DepthTarget = RE::RENDER_TARGETS_DEPTHSTENCIL::RENDER_TARGET_DEPTHSTENCIL;
	namespace AnchorPasses = RenderGraph::AnchorPasses;
	namespace Pipeline = RenderGraph::Engine::Pipeline;

	constexpr const char* kClientId = "cs.volumetric-lighting";
	constexpr Anchor kAnchor = Anchor::VolumetricLighting;
	constexpr const char* kLogPrefix = "[ORG] Volumetric Lighting";
	// The size SetComputeShaderConstants uses for the density generation's PerTechnique block.
	constexpr std::size_t kGenerateBytes = 0x180;
	constexpr std::uint32_t kGenerateRows = static_cast<std::uint32_t>(kGenerateBytes / 16);

	// The apply writes one of the first two and reads the other, swapping by frame. The blurs go through the copy and end in the one the apply read.
	constexpr std::uint32_t kVolumetricTarget = RenderTarget::kIMAGESPACE_VOLUMETRIC_LIGHTING;
	constexpr std::uint32_t kPreviousTarget = RenderTarget::kIMAGESPACE_VOLUMETRIC_LIGHTING_PREVIOUS;
	constexpr std::uint32_t kSwapTarget = RenderTarget::kIMAGESPACE_VOLUMETRIC_LIGHTING_COPY;
	/** @brief Output 0 is kIMAGESPACE_VOLUMETRIC_LIGHTING. The apply reads the other one. */
	constexpr std::uint32_t OutputOf(std::uint32_t a_output) { return a_output == 0 ? kVolumetricTarget : kPreviousTarget; }
	constexpr std::uint32_t PreviousOf(std::uint32_t a_output) { return a_output == 0 ? kPreviousTarget : kVolumetricTarget; }

	// Gate entries: noise, generate, raymarch, the apply into either output, the blurs by output, then the depth copy.
	constexpr std::uint32_t kNoiseEntry = 0;
	constexpr std::uint32_t kGenerateEntry = 1;
	constexpr std::uint32_t kRaymarchEntry = 2;
	constexpr std::uint32_t ApplyEntry(std::uint32_t a_output) { return 3 + a_output; }
	constexpr std::uint32_t BlurHEntry(std::uint32_t a_output) { return 5 + a_output; }
	constexpr std::uint32_t BlurVEntry(std::uint32_t a_output) { return 7 + a_output; }
	constexpr std::uint32_t kDepthCopyEntry = 9;
	constexpr std::uint32_t kGateEntries = kDepthCopyEntry + 1;

	using Float4 = std::array<float, 4>;

	// One run's values in the latch, one per shader's LATCH entry.
	struct LatchData
	{
		Float4 noise;                                    // the noise volume's size
		Float4 raymarch;                                 // the volume's size. StepIndex is never read.
		std::array<std::int32_t, 4> blur;
		Float4 applyIntensityTemporal;                   // g_IntensityX_TemporalY
		Float4 applyRepartition;                         // x is the repartition exponent
		std::array<Float4, kGenerateRows + 1> generate;  // the engine's block, then x is the inverse exponent
	};
	static_assert(offsetof(LatchData, applyIntensityTemporal) % 16 == 0 && offsetof(LatchData, generate) % 16 == 0 && sizeof(LatchData) % 16 == 0);

	// Push blocks in each resource list's order.
	using ShaderBindings::Handle;
	struct NoiseBlock
	{
		Handle output;
		ShaderBindings::Latch constants;
	};
	struct GenerateBlock
	{
		SharedConstants::Handles shared;
		Handle shadowmapSampler, shadowmapVLSampler, noiseSampler;
		Handle shadowmap, shadowmapVL, noise;
		Handle density;
		ShaderBindings::Latch constants;
		Handle shadowHeights, cloudShadows;
		Handle cloudShadowVolume, cloudShadowMean;
	};
	/** @brief The generate's block with INTERIOR_SUN_WINDOWS, which adds Interior Sun's window entry maps. */
	struct WindowGenerateBlock
	{
		GenerateBlock generate;
		Handle windowEntries[DCLF::Integrations::InteriorSun::WindowEntries::kCascades];
	};
	struct RaymarchBlock
	{
		Handle density;
		ShaderBindings::Latch constants;
	};
	struct BlurBlock
	{
		SharedConstants::Handles shared;
		Handle input, depth, output;
		ShaderBindings::Latch constants;
	};
	struct ApplyBlock
	{
		SharedConstants::Handles shared;
		Handle depth, previous, volume, noiseGradient, motionVectors, previousDepth;
		Handle depthSampler, previousSampler, volumeSampler, noiseGradientSampler, motionVectorsSampler, previousDepthSampler;
		ShaderBindings::Latch constants;
	};
	static_assert(sizeof(NoiseBlock) == 12 && sizeof(GenerateBlock) == 68 && sizeof(WindowGenerateBlock) == 80 && sizeof(RaymarchBlock) == 12 && sizeof(BlurBlock) == 36 && sizeof(ApplyBlock) == 72);

	/** @brief An engine sampler by its shadow state address and filter modes. */
	struct SamplerModes
	{
		std::uint32_t address = 0, filter = 0;
		auto operator<=>(const SamplerModes&) const = default;
	};
	// From the VL render (SE 100307) and the apply (SE 100475). The noise gradient is wrap point, the rest of the apply clamp linear.
	constexpr SamplerModes kClampPoint{ 0, 0 }, kClampLinear{ 0, 1 }, kNoiseModes{ 5, 1 }, kWrapPoint{ 3, 0 };

	/** @brief In texels, from the VL descriptor's +0x30, +0x34, +0x38. */
	struct VolumeSize
	{
		std::uint32_t width = 0, height = 0, depth = 0;
		auto operator<=>(const VolumeSize&) const = default;
		explicit operator bool() const { return width >= 32 && height >= 32 && depth > 0; }
	};

	/** @brief The density volume's description. The engine's accumulation volume format (AE 0x1414c5fa0). */
	D3D11_TEXTURE3D_DESC VolumeDesc(const VolumeSize& a_size)
	{
		D3D11_TEXTURE3D_DESC desc{};
		desc.Width = (std::max)(a_size.width, 1u);
		desc.Height = (std::max)(a_size.height, 1u);
		desc.Depth = (std::max)(a_size.depth, 1u);
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_R16_FLOAT;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		return desc;
	}

	VolumeSize SizeOf(const VolumetricLighting::TextureSize& a_size)
	{
		return { static_cast<std::uint32_t>((std::max)(a_size.Width, 0)), static_cast<std::uint32_t>((std::max)(a_size.Height, 0)),
			static_cast<std::uint32_t>((std::max)(a_size.Depth, 0)) };
	}

	// ---- The engine's data ----

	/** @brief The VL descriptor (SE 100297, AE 107014). +0x00 intensity, +0x2C repartition range factor, +0x30 to +0x38 volume size. */
	const std::byte* Descriptor()
	{
		static REL::Relocation<const std::byte* (*)()> descriptor{ REL::RelocationID(100297, 107014) };
		return descriptor();
	}

	template <class T>
	T DescriptorField(std::size_t a_offset)
	{
		T value{};
		std::memcpy(&value, Descriptor() + a_offset, sizeof(T));
		return value;
	}

	VolumeSize DescriptorSize()
	{
		return { DescriptorField<std::uint32_t>(0x30), DescriptorField<std::uint32_t>(0x34), DescriptorField<std::uint32_t>(0x38) };
	}

	/** @brief SE 100298, AE 107015. The weather's value while it has one, else 0. */
	float TemporalFactor()
	{
		static REL::Relocation<float (*)()> temporal{ REL::RelocationID(100298, 107015) };
		return temporal();
	}

	/** @brief As the VL render's helper wrote it (SE 527948, AE 414886). */
	const std::byte* GenerateConstants()
	{
		return reinterpret_cast<const std::byte*>(REL::RelocationID(527948, 414886).address());
	}

	/** @brief The noise gradient the apply binds at t4 (SE 100475, AE 107193), the same one the sky binds. Null before it loads. */
	ID3D11ShaderResourceView* NoiseGradientView()
	{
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
			auto* iniSettings = CS_ENGINE_READ(Ini, RecordTime, globals::game::iniSettingCollection);
			RE::Setting* found = iniSettings ? iniSettings->GetSetting(a_name) : nullptr;
			if (!found)
				if (auto* iniPrefSettings = CS_ENGINE_READ(Ini, RecordTime, globals::game::iniPrefSettingCollection))
					found = iniPrefSettings->GetSetting(a_name);
			return found ? static_cast<std::uint32_t>((std::max)(found->GetInteger(), 0)) : 0u;
		};
		return { setting("iVolumetricLightingNoiseTextureWidth:Display"), setting("iVolumetricLightingNoiseTextureHeight:Display"),
			setting("iVolumetricLightingNoiseTextureDepth:Display") };
	}

	/** @brief Off means the client draws the engine's own volumetric lighting. */
	bool FeatureOn()
	{
		return globals::features::volumetricLighting.loaded;
	}

	/** @brief In graph mode, with the feature on or off: the post stage holds the anchor, and the engine's VL has no D3D11 path inside a stage. */
	bool Wanted()
	{
		return ORGVolumetricLighting::On();
	}

	/** @brief The render size and its last pixel. A per-frame constant, never a declaration. */
	std::array<std::int32_t, 4> BlurArea()
	{
		const float2 size = Util::RenderSize();
		const auto x = (std::max)(1, static_cast<std::int32_t>(size.x));
		const auto y = (std::max)(1, static_cast<std::int32_t>(size.y));
		return { x, y, x - 1, y - 1 };
	}

	// TG_DIM and WINDOW of ISVolumetricLightingBlurHCS/VCS.
	constexpr std::uint32_t kBlurGroup = 256;
	constexpr std::uint32_t kBlurWindow = 12;

	/** @brief As ShaderCache's GetImagespaceShaderDefines gives the D3D11 build. */
	std::vector<std::pair<std::string, std::string>> FeatureDefines()
	{
		std::vector<std::pair<std::string, std::string>> defines;
		for (auto* feature : Feature::GetFeatureList()) {
			if (!feature->loaded || !feature->HasShaderDefine(RE::BSShader::Type::ImageSpace))
				continue;
			defines.emplace_back(std::string(feature->GetShaderDefineName()), "");
			for (const auto& [name, value] : feature->GetShaderDefineOptions())
				defines.emplace_back(std::string(name), std::string(value));
		}
		return defines;
	}

	// ---- State ----

	/** @brief Made once at Setup and shared by every registration. */
	struct VLFixed
	{
		// Queued at Setup.
		RenderGraph::Programs::Fixed<ComputeProgram> noise, generate, raymarch, blurH, blurV;
		RenderGraph::Programs::Fixed<RasterProgram> apply;
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<RenderGraph::RunGate> gate;
		std::unique_ptr<GraphResources::Texture3D> noiseVolume;
		VolumeSize noiseSize;
		rhi::Format outputFormat = rhi::Format::Unknown;
		// The feature is off, so it is the engine's own VL: no feature define, no Terrain or Cloud Shadows input, the engine's volume size.
		bool vanilla = false;
		bool windows = false;  // the generate reads Interior Sun's window entry maps (INTERIOR_SUN_WINDOWS)
		// Taken at a graph build, because the engine fills its table after CS's Setup.
		std::map<SamplerModes, org::OwnedDescriptorBinding> samplers;
		// The null descriptor, which the generate reads for the clouds' shadow volume and mean while they are not on the graph.
		DCLF::GpuTextures::Binding null;
	};

	/**
	* @brief What a registration reads that is not a variable yet: the sky's noise gradient, the published ids of Terrain and
	* Cloud Shadows, and whether Physical Sky's clouds wrote their shadow volume. The VL render finds them. A change invalidates
	* the client's key, and the next revision registers it again.
	*/
	struct VLInputs
	{
		ID3D11ShaderResourceView* noiseGradient = nullptr;
		std::string shadowHeights, cloudShadows;  // published ids, empty for none
		bool clouds = false;                      // the clouds' shadow volume and its mean, by id
		bool windows = false;                     // Interior Sun's window entry maps, by id
		friend bool operator==(const VLInputs&, const VLInputs&) = default;
	};

	/** @brief The client's key: the inputs the VL render found and the density volume's extent. */
	struct VLKey
	{
		VLInputs inputs;
		RenderGraph::Frame::DeclaredTransient3D::Extent extent{};
		friend bool operator==(const VLKey&, const VLKey&) = default;
	};

	/** @brief One registration of the client. Immutable once made, but for the passes its builds made. */
	struct VLRegistration
	{
		FrameAnchors::Texture targets[3];
		FrameAnchors::Texture motionVectors, depth, previousDepth, shadowmap, shadowmapVL, noiseGradient;
		std::string shadowHeights, cloudShadows;
		bool clouds = false;
		bool windows = false;
		// The density volume, a transient of this registration: the generate writes it and the raymarch and the apply read it
		// in the same run, so its builds alias it.
		std::shared_ptr<GraphResources::Texture3D> volume;
		VolumeSize size;
		// Written at its builds. A published input not declarable yet leaves the generate out.
		mutable std::array<std::atomic<bool>, kGateEntries> passMade{};
	};

	/** @brief Held until the blur's call runs it. */
	struct VLPending
	{
		bool generate = false;
		VolumeSize size;
		std::array<Float4, kGenerateRows + 1> generateConstants{};
		float rangeFactor = 1.0f;
		std::optional<std::uint32_t> output;
		float intensity = 0.0f, temporal = 0.0f;
	};

	struct VLRun
	{
		std::uint32_t output = 0;
		VolumeSize size;
		bool noise = false;
		LatchData data{};
		std::array<std::uint32_t, 2> blurHGroups{}, blurVGroups{};
		// The commit of the build this run executes opened the gates.
		bool opened = false;
	};

	// ---- Native: the VL render from the snapshot ----

	using Block = ORGVolumetricLighting::Block;

	template <class T>
	T& Global(std::uint64_t a_se, std::uint64_t a_ae)
	{
		return *reinterpret_cast<T*>(REL::RelocationID(a_se, a_ae).address());
	}

	template <class T>
	T At(std::uintptr_t a_base, std::size_t a_offset)
	{
		T value{};
		std::memcpy(&value, reinterpret_cast<const void*>(a_base + a_offset), sizeof(T));
		return value;
	}

	// The sun shadow light: State::shadowSceneNode[0] +0x210, its NiLight at +0x48.
	std::uintptr_t SunShadowLight()
	{
		const auto node = Global<std::uintptr_t>(513211, 390951);
		return node ? At<std::uintptr_t>(node, 0x210) : 0;
	}

	/** @brief Game-side state the block carries from update to update. Game thread. */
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

	/** @brief Render-side state: the VL counter the engine kept at the descriptor's +0x88 (the targets' parity, the generate's row 22 w). */
	struct RenderState
	{
		std::uint32_t counter = 0;
		std::uint32_t noTemporalSeen = 0;
		bool noTemporalRead = false;
	};

	RenderState& Rendered()
	{
		static RenderState state;
		return state;
	}

	/** @brief The capture (game thread): what the VL render (AE 107023, SE 100306 and its parts) reads of game data, and its noise step. */
	void CaptureBlock(Snapshot::Builder& a_builder)
	{
		auto& game = Game();
		Block block;
		// The engine's VL switch, or with the feature on CS's own: native never gives the engine its settings (EarlyPrepass).
		block.enabled = Global<bool>(527940, 414913);
		if (auto& feature = globals::features::volumetricLighting; feature.loaded) {
			const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
			const auto* cell = tes ? tes->interiorCell : nullptr;
			block.enabled = feature.NativeEnabled(cell != nullptr, cell && InteriorSun::CellHasSun(cell));
		}
		// The VL render's test: off while DrawWorld +0x51 and an INI switch are both set, or while 415052 is set.
		static REL::Relocation<const std::uint8_t* (*)()> drawWorld{ REL::RelocationID(100403, 107121) };
		const auto* world = drawWorld();
		block.active = !((world && world[0x51] && Global<bool>(513414, 391215)) || Global<bool>(528107, 415052));
		if (!std::exchange(game.descriptorRead, true))
			std::memcpy(game.descriptor.data(), Descriptor(), sizeof(game.descriptor));
		const bool renders = block.enabled && block.active;
		// The VL render copies the weather's render data into its descriptor while the copy switch is on.
		if (renders && Global<bool>(527941, 414914))
			std::memcpy(game.descriptor.data(), &Global<float>(527717, 414627), sizeof(game.descriptor));
		block.descriptor = game.descriptor;
		if (const auto sun = SunShadowLight()) {
			const auto light = At<std::uintptr_t>(sun, 0x48);
			const float x = At<float>(light, 0x7c), y = At<float>(light, 0x88), z = At<float>(light, 0x94);
			const float length = std::sqrt(y * y + x * x + z * z);
			if (length > 1.0e-6f) {
				const float inverse = 1.0f / length;
				block.sunDirection = { inverse * x, inverse * y, inverse * z };
			}
			// The colour VL blends from, in the units its blend expects. With Physical Sky's light override on, Sky Sync puts the
			// procedural sun or moon in the light's diffuse, in the working space at Physical Sky's scale (its sun colour setting, often
			// near 100), after Sky::Update set the weather's colour. That light follows the sun and moon swap, the horizon dim and the
			// shadow caster VL samples, and its sunset hue comes from the transmittance the composite multiplies in. Divided by the
			// luminance of Physical Sky's full sun it is 1 at noon, as the engine's sun is, and keeps its relative change over the day
			// and night. Without the override the engine's own colour of this update is the light's diffuse.
			auto& linear = globals::features::linearLighting;
			const auto* niLight = reinterpret_cast<const RE::NiLight*>(light);
			const auto& diffuse = niLight->GetLightRuntimeData().diffuse;
			block.sunWorking = false;
			block.sunDiffuse = { diffuse.red, diffuse.green, diffuse.blue };
			if (linear.IsSunlightOverridden(niLight)) {
				// The working space's luminance weights: ACEScg's (AP1) or Rec. 709's.
				const bool ap1 = linear.IsACEScgActive();
				const auto luminance = [ap1](const RE::NiColor& a_c) {
					return ap1 ? 0.2722287f * a_c.red + 0.6740818f * a_c.green + 0.0536895f * a_c.blue :
					             0.2126f * a_c.red + 0.7152f * a_c.green + 0.0722f * a_c.blue;
				};
				const auto colors = globals::features::skySync.WorkingLightColors();
				if (const float full = colors ? luminance((*colors)[0]) : 0.0f; full > 1.0e-6f) {
					block.sunWorking = true;
					block.sunDiffuse = { diffuse.red / full, diffuse.green / full, diffuse.blue / full };
				} else {
					// An override without Physical Sky's colours: the engine's colour, which SetSunlightColor kept.
					const auto engine = linear.EngineLightColor(niLight);
					block.sunDiffuse = { engine.red, engine.green, engine.blue };
				}
			}
		}
		// The composite's colour is a game colour. With Linear Lighting on, the D3D11 composite's render hook
		// (ImageSpaceColorManagement) turns it into the working space; NativeColour does the same from these.
		auto& linear = globals::features::linearLighting;
		block.linearLighting = linear.loaded && linear.IsLinearLightingActive();
		block.acescg = block.linearLighting && linear.IsACEScgActive();
		block.cascadeFlag = Global<std::int32_t>(513334, 391108) == 1;
		block.temporal = TemporalFactor();
		// The apply effect's no-temporal request (+0x9): the apply consumed it when it ran; native takes it here.
		if (const auto manager = Global<std::uintptr_t>(527731, 414660); renders && manager)
			if (const auto apply = At<std::uintptr_t>(manager, 0x170); apply && At<bool>(apply, 0x9)) {
				*reinterpret_cast<bool*>(apply + 0x9) = false;
				++game.noTemporal;
			}
		block.noTemporal = game.noTemporal;
		// The noise scroll (AE 0x1414c57a0's tail): the wind's direction scaled by the density settings and a random factor per axis, by
		// the frame's delta. Once per game update, where the engine stepped once per VL render.
		if (renders) {
			const auto& d = game.descriptor;
			const float step = Simulation::FrameSeconds() * d[6];
			const float scale = Global<float>(513203, 390935);
			const float angle = Global<float>(527660, 414577);
			std::uniform_real_distribution<float> unit(0.0f, 1.0f);
			const float r0 = unit(game.random), r1 = unit(game.random), r2 = unit(game.random);
			game.noiseOffset[1] += step * (std::cos(angle) * d[7] * scale * r1);
			game.noiseOffset[2] += step * (r2 * d[8]);
			game.noiseOffset[0] -= r0 * (std::sin(angle) * d[7] * scale) * step;
		}
		block.noiseOffset = game.noiseOffset;
		a_builder.Set(block);
	}

	/**
	* @brief The generate's constants (AE 0x1414c57a0, SE 0x1412dc510) from the block and CS's frame: the main camera's view-projection
	* and its inverse, the sun's cascades as the shadow pass left them, the splits, the sun direction, the volume size, the noise scroll
	* and the eye, the density settings. a_counter is the VL counter before this render.
	*/
	std::array<Float4, kGenerateRows> GenerateRows(const Block& a_block, const Snapshot::CameraView& a_camera, const VolumeSize& a_size, std::uint32_t a_counter)
	{
		std::array<Float4, kGenerateRows> rows{};
		const auto& d = a_block.descriptor;
		const auto transpose = [&](std::size_t a_row, const std::array<float, 16>& a_m) {
			for (std::size_t r = 0; r < 4; ++r)
				rows[a_row + r] = { a_m[r], a_m[4 + r], a_m[8 + r], a_m[12 + r] };
		};
		transpose(0, a_camera.viewProj);
		transpose(4, Snapshot::FrameCamera::Inverse(a_camera.viewProj));
		const float n = a_camera.frustum.fNear, f = a_camera.frustum.fFar;
		const RE::NiPoint3& eye = a_camera.position;
		// The sun's cascades from the frame's light set (the game half took them after the maps' bookkeeping): the count, the cascade
		// ends (+0x5a4) and each descriptor's light transform.
		const auto* set = DCLF::Features::Shadows::Native::RenderSet();
		if (const auto* sun = set && set->sun.light ? &set->sun : nullptr) {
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
		rows[21] = { a_block.noiseOffset[0] + eye.x, a_block.noiseOffset[1] + eye.y, a_block.noiseOffset[2] + eye.z, 1.0f / d[6] };
		rows[22] = { eye.x, eye.y, eye.z, static_cast<float>(a_counter & 7) };
		rows[23] = { d[9], d[10], d[5], 0.0f };
		return rows;
	}
}

struct ORGVolumetricLighting::Impl
{
	std::shared_ptr<VLFixed> fixed;
	// The density volume, declared on the size settings and the Interior variable, or with the feature off on the engine's size.
	// A declared transient: each registration makes its own at the key's extent.
	RenderGraph::Frame::DeclaredTransient3D volume;
	// The client, declared on the inputs the last VL render found. The engine targets it reads are stable slots.
	RenderGraph::Frame::DeclaredClient client;
	RenderGraph::Frame::Observed<VLInputs> observed{ "VolumetricLighting.Inputs" };
	VLPending pending;
	std::optional<VLRun> run;
	RenderGraph::Frame::TemporalHistory history;  // the last run's blurred result, which the next apply blends with
	/** @brief What the last commit opened, until its stage is submitted. */
	struct CommittedRun
	{
		bool noise = false;
		VolumeSize size;
	};
	std::optional<CommittedRun> committed;
	bool inRender = false;
	bool noiseDone = false;
	bool announced = false;
	static constexpr std::uint32_t kLateSkipsLogged = 16;
	std::uint32_t lateSkips = 0;
	// The colour CheckColourLimit logged last.
	std::optional<std::array<float, 3>> checkedColour;
	Util::ReasonLog skipped{ fmt::format("{}: a frame has no volumetric lighting", kLogPrefix) };
	Util::ReasonLog engineDispatches{ fmt::format("{}: the VL render's dispatch is withheld", kLogPrefix) };

	/** @brief Made at a graph build. UINT32_MAX when the engine's table has none. */
	std::uint32_t Sampler(SamplerModes a_modes)
	{
		auto& samplers = fixed->samplers;
		if (const auto found = samplers.find(a_modes); found != samplers.end())
			return found->second ? found->second.Index() : UINT32_MAX;
		auto* sampler = Pipeline::EngineSamplerState(a_modes.address, a_modes.filter);
		if (!sampler)
			return UINT32_MAX;
		D3D11_SAMPLER_DESC desc{};
		sampler->GetDesc(&desc);
		auto binding = ShaderBindings::CreateSamplerFromD3D11(desc);
		const auto index = binding ? binding.Index() : UINT32_MAX;
		samplers.emplace(a_modes, std::move(binding));
		return index;
	}

	/** @brief The feature's published id. Empty when the feature is not loaded. */
	static std::string FeatureInput(bool a_loaded, std::string_view a_id)
	{
		return a_loaded ? std::string(a_id) : std::string();
	}

	/** @brief Null, logged, when it cannot be made. */
	std::shared_ptr<org::RenderPass> MakeStep(const VLRegistration& a_registration, std::uint32_t a_entry, std::string_view a_name,
		const std::function<void(AnchorPasses::Builder&)>& a_add)
	{
		AnchorPasses::Builder builder(kAnchor, kClientId, 0, fixed->latch, fixed->gate);
		a_add(builder);
		auto passes = builder.Take();
		std::shared_ptr<org::RenderPass> pass;
		if (builder.Failed() || passes.empty() || !passes.front().make)
			logger::error("{}: the pass {} could not be made ({}); its work is skipped", kLogPrefix, a_name, builder.Failure());
		else
			pass = passes.front().make();
		if (a_entry < kGateEntries)
			a_registration.passMade[a_entry] = pass != nullptr;
		return pass;
	}

	/** @brief False, logged, when the engine's table lacks one at this build. */
	bool Samplers(std::span<const SamplerModes> a_modes, std::span<AnchorPasses::Bind> a_out, std::string_view a_pass)
	{
		for (std::size_t i = 0; i < a_modes.size(); ++i) {
			const auto index = Sampler(a_modes[i]);
			if (index == UINT32_MAX) {
				logger::error("{}: {}: the engine's sampler (address {}, filter {}) has no graph form at this build; the pass is left out", kLogPrefix, a_pass,
					a_modes[i].address, a_modes[i].filter);
				return false;
			}
			a_out[i] = AnchorPasses::Bind::Handle(index);
		}
		return true;
	}

	// ---- Declarations ----

	/** @brief With the feature on: the size the engine is given for the location, and one texel while its VL is off. */
	void DeclareFeatureVolume()
	{
		using namespace RenderGraph::Frame;
		const auto& s = globals::features::volumetricLighting.settings;
		volume = DeclareTransient3D(
			"VolumetricLighting::Volume",
			DependsOn(Vars::Interior(), s.ExteriorEnabled, s.ExteriorQuality, s.ExteriorCustomSize, s.InteriorEnabled, s.InteriorQuality,
				s.InteriorCustomSize),
			[](const Inputs& a_in) {
				const auto& feature = globals::features::volumetricLighting;
				const auto& f = feature.settings;
				const bool interior = a_in.Get(Vars::Interior());
				if (!(interior ? a_in.Get(f.InteriorEnabled) : a_in.Get(f.ExteriorEnabled)))
					return VolumeDesc({ 1, 1, 1 });
				const auto size = interior ? feature.VolumeSizeFor(a_in.Get(f.InteriorQuality), a_in.Get(f.InteriorCustomSize)) :
				                             feature.VolumeSizeFor(a_in.Get(f.ExteriorQuality), a_in.Get(f.ExteriorCustomSize));
				return VolumeDesc(SizeOf(size));
			},
			// Written by the generate and read by the apply in the same run, so a transient. A new size registers the client again.
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	}

	/**
	* @brief With the feature off: the engine's own size, the VolumetricLightingSize variable. The engine sets it from the INI's
	* quality when it makes its ImageSpace, after this setup, and again at a quality change (the console's command). A new size
	* registers the client again at a revision. One texel until the engine has a size.
	*/
	void DeclareVanillaVolume()
	{
		using namespace RenderGraph::Frame;
		volume = DeclareTransient3D(
			"VolumetricLighting::Volume", DependsOn(Vars::VolumetricLightingSize()),
			[](const Inputs& a_in) {
				const auto engine = a_in.Get(Vars::VolumetricLightingSize());
				const VolumeSize size{ engine.width, engine.height, engine.depth };
				return VolumeDesc(size ? size : VolumeSize{ 1, 1, 1 });
			},
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
	}

	void DeclareClient()
	{
		// The volume's extent is part of the key, so a new size registers the client again.
		auto dependencies = RenderGraph::Frame::DependsOn(observed.Var(), globals::features::physicalSky.settings.enableVolumetricClouds);
		for (const auto& dependency : volume.Depends())
			dependencies.push_back(dependency);
		client = RenderGraph::Frame::DeclareClient<VLKey>(
			kClientId, std::move(dependencies),
			[this](const RenderGraph::Frame::Inputs& a_in) -> std::optional<VLKey> {
				// Until a VL render found the sky's noise gradient, there is no client. The volume is declared before the client.
				const auto* seen = observed.Get(a_in);
				if (!seen || !seen->noiseGradient)
					return std::nullopt;
				VLKey key{ *seen, volume.ExtentAt(a_in) };
				// The clouds' outputs only with the clouds on in the same revision.
				key.inputs.clouds = key.inputs.clouds && a_in.Get(globals::features::physicalSky.settings.enableVolumetricClouds);
				return key;
			},
			[this](const VLKey& a_key, FrameAnchors::ClientDesc& a_client) { return MakeClient(a_key, a_client); });
	}

	/** @brief In each VL render. A change is an event: the next revision registers a new client. */
	void Observe()
	{
		VLInputs seen;
		seen.noiseGradient = NoiseGradientView();
		auto& terrainShadows = globals::features::terrainShadows;
		auto& cloudShadows = globals::features::cloudShadows;
		seen.shadowHeights = FeatureInput(!fixed->vanilla && terrainShadows.loaded, ORGTerrainShadows::kShadowHeightId);
		seen.cloudShadows = FeatureInput(!fixed->vanilla && cloudShadows.loaded, ORGCloudShadows::kOcclusionId);
		// As D3D11 binds them (VolumetricLighting::SetGenerateResources): the shadow volume Physical Sky's clouds wrote last frame,
		// since they write it after the generate. Until a cloud run wrote them the generate reads the null texture, which is no cloud.
		const auto& physicalSky = globals::features::physicalSky;
		seen.clouds = !fixed->vanilla && physicalSky.loaded && physicalSky.VolumetricCloudsEnabled() && ORGVolumetricClouds::OutputsWritten();
		seen.windows = DCLF::Integrations::InteriorSun::WindowEntries::Declared();
		observed.Observe(seen);
	}

	/** @brief The registration for a new key, at the start of the revision that adopts it. A new volume size is a new key. */
	bool MakeClient(const VLKey& a_key, FrameAnchors::ClientDesc& a_client)
	{
		const auto& inputs = a_key.inputs;
		if (!fixed->null) {
			fixed->null = DCLF::GpuTextures::Get().NullBinding();
			if (!fixed->null) {
				logger::error("{}: the null descriptor could not be made", kLogPrefix);
				return false;
			}
		}
		auto made = std::make_shared<VLRegistration>();
		made->volume = volume.Make(a_key.extent);
		made->size = { a_key.extent[0], a_key.extent[1], a_key.extent[2] };
		constexpr std::array kTargets{ kVolumetricTarget, kPreviousTarget, kSwapTarget };
		for (std::size_t i = 0; i < kTargets.size(); ++i)
			made->targets[i] = FrameAnchors::EngineTexture(FrameAnchors::Colour(kTargets[i]));
		made->motionVectors = FrameAnchors::EngineTexture(FrameAnchors::Colour(RenderTarget::kMOTION_VECTOR));
		made->depth = FrameAnchors::EngineTexture(FrameAnchors::Depth(DepthTarget::kMAIN));
		made->previousDepth = FrameAnchors::EngineTexture(FrameAnchors::Depth(DepthTarget::kMAIN_COPY));
		made->shadowmap = FrameAnchors::EngineTexture(FrameAnchors::Depth(DepthTarget::kSHADOWMAPS_ESRAM));
		made->shadowmapVL = FrameAnchors::EngineTexture(FrameAnchors::Depth(DepthTarget::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM));
		if (!made->targets[0] || !made->targets[1] || !made->targets[2] || !made->motionVectors || !made->depth || !made->previousDepth || !made->shadowmap ||
			!made->shadowmapVL) {
			logger::error("{}: an engine target or depth could not be imported", kLogPrefix);
			return false;
		}
		winrt::com_ptr<ID3D11Resource> resource;
		inputs.noiseGradient->GetResource(resource.put());
		const auto texture = resource.try_as<ID3D11Texture2D>();
		made->noiseGradient = texture ? FrameAnchors::ImportTexture("cs.d3d11.volumetric-lighting.noise-gradient", { .texture = texture.get(), .srv = inputs.noiseGradient, .immutable = true }) : nullptr;
		if (!made->noiseGradient) {
			logger::error("{}: the sky's noise gradient texture could not be imported", kLogPrefix);
			return false;
		}
		made->shadowHeights = inputs.shadowHeights;
		made->cloudShadows = inputs.cloudShadows;
		made->clouds = inputs.clouds;
		made->windows = inputs.windows;

		// Passes bind this registration's volume. The registration holds it for as long as its passes live.
		auto* twin = made->volume.get();
		const std::shared_ptr<const VLRegistration> shared = made;
		a_client.id = kClientId;
		AnchorPasses::Builder passes(kAnchor, kClientId, 0);
		const auto add = [&](std::string_view a_name, FrameAnchors::PassKind a_kind, std::function<std::shared_ptr<org::RenderPass>()> a_make) {
			// Gated so the anchor can run in a frame phase. A copy skips at execution when its entry is closed.
			passes.Add(a_name, a_kind, std::move(a_make), a_kind == FrameAnchors::PassKind::Copy);
		};
		add("noise", FrameAnchors::PassKind::Compute, [this, shared] {
			return MakeStep(*shared, kNoiseEntry, "noise", [&](AnchorPasses::Builder& a_builder) {
				a_builder.Add(AnchorPasses::Dispatch{ .name = "noise",
					.program = fixed->noise.Get(),
					.bindings = { AnchorPasses::Bind::Uav(fixed->noiseVolume->Graph()), AnchorPasses::Bind::Latch(offsetof(LatchData, noise)) },
					.gate = kNoiseEntry });
			});
		});
		add("generate", FrameAnchors::PassKind::Compute, [this, shared, twin]() -> std::shared_ptr<org::RenderPass> {
			const std::string cloudIds[] = { shared->clouds ? std::string(ORGVolumetricClouds::kShadowVolumeId) : std::string(),
				shared->clouds ? std::string(ORGVolumetricClouds::kCloudShadowMeanId) : std::string() };
			std::array<AnchorPasses::Bind, 3> samplers{};
			if (!Samplers(std::array{ kClampPoint, kClampLinear, kNoiseModes }, samplers, "generate")) {
				shared->passMade[kGenerateEntry] = false;
				return nullptr;
			}
			const auto feature = [](const std::string& a_id) { return a_id.empty() ? AnchorPasses::Bind::Unused() : AnchorPasses::Bind::Published(a_id); };
			// The entry maps are one texel outside an interior with mapped windows, which reads as none, as the null texture does.
			const auto window = [&](std::uint32_t a_cascade) {
				return shared->windows ? AnchorPasses::Bind::Published(DCLF::Integrations::InteriorSun::WindowEntries::kEntryIds[a_cascade]) :
				                         AnchorPasses::Bind::Handle(fixed->null.index);
			};
			const auto cloud = [&](const std::string& a_id) { return a_id.empty() ? AnchorPasses::Bind::Handle(fixed->null.index) : AnchorPasses::Bind::Published(a_id); };
			std::vector<AnchorPasses::Bind> bindings{ AnchorPasses::Bind::Shared(), samplers[0], samplers[1], samplers[2], AnchorPasses::Bind::SrvArray(shared->shadowmap),
				AnchorPasses::Bind::SrvArray(shared->shadowmapVL), AnchorPasses::Bind::Srv(fixed->noiseVolume->Graph()), AnchorPasses::Bind::Uav(*twin),
				AnchorPasses::Bind::Latch(offsetof(LatchData, generate)), feature(shared->shadowHeights), feature(shared->cloudShadows), cloud(cloudIds[0]),
				cloud(cloudIds[1]) };
			if (fixed->windows)
				for (std::uint32_t c = 0; c < DCLF::Integrations::InteriorSun::WindowEntries::kCascades; ++c)
					bindings.push_back(window(c));
			return MakeStep(*shared, kGenerateEntry, "generate", [&](AnchorPasses::Builder& a_builder) {
				a_builder.Add(AnchorPasses::Dispatch{ .name = "generate",
					.program = fixed->generate.Get(),
					.bindings = bindings,
					.gate = kGenerateEntry });
			});
		});
		add("raymarch", FrameAnchors::PassKind::Compute, [this, shared, twin] {
			return MakeStep(*shared, kRaymarchEntry, "raymarch", [&](AnchorPasses::Builder& a_builder) {
				a_builder.Add(AnchorPasses::Dispatch{ .name = "raymarch",
					.program = fixed->raymarch.Get(),
					.bindings = { AnchorPasses::Bind::Uav(*twin), AnchorPasses::Bind::Latch(offsetof(LatchData, raymarch)) },
					.gate = kRaymarchEntry });
			});
		});
		// The apply, then the blurs, so each frame's three steps are adjacent.
		for (std::uint32_t o = 0; o < 2; ++o) {
			const auto output = made->targets[o == 0 ? 0 : 1];
			const auto previous = made->targets[o == 0 ? 1 : 0];
			add(fmt::format("apply.{}", o), FrameAnchors::PassKind::Render, [this, shared, twin, output, previous, o]() -> std::shared_ptr<org::RenderPass> {
				const auto name = fmt::format("apply.{}", o);
				std::array<AnchorPasses::Bind, 6> samplers{};
				if (!Samplers(std::array{ kClampLinear, kClampLinear, kClampLinear, kWrapPoint, kClampLinear, kClampLinear }, samplers, name)) {
					shared->passMade[ApplyEntry(o)] = false;
					return nullptr;
				}
				return MakeStep(*shared, ApplyEntry(o), name, [&](AnchorPasses::Builder& a_builder) {
					AnchorPasses::Draw draw{};
					draw.name = name;
					draw.program = fixed->apply.Get();
					draw.bindings = { AnchorPasses::Bind::Shared(), AnchorPasses::Bind::Srv(shared->depth), AnchorPasses::Bind::Srv(previous),
						AnchorPasses::Bind::Srv(*twin), AnchorPasses::Bind::Srv(shared->noiseGradient), AnchorPasses::Bind::Srv(shared->motionVectors),
						AnchorPasses::Bind::Srv(shared->previousDepth), samplers[0], samplers[1], samplers[2], samplers[3], samplers[4], samplers[5],
						AnchorPasses::Bind::Latch(offsetof(LatchData, applyIntensityTemporal)) };
					draw.target = output;
					// The whole target, of the version each preparation binds. The shader keeps the engine's dynamic-resolution part.
					draw.viewport = {};
					draw.load = rhi::LoadOp::Load;
					draw.gate = ApplyEntry(o);
					a_builder.Add(std::move(draw));
				});
			});
			const auto swap = made->targets[2];
			add(fmt::format("blur-h.{}", o), FrameAnchors::PassKind::Compute, [this, shared, output, swap, o] {
				return MakeStep(*shared, BlurHEntry(o), fmt::format("blur-h.{}", o), [&](AnchorPasses::Builder& a_builder) {
					a_builder.Add(AnchorPasses::Dispatch{ .name = fmt::format("blur-h.{}", o),
						.program = fixed->blurH.Get(),
						.bindings = { AnchorPasses::Bind::Shared(), AnchorPasses::Bind::Srv(output), AnchorPasses::Bind::Srv(shared->depth), AnchorPasses::Bind::Uav(swap),
							AnchorPasses::Bind::Latch(offsetof(LatchData, blur)) },
						.gate = BlurHEntry(o) });
				});
			});
			add(fmt::format("blur-v.{}", o), FrameAnchors::PassKind::Compute, [this, shared, previous, swap, o] {
				return MakeStep(*shared, BlurVEntry(o), fmt::format("blur-v.{}", o), [&](AnchorPasses::Builder& a_builder) {
					a_builder.Add(AnchorPasses::Dispatch{ .name = fmt::format("blur-v.{}", o),
						.program = fixed->blurV.Get(),
						.bindings = { AnchorPasses::Bind::Shared(), AnchorPasses::Bind::Srv(swap), AnchorPasses::Bind::Srv(shared->depth), AnchorPasses::Bind::Uav(previous),
							AnchorPasses::Bind::Latch(offsetof(LatchData, blur)) },
						.gate = BlurVEntry(o) });
				});
			});
		}
		// The apply's last D3D11 step copies the main depth into kMAIN_COPY, which next frame's apply reads at t6.
		add("depth-copy", FrameAnchors::PassKind::Copy, [this, shared] {
			return MakeStep(*shared, kDepthCopyEntry, "depth-copy", [&](AnchorPasses::Builder& a_builder) {
				a_builder.Add(AnchorPasses::Copy{ .name = "depth-copy",
					.source = shared->depth,
					.target = shared->previousDepth,
					// The versions each preparation binds, so a resize needs no new pass.
					.width = 0,
					.height = 0,
					.gate = kDepthCopyEntry });
			});
		});
		a_client.passes = passes.Take();
		a_client.registerResources = [fixedState = fixed, shared](org::RenderGraph& a_graph) {
			fixedState->noiseVolume->Register(a_graph);
			RenderGraph::Frame::RegisterTransients(a_graph, { shared->volume.get() });
		};
		// The commit and the gates are this registration's, so a run of an older build commits for the passes it holds.
		a_client.commit = [this, shared](const FrameAnchors::Point&) { Commit(*shared); };
		a_client.active = [this] { return run.has_value(); };
		a_client.executed = [this](const FrameAnchors::Point&) { Executed(); };
		a_client.sharedConstants = true;
		a_client.gates = { fixed->gate };
		logger::info("{}: a client for the next revision (Terrain Shadows {}, Cloud Shadows {}, cloud shadow volume {}, volume {}x{}x{})", kLogPrefix,
			made->shadowHeights.empty() ? "off" : "by its published id", made->cloudShadows.empty() ? "off" : "by its published id",
			made->clouds ? "by its published id" : "null", made->size.width,
			made->size.height, made->size.depth);
		return true;
	}

	// ---- The engine's calls ----

	void BeginRender()
	{
		pending = {};
		inRender = true;
	}

	/** @brief When it generated, its constants and volume size are this frame's work. */
	void EndRender()
	{
		inRender = false;
		if (!pending.generate)
			return;
		pending.size = DescriptorSize();
		pending.rangeFactor = DescriptorField<float>(0x2C);
		std::memcpy(pending.generateConstants.data(), GenerateConstants(), kGenerateBytes);
		pending.generateConstants[kGenerateRows] = { pending.rangeFactor != 0.0f ? 1.0f / pending.rangeFactor : 0.0f, 0.0f, 0.0f, 0.0f };
	}

	std::uint32_t Apply(std::uint8_t* a_helper, std::uint32_t a_previous, std::uint32_t a_output)
	{
		// Helper +0x8 means the apply is on. +0x9 means no temporal blend this frame and is cleared by the apply.
		if (!a_helper[0x8])
			return a_previous;
		const bool noTemporal = a_helper[0x9] != 0;
		a_helper[0x9] = 0;
		if (a_output == kVolumetricTarget && a_previous == kPreviousTarget)
			pending.output = 0;
		else if (a_output == kPreviousTarget && a_previous == kVolumetricTarget)
			pending.output = 1;
		else
			skipped.Report(fmt::format("the apply's targets are {} and {}, not the VL pair", a_previous, a_output));
		const auto depth = DescriptorField<std::uint32_t>(0x38);
		pending.intensity = depth ? DescriptorField<float>(0x0) / static_cast<float>(depth) : 0.0f;
		pending.temporal = noTemporal ? 0.0f : TemporalFactor();
		return a_output;
	}

	/** @brief The frame's work runs on the graph now, with the client and the volume size of the adopted revision. */
	void Blur(std::uint32_t a_source, std::uint32_t a_destination, std::uint32_t a_swap)
	{
		const auto clear = [&] { pending = {}; };
		Observe();
		const auto skip = [&](std::string_view a_reason) {
			skipped.Report(a_reason);
			// Once a frame ran, a change switches in with its revision and the old one draws until then, so every frame has it.
			if (announced && lateSkips < kLateSkipsLogged)
				logger::warn("{}: frame {} has no volumetric lighting after the first one ran ({}){}", kLogPrefix, globals::state->frameCount, a_reason,
					++lateSkips == kLateSkipsLogged ? "; later ones are counted only" : "");
		};
		if (!pending.output) {
			skip("the blur ran without an apply on the VL pair");
			return clear();
		}
		const std::uint32_t output = *pending.output;
		if (a_source != OutputOf(output) || a_destination != PreviousOf(output) || a_swap != kSwapTarget) {
			skip(fmt::format("the blur's targets are {}, {} and {}, not the apply's", a_source, a_destination, a_swap));
			return clear();
		}
		if (!pending.generate) {
			skip("the apply ran without the VL render's generate this frame");
			return clear();
		}
		if (!volume) {
			skip("the engine gave no volume size yet");
			return clear();
		}
		if (!client.Registered()) {
			skip("the client is not registered yet (the first revision after a VL render found the sky's noise gradient registers it)");
			return clear();
		}
		// The adopted revision's values give the size its builds' registration made the volume at.
		const auto extent = volume.AdoptedExtent();
		const VolumeSize size{ extent[0], extent[1], extent[2] };
		// With the feature off, the engine's new size reaches the next Begin's variable, and its version switches in with a later
		// revision. The frames before that have no volumetric lighting. Not a late skip: no warning.
		if (fixed->vanilla && size != pending.size) {
			skipped.Report(fmt::format("the engine renders a {}x{}x{} volume, and the adopted revision's is {}x{}x{} until its new size switches in",
				pending.size.width, pending.size.height, pending.size.depth, size.width, size.height, size.depth));
			return clear();
		}
		// With the feature on, the engine was given the adopted revision's quality at EarlyPrepass, so its size is the bound version's.
		if (size != pending.size)
			Fatal(fmt::format("the engine renders a {}x{}x{} volume, but the adopted revision's is {}x{}x{}", pending.size.width, pending.size.height,
				pending.size.depth, size.width, size.height, size.depth));

		VLRun next{ .output = output, .size = size, .noise = !noiseDone };
		auto& data = next.data;
		const auto& noiseSize = fixed->noiseSize;
		data.noise = { static_cast<float>(noiseSize.width), static_cast<float>(noiseSize.height), static_cast<float>(noiseSize.depth), 0.0f };
		data.raymarch = { static_cast<float>(size.width), static_cast<float>(size.height), static_cast<float>(size.depth), 0.0f };
		data.blur = BlurArea();
		// The apply blends with the last render's result at the last render's camera, so only a run without a gap or a cut has a history.
		const RenderGraph::Frame::TemporalHistory::Key historyKey{ static_cast<std::uint32_t>(data.blur[0]), static_cast<std::uint32_t>(data.blur[1]) };
		data.applyIntensityTemporal = { pending.intensity, history.Valid(historyKey) ? pending.temporal : 0.0f, 0.0f, 0.0f };
		data.applyRepartition = { pending.rangeFactor, 0.0f, 0.0f, 0.0f };
		data.generate = pending.generateConstants;
		// One group per row or column, each covering kBlurGroup - 2 * kBlurWindow pixels.
		const auto width = static_cast<std::uint32_t>(data.blur[0]), height = static_cast<std::uint32_t>(data.blur[1]);
		constexpr std::uint32_t span = kBlurGroup - 2 * kBlurWindow;
		next.blurHGroups = { Util::DivideRoundUp(width, span), height };
		next.blurVGroups = { width, Util::DivideRoundUp(height, span) };
		run = next;
		const auto result = FrameAnchors::Run(kAnchor);
		const bool opened = run->opened;
		run.reset();
		if (!result)
			skip(fmt::format("the anchor's run did not submit (status {})", static_cast<std::uint32_t>(result.status)));
		else if (!opened)
			skip("the frame's graph does not hold the client yet (until the revision that registered it is adopted), or a pass was left out");
		else
			history.Written(historyKey);
		clear();
	}

	/** @brief For the registration whose build this run executes. */
	void Commit(const VLRegistration& a_registration)
	{
		committed.reset();
		if (!run)
			return;
		// A pass this build left out (logged at the build) leaves the frame without volumetric lighting.
		for (const auto entry : { kGenerateEntry, kRaymarchEntry, ApplyEntry(run->output), BlurHEntry(run->output), BlurVEntry(run->output) })
			if (!a_registration.passMade[entry])
				return;
		if (run->noise && !a_registration.passMade[kNoiseEntry])
			return;
		// An older registration's volume has another size. Its build draws nothing for this frame.
		if (run->size != a_registration.size)
			return;
		run->opened = true;
		committed = CommittedRun{ .noise = run->noise, .size = run->size };
		const auto& gate = *fixed->gate;
		fixed->latch->WriteValue(RenderGraph::RunGate::Current(), 0, run->data);
		const auto& size = run->size;
		if (run->noise) {
			const auto& noise = fixed->noiseSize;
			gate.OpenDispatch(kNoiseEntry, noise.width >> 5, noise.height >> 5, noise.depth);
		}
		// The engine uses 32x32 threads and one group per slice. The raymarch walks the slices itself.
		gate.OpenDispatch(kGenerateEntry, size.width >> 5, size.height >> 5, size.depth);
		gate.OpenDispatch(kRaymarchEntry, size.width >> 5, size.height >> 5, 1);
		gate.OpenDraw(ApplyEntry(run->output));
		gate.OpenDispatch(BlurHEntry(run->output), run->blurHGroups[0], run->blurHGroups[1], 1);
		gate.OpenDispatch(BlurVEntry(run->output), run->blurVGroups[0], run->blurVGroups[1], 1);
		gate.OpenDispatch(kDepthCopyEntry, 1);
	}

	/** @brief The noise volume counts as made once a run with it is submitted. */
	void Executed()
	{
		const auto done = std::exchange(committed, std::nullopt);
		if (!done)
			return;
		if (done->noise && !noiseDone) {
			noiseDone = true;
			// The fill is its only write. From now on ORG may move the volume (ReadOnly).
			::RenderGraph::Relocation::Seal(fixed->noiseVolume->Graph());
			logger::info("{}: the noise volume ({}x{}x{}) is made on the graph", kLogPrefix, fixed->noiseSize.width, fixed->noiseSize.height, fixed->noiseSize.depth);
		}
		if (!std::exchange(announced, true))
			logger::info("{}: the first frame's volumetric lighting ran on the graph ({}x{}x{} volume)", kLogPrefix, done->size.width, done->size.height, done->size.depth);
	}

	// ---- Native ----

	/** @brief The VL render's CPU work from the snapshot (RenderNative): the pending run the apply and the blur finish. */
	void RenderNative()
	{
		pending = {};
		const auto* block = Snapshot::CurrentBlock<Block>();
		if (!block || !block->enabled || !block->active || !volume)
			return;
		// The render frame's camera (the snapshot's, turned by late look): the volume follows the drawn view.
		const auto& camera = Snapshot::FrameCamera::View();
		if (!camera.valid)
			Fatal("a world frame's snapshot has no main camera");
		auto& rendered = Rendered();
		const auto extent = volume.AdoptedExtent();
		const VolumeSize size{ extent[0], extent[1], extent[2] };
		const auto& d = block->descriptor;
		const auto rows = GenerateRows(*block, camera, size, rendered.counter);
		++rendered.counter;
		pending.generate = true;
		pending.size = size;
		pending.rangeFactor = d[11];
		std::copy(rows.begin(), rows.end(), pending.generateConstants.begin());
		pending.generateConstants[kGenerateRows] = { pending.rangeFactor != 0.0f ? 1.0f / pending.rangeFactor : 0.0f, 0.0f, 0.0f, 0.0f };
		// The apply writes the target the counter's parity names (RenderPostProcess: ~counter & 1 is the one it reads).
		pending.output = rendered.counter & 1u;
		pending.intensity = size.depth ? d[0] / static_cast<float>(size.depth) : 0.0f;
		// A request for no temporal blend applies once, to the first render after it.
		if (!std::exchange(rendered.noTemporalRead, true))
			rendered.noTemporalSeen = block->noTemporal;
		const bool noTemporal = block->noTemporal != rendered.noTemporalSeen;
		rendered.noTemporalSeen = block->noTemporal;
		pending.temporal = noTemporal ? 0.0f : block->temporal;
		CheckColourLimit();
	}

	/**
	* @brief CS_VL_COLOUR_LIMIT (a test): logs the composite's VL colour at the first render and whenever a channel moves by a tenth,
	* and an error each time a channel passes the limit.
	*/
	void CheckColourLimit()
	{
		static const auto limit = Switches::Find("CS_VL_COLOUR_LIMIT");
		if (!limit)
			return;
		const auto colour = NativeColour();
		const auto* block = Snapshot::CurrentBlock<Block>();
		if (!block)
			return;
		const bool moved = !checkedColour || std::ranges::any_of(std::views::iota(0, 3), [&](int i) {
			return std::abs(colour[i] - (*checkedColour)[i]) > 0.1f * (std::max)(std::abs((*checkedColour)[i]), 1.0e-3f);
		});
		if (!moved)
			return;
		checkedColour = colour;
		const float largest = (std::max)({ colour[0], colour[1], colour[2] });
		const float bound = std::strtof(limit->c_str(), nullptr);
		logger::info("[TEST] volumetric lighting colour {:.4g} {:.4g} {:.4g} (sun {:.4g} {:.4g} {:.4g}{}, custom colour share {:.3g}, intensity {:.4g})", colour[0],
			colour[1], colour[2], block->sunDiffuse[0], block->sunDiffuse[1], block->sunDiffuse[2], block->sunWorking ? " from Physical Sky" : "",
			block->descriptor[1], pending.intensity);
		if (!(largest <= bound))
			logger::error("[TEST] volumetric lighting colour above the limit: {:.4g} > {:.4g}", largest, bound);
	}

	/** @brief The apply and the blur (ApplyNative): the frame's run on the graph. */
	void ApplyNative()
	{
		if (!pending.output)
			return;
		const auto output = *pending.output;
		Blur(OutputOf(output), PreviousOf(output), kSwapTarget);
	}
};

ORGVolumetricLighting::ORGVolumetricLighting() = default;
ORGVolumetricLighting::~ORGVolumetricLighting() = default;

struct ORGVolumetricLightingDetours
{
	static ORGVolumetricLighting::Impl* Taking()
	{
		auto& self = ORGVolumetricLighting::Get();
		return self.IsActive() && FrameAnchors::IsRenderOwner() ? self.impl.get() : nullptr;
	}

	/** @brief The VL render (SE 100306, AE 107023). Its CPU work runs and its dispatches are withheld. */
	struct Render
	{
		static void thunk(void* a_descriptor, void* a_camera, std::uintptr_t a_third, std::uintptr_t a_fourth)
		{
			auto* impl = Taking();
			if (!impl) {
				func(a_descriptor, a_camera, a_third, a_fourth);
				return;
			}
			impl->BeginRender();
			func(a_descriptor, a_camera, a_third, a_fourth);
			impl->EndRender();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief ApplyVL (SE 100475, AE 107193). The helper is at ImageSpaceManager+0x170. */
	struct Apply
	{
		static std::uint32_t thunk(std::uint8_t* a_helper, std::uint32_t a_previous, std::uint32_t a_output)
		{
			auto* impl = Taking();
			if (!impl || !a_helper)
				return func(a_helper, a_previous, a_output);
			return impl->Apply(a_helper, a_previous, a_output);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief The VL blur (SE 100486, AE 107206). The helper is at ImageSpaceManager+0x188. */
	struct Blur
	{
		static std::uint32_t thunk(void* a_helper, std::uint32_t a_source, std::uint32_t a_destination, std::uint32_t a_swap)
		{
			auto* impl = Taking();
			if (!impl)
				return func(a_helper, a_source, a_destination, a_swap);
			impl->Blur(a_source, a_destination, a_swap);
			return a_destination;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
};

void ORGVolumetricLighting::Install()
{
	if (!Wanted())
		return;
	stl::detour_thunk<ORGVolumetricLightingDetours::Render>(REL::RelocationID(100306, 107023));
	stl::detour_thunk<ORGVolumetricLightingDetours::Apply>(REL::RelocationID(100475, 107193));
	stl::detour_thunk<ORGVolumetricLightingDetours::Blur>(REL::RelocationID(100486, 107206));
	NativeHooks::ReplacedBy<ORGVolumetricLightingDetours::Render, ORGVolumetricLightingDetours::Apply, ORGVolumetricLightingDetours::Blur>(
		"the volumetric lighting passes (ORGVolumetricLighting::RenderNative)");
	InstallCapture();
	logger::info("{}: hooks installed (the VL render, ApplyVL, the VL blur)", kLogPrefix);
}

void ORGVolumetricLighting::Setup()
{
	if (!BeginSetup())
		return;
	if (!CS_ENGINE_READ(Renderer, Other, globals::game::renderer))
		Fatal("there is no renderer");
	try {
		auto fixed = std::make_shared<VLFixed>();
		const auto& targets = CS_ENGINE_READ(Renderer, Other, globals::game::renderer)->GetRuntimeData().renderTargets;
		const auto formatOf = [&](std::uint32_t a_target) {
			D3D11_RENDER_TARGET_VIEW_DESC view{};
			if (!targets[a_target].RTV)
				return rhi::Format::Unknown;
			REX::W32::AsReal(targets[a_target].RTV)->GetDesc(&view);
			return rhi::helpers::ToRHI(view.Format);
		};
		fixed->outputFormat = formatOf(kVolumetricTarget);
		if (fixed->outputFormat == rhi::Format::Unknown || fixed->outputFormat != formatOf(kPreviousTarget))
			Fatal("the VL targets have no render target view, or two formats");

		// Same defines as the D3D11 builds. With the feature off the engine's shaders get no feature define.
		fixed->vanilla = !FeatureOn();
		fixed->windows = !fixed->vanilla && globals::features::interiorSun.HasShaderDefine(RE::BSShader::Type::ImageSpace) && globals::features::interiorSun.loaded;
		auto defines = fixed->vanilla ? std::vector<std::pair<std::string, std::string>>{} : FeatureDefines();
		auto computeDefines = defines;
		computeDefines.emplace_back("CSHADER", "");
		const auto compute = [&](const char* a_source, std::uint32_t a_words) {
			return RenderGraph::Programs::Queue("VolumetricLighting",
				ComputeProgram::Desc{ .source = a_source, .constantWords = a_words, .defines = AnchorPasses::Defines(computeDefines) });
		};
		fixed->noise = compute("ISPerlinNoiseCS.hlsl", ShaderBindings::Words<NoiseBlock>());
		fixed->generate = compute("ISVolumetricLightingGenerateCS.hlsl", fixed->windows ? ShaderBindings::Words<WindowGenerateBlock>() : ShaderBindings::Words<GenerateBlock>());
		fixed->raymarch = compute("ISVolumetricLightingRaymarchCS.hlsl", ShaderBindings::Words<RaymarchBlock>());
		fixed->blurH = compute("ISVolumetricLightingBlurHCS.hlsl", ShaderBindings::Words<BlurBlock>());
		fixed->blurV = compute("ISVolumetricLightingBlurVCS.hlsl", ShaderBindings::Words<BlurBlock>());
		RasterProgram::Desc apply{};
		apply.pixelSource = "ISApplyVolumetricLighting.hlsl";
		// An FXC-era source.
		apply.languageVersion = L"2018";
		apply.constantWords = ShaderBindings::Words<ApplyBlock>();
		apply.defines = AnchorPasses::Defines(defines);
		apply.targets = { { .format = fixed->outputFormat } };
		fixed->apply = RenderGraph::Programs::Queue("VolumetricLighting", std::move(apply));

		fixed->latch = RenderGraph::MakeLatch("cs.volumetric-lighting.latch", static_cast<std::uint32_t>(sizeof(LatchData)));
		fixed->gate = RenderGraph::RunGate::Create("cs.volumetric-lighting.gate", kGateEntries);

		// Made as the engine makes its own (AE 107023, R8_UNORM at the INI's size), filled once by ISPerlinNoiseCS.
		fixed->noiseSize = NoiseSize();
		if (!fixed->noiseSize)
			Fatal("the noise volume's INI size (iVolumetricLightingNoiseTexture*:Display) is not readable");
		D3D11_TEXTURE3D_DESC noise{};
		noise.Width = fixed->noiseSize.width;
		noise.Height = fixed->noiseSize.height;
		noise.Depth = fixed->noiseSize.depth;
		noise.MipLevels = 1;
		noise.Format = DXGI_FORMAT_R8_UNORM;
		noise.Usage = D3D11_USAGE_DEFAULT;
		noise.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		fixed->noiseVolume = std::make_unique<GraphResources::Texture3D>(noise, "VolumetricLighting::Noise", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });

		auto made = std::make_unique<Impl>();
		made->fixed = std::move(fixed);
		// The volume first, so the client's key never sees it missing. The volume follows the revisions.
		if (made->fixed->vanilla)
			made->DeclareVanillaVolume();
		else
			made->DeclareFeatureVolume();
		// The client exists from the first revision after a VL render found its inputs.
		made->DeclareClient();
		impl = std::move(made);
		logger::info("{}: on{}; noise volume {}x{}x{}; the volume and the client follow the frame revisions", kLogPrefix,
			impl->fixed->vanilla ? ", the feature off: the engine's volumetric lighting" : "", impl->fixed->noiseSize.width, impl->fixed->noiseSize.height,
			impl->fixed->noiseSize.depth);
	} catch (const std::exception& e) {
		Fatal(fmt::format("its setup threw ({})", e.what()));
	}
}

void ORGVolumetricLighting::InstallCapture()
{
	Snapshot::RegisterCapture(&CaptureBlock);
}

bool ORGVolumetricLighting::NativeActive()
{
	const auto* block = Snapshot::CurrentBlock<Block>();
	return block && block->enabled && block->active;
}

std::array<float, 3> ORGVolumetricLighting::NativeColour()
{
	// AE 107017: the sun shadow light's diffuse blended toward the descriptor's colour by its blend factor, in Linear Lighting's
	// working space as the D3D11 composite's render hook gives it.
	const auto* block = Snapshot::CurrentBlock<Block>();
	if (!block)
		return {};
	const auto& d = block->descriptor;
	const auto& sun = block->sunDiffuse;
	// A working-space sun blends with the weather's colour in the working space; an engine sun blends in game units first.
	std::array<float, 3> custom{ d[2], d[3], d[4] };
	if (block->sunWorking && block->linearLighting)
		LinearLighting::SRGBToWorking(custom.data(), block->acescg);
	std::array<float, 3> colour{ (custom[0] - sun[0]) * d[1] + sun[0], (custom[1] - sun[1]) * d[1] + sun[1], (custom[2] - sun[2]) * d[1] + sun[2] };
	if (!block->sunWorking && block->linearLighting)
		LinearLighting::SRGBToWorking(colour.data(), block->acescg);
	return colour;
}

std::uint32_t ORGVolumetricLighting::NativeParity()
{
	return ~Rendered().counter & 1u;
}

void ORGVolumetricLighting::RenderNative()
{
	if (impl)
		impl->RenderNative();
}

void ORGVolumetricLighting::ApplyNative()
{
	if (impl)
		impl->ApplyNative();
}

bool ORGVolumetricLighting::TakeEngineDispatch(std::string_view a_computeShader)
{
	if (!impl || !impl->inRender)
		return false;
	if (a_computeShader == "ISVolumetricLightingGenerateCS")
		impl->pending.generate = true;
	else if (a_computeShader != "ISVolumetricLightingRaymarchCS")
		impl->engineDispatches.Report(fmt::format("{} (the noise volume is made on the graph)", a_computeShader.empty() ? "an unnamed shader" : a_computeShader));
	return true;
}

