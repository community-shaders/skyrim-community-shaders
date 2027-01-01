#pragma once

#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/HistoryReset.h"
#include "RenderGraph/Frame/StagedUndo.h"
#include "RenderGraph/Frame/TemporalHistory.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "State.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace NativePost
	{
		/** @brief The engine global at an Address Library id, a_offset bytes in. */
		template <class T>
		T* At(REL::RelocationID a_id, std::ptrdiff_t a_offset = 0)
		{
			return reinterpret_cast<T*>(a_id.address() + a_offset);
		}

		/** @brief Seven floats whose ids follow each other. */
		inline std::array<const float*, 7> SevenAt(REL::RelocationID a_first)
		{
			std::array<const float*, 7> floats{};
			for (std::size_t i = 0; i < floats.size(); ++i)
				floats[i] = reinterpret_cast<const float*>(REL::ID(a_first.id() + i).address());
			return floats;
		}

		/** @brief The engine globals the chain reads, and the flags it takes. */
		struct Globals
		{
			// HDR settings (:Display) and their world map forms.
			const bool* filmic = At<bool>(REL::RelocationID(513490, 391339));  // bUseFilmicCurve
			const float* reinhardWhite = At<float>(REL::RelocationID(513492, 391342));
			const float* filmicWhite = At<float>(REL::RelocationID(513494, 391345));
			const float* saturationBoost = At<float>(REL::RelocationID(513472, 391312));
			const float* brightnessBoost = At<float>(REL::RelocationID(513467, 391305));     // fGlobalBrightnessBoost
			const float* brightnessBoostMap = At<float>(REL::RelocationID(513480, 391324));  // fGlobalMapBrightnessBoost
			const float* contrastBoost = At<float>(REL::RelocationID(513470, 391309));       // fGlobalContrastBoost
			const float* contrastBoostMap = At<float>(REL::RelocationID(513478, 391321));    // fGlobalMapContrastBoost
			const float* adaptSpeed = At<float>(REL::RelocationID(513484, 391330));          // fGlobalEyeAdaptSpeedScale
			const float* adaptStrength = At<float>(REL::RelocationID(513486, 391333));       // fGlobalEyeAdaptStrengthScale
			const float* menuTimer = At<float>(REL::RelocationID(513482, 391327));           // fConstHDRAdaptTimerForMenu
			const float* bloomBoost = At<float>(REL::RelocationID(513474, 391315));          // fGlobalBloomThresholdBoost
			const float* bloomBoostMap = At<float>(REL::RelocationID(513476, 391318));
			const bool* worldMap = At<bool>(REL::RelocationID(528107, 415052));
			const bool* adaptOff = At<bool>(REL::RelocationID(528106, 415051));  // no adaptation, and the chain goes to 1x1
			bool* adaptReset = At<bool>(REL::RelocationID(528108, 415053));      // Sky::Update sets it, the HDR effect clears it
			const float* frameTime = At<float>(REL::RelocationID(513214, 390954));
			const float* range = At<float>(REL::RelocationID(513233, 390973));  // the framebuffer range
			bool* taaReset = At<bool>(REL::RelocationID(513663, 391591));       // ConfigureTAA and the loading menu set it
			const float* taaK = At<float>(REL::RelocationID(513664, 391592));
			const float* taaBlend = At<float>(REL::RelocationID(513665, 391593));      // four floats
			const float* taaThreshold = At<float>(REL::RelocationID(513677, 391611));  // fTAAEffectThreshold
			// Read only for the engine's clears (TakeAdaptationClear).
			RE::ImageSpaceTexture* adapted = At<RE::ImageSpaceTexture>(REL::RelocationID(513464, 391302));
			// The bloom blur's weights by radius (AE 391300 +0x108: 0xF0 bytes per radius, a float4 per tap, the weight in x).
			const std::byte* blurWeights = At<std::byte>(REL::RelocationID(513468, 391307), -0xE8);
			const bool* eof = At<bool>(REL::RelocationID(513299, 391055));  // gEnableEOFImageSpace
			const bool* hdr = At<bool>(REL::RelocationID(513463, 391301));
			const std::uint32_t* frameCounter = At<std::uint32_t>(REL::RelocationID(525008, 411489));
			const std::int32_t* underwater = At<std::int32_t>(REL::RelocationID(513267, 391008));  // 1 or 2 under water, which picks the depth of field's underwater forms
			// The underwater fog the Fogged composites take. TESWaterSystem::Update writes it from the current water type: its colour times a
			// multiplier, the multiplier's w, then the fog far, near and amount.
			std::array<const float*, 7> underwaterFog = SevenAt(REL::RelocationID(528176, 415121));
			std::array<const float*, 7> dofCustom = SevenAt(REL::RelocationID(528191, 415136));  // the depth of field's custom range (mode bit 0x80)
			const bool* blurCameraGate = At<bool>(REL::RelocationID(527646, 414598));            // Main::RenderWorld tracks the camera for the full-screen blur
			const float* getHitScale = At<float>(REL::RelocationID(528473, 415419));
			const float* getHitAmount = At<float>(REL::RelocationID(528474, 415420));
			const float* timer = At<float>(REL::RelocationID(513213, 390953));        // get hit's double vision turns with it
			const float* worldMapDof = At<float>(REL::RelocationID(528355, 415301));  // the world map's blur row (four floats), which MapMenu writes
		};

		const Globals& G();

		inline constexpr float kDofEpsilon = 1.1920929e-07f;  // FLT_EPSILON

		/** @brief ImageSpaceManager's RE::ImageSpaceData, the blended ImageSpace data. */
		inline constexpr std::uintptr_t kData = 0xC8;

		/** @brief The frame's inputs, as values: the snapshot's GameInputs, and render state read at A, B or the end-of-frame entry. */
		struct ImageSpaceFrame : GameInputs
		{
			bool readB = false;
			bool volumetric = false;          // VL's targets hold a result to composite
			std::array<float, 3> vlColour{};  // B
			// B.
			std::uint8_t slots = 0;               // the game's, and refraction, which turns on mid-frame
			std::uint32_t vlParity = 0;           // which of them
			float cameraNear = 0, cameraFar = 0;  // the world camera, current at the end of frame
			std::array<float, 2> jitter{};        // CS's (PostChain::UpdateJitter)
			float dofNear = 0, dofFar = 0;        // the depth of field's camera (+0x14C, +0x150)
			bool fullBlurAtLeast2 = false;        // the full-screen blur's camera test (Main::RenderWorld)
			// The end-of-frame entry: Upscaling's call-site hook turns TAA on just before it.
			bool taa = false;
		};

		/** @brief CS's post state, kept between frames. */
		struct PostState
		{
			std::int32_t lumParity = 0;  // the one of the pair written last
			bool adapted = false;        // that one holds a luminance
			bool resetPending = false;   // the adaptation reset
			bool operator==(const PostState&) const = default;
		};

		struct NativeStep
		{
			StepKey key;
			std::uint8_t group = 0;
			std::size_t effect = 0;
			NativeSteps::Rows rows;
			std::array<std::uint32_t, 3> groups{};
			std::shared_ptr<Frame::HistoryReset::Order> reset;  // when this frame starts TAA's history again
			std::function<void()> submitted;                    // as StepInput's
		};

		struct Runtime
		{
			ImageSpaceFrame frame;
			PostState state;
			// A menu scene's HDR effect writes the engine's targets, not CS's pair, so its parity must not move the world's.
			PostState menuState;
			std::uint32_t adaptResets = 0;                                                    // the snapshot's count last applied
			::RenderGraph::Frame::StagedUndo<std::pair<PostState, std::uint32_t>> stagedHdr;  // state and adaptResets
			// The snapshot's count last applied, and whether the render frame taaResetFrame applies one.
			std::uint32_t taaResets = 0, taaResetsApplied = 0;
			std::uint64_t taaResetFrame = UINT64_MAX;
			bool taaResetNow = false;
			::RenderGraph::Frame::HistoryReset taaHistory;       // TAAHistory0 and 1
			::RenderGraph::Frame::TemporalHistory waterHistory;  // the water blend's kWATER_1 or kWATER_2, by the frame's parity
			// StepBlurCamera's last camera.
			std::array<float, 3> blurRotation{}, blurPosition{};
			bool blurMoved = false;
		};
		/** @brief The save screenshot's copy, numbered as the snapshot's count. Render owner, but the capture reads Completed on the game thread. */
		Frame::OneShot& SaveShot();

		Runtime& R();

		/** @brief Runtime::state, without the advance of an earlier frame's HDR effect that was dropped. */
		PostState& WorldState();

		std::uintptr_t ManagerBase();

		template <class T>
		T& Field(std::uintptr_t a_object, std::uintptr_t a_offset)
		{
			return *reinterpret_cast<T*>(a_object + a_offset);
		}

		/** @brief Game thread, in the capture. What the game sets by Renderer::Begin. */
		void ReadGameA(GameInputs& a_in);

		/** @brief Game thread, in the capture. What the game sets by the post chain's entry. */
		void ReadGameB(GameInputs& a_in);

		/** @brief The adopted snapshot's block, null before the first. */
		const Block* NativeBlock();

		/** @brief At Renderer::Begin. Render owner. */
		void ReadA();

		/** @brief At RenderWorldPostProcess's entry. Render owner. */
		void ReadB();

		/** @brief Whether the frame has the game's inputs and the registered steps. Without them a_what is an error and draws nothing. */
		bool HasFrame(std::string_view a_what);

		/** @brief Zero rows for every id of a param effect. */
		NativeSteps::Rows RowsOf(std::size_t a_effect);

		/** @brief Zero rows: row r at register r. */
		NativeSteps::Rows ExplicitRows(std::uint32_t a_count);

		void SetId(NativeSteps::Rows& a_rows, std::uint32_t a_id, float a_x, float a_y = 0.0f, float a_z = 0.0f, float a_w = 0.0f);

		std::size_t EffectIndex(Effects::ImageSpaceEffectEnum a_effect);

		NativeStep Step(WorldScope a_scope, Effects::ImageSpaceEffectEnum a_effect, const StepVariant& a_variant, std::uint8_t a_group);

		/**
		* @brief The size of input a_slot, or the output, in the build the frame runs. Take the sizes in a step's constants only from here: the world
		* is drawn at the render size, and after the upscale the steps read the display-size image.
		*/
		Extent InputExtent(const StepKey& a_key, std::uint32_t a_slot);
		Extent OutputExtent(const StepKey& a_key);

		/**
		* @brief A pass of the engine's separable compute blur (AE 107209 to 107211) over the whole input. a_grid is the shader's GRIDSIZE_X or
		* GRIDSIZE_Y.
		*/
		void SetBlurCs(NativeStep& a_step, bool a_vertical, std::uint32_t a_grid);

		/** @brief The VL composite (AE 107213). */
		std::vector<NativeStep> CompositeSteps(const ImageSpaceFrame& a_f);

		/** @brief False when the build has no pass for the step yet. */
		bool Stage(const NativeStep& a_step);

		/**
		* @brief Sets the shadow state's targets as the engine leaves them: a_target as RT0 (none for -1), nothing else. The Scaleform port reads
		* them for a display the snapshot has no target for.
		*/
		void KeepTargets(std::int32_t a_target);

		/** @brief The world's HDR effect, in its own scope. */
		void RunHdr(std::int32_t a_output);
		/**
		* @brief RenderPostProcess (SE 100430, AE 107148) in the engine's order: VL's apply and blur, the lens flares, the pre-tonemap composites,
		* the upscaler and the end-of-frame effects. Render owner.
		*/
		void RunNativeBody(std::uint32_t a_target);
		/** @brief Game thread (the snapshot capture). */
		LensFlareInputs ReadLensFlares();

		/**
		* @brief The gather (SE 100274, AE 106988): the visibility pass over the frame's flares, then each visible flare's sprites. Render owner,
		* inside the world post chain.
		*/
		void RunLensFlares();

		void InstallScreenshots();

		/**
		* @brief Game thread, in a snapshot's capture. Takes PrintScreen's request (MenuControls' screenshot handler +0x10) before Main::DrawFrame
		* does, and does the save screenshot handshake.
		*/
		void CaptureScreenshots(Block& a_block);

		/** @brief The engine globals the reflections, RenderSSAO and the water blend read. */
		struct WorldGlobals
		{
			const bool* ssrBlur = At<bool>(REL::RelocationID(528114, 415059));                     // the reflections are blurred (kSSR), else the composite reads kSSR_RAW
			const bool* ssrDownsample = At<bool>(REL::RelocationID(513568, 391448));               // the ray march reads a downsampled normals mask
			const std::int32_t* ssrDivider = At<std::int32_t>(REL::RelocationID(513454, 391287));  // the mask's divider; 4 downsamples with the compute shader
			// The ray march's thickness, radius and alpha weight.
			std::array<const float*, 3> ssrRay{ At<float>(REL::RelocationID(513558, 391433)), At<float>(REL::RelocationID(513560, 391436)), At<float>(REL::RelocationID(513564, 391442)) };
			// RenderSSAO's settings.
			const float* saoPower = At<float>(REL::RelocationID(528115, 415060));
			const float* saoBias = At<float>(REL::RelocationID(528116, 415061));
			const float* saoRadius = At<float>(REL::RelocationID(528117, 415062));
			const float* saoRow3x = At<float>(REL::RelocationID(528118, 415063));
			const float* saoRow3z = At<float>(REL::RelocationID(528119, 415064));
			const float* saoContrast = At<float>(REL::RelocationID(528120, 415065));
			const float* saoCameraZw = At<float>(REL::RelocationID(528121, 415066));
			const bool* saoHalf = At<bool>(REL::RelocationID(528122, 415067));  // the raw AO and its blur at half size
			const bool* saoContrastOn = At<bool>(REL::RelocationID(528124, 415069));
			const bool* saoFog = At<bool>(REL::RelocationID(528125, 415070));  // ToggleFog; the composite fogs with the portal graph's fog
			const bool* saoTemporal = At<bool>(REL::RelocationID(513569, 391450));
			// Two reflection settings of the composite's last row.
			const float* ssrCompositeA = At<float>(REL::RelocationID(513552, 391424));
			const float* ssrCompositeB = At<float>(REL::RelocationID(513566, 391445));
			const std::int32_t* portalIndex = At<std::int32_t>(REL::RelocationID(513241, 390982));
			// The portal graph's fog property, or null.
			std::uintptr_t (*portalFog)(std::int32_t) = reinterpret_cast<std::uintptr_t (*)(std::int32_t)>(REL::RelocationID(98984, 105637).address());
			// BSShaderManager::State. Its first word is shadowSceneNode[0], whose sunLight (+0x200) the lens flares read.
			const std::uintptr_t* shaderState = At<std::uintptr_t>(REL::RelocationID(513211, 390951));
		};

		const WorldGlobals& WG();

		/** @brief Game thread, in the capture. */
		WorldSettings ReadWorldSettings();

		/**
		* @brief Game thread, in the capture. A world snapshot also takes Sky::Update's adaptation reset, and any snapshot TAA's reset, which the
		* engine's effects cleared.
		*/
		void CaptureBlock(Snapshot::Builder& a_builder);

		/**
		* @brief Before the first game update, when only the inputs of point A exist: the main menu's loading screen draws its scene through the HDR
		* effect. Any thread that renders.
		*/
		void CaptureFirstFrames(Snapshot::Builder& a_builder);

		/** @brief As the engine copies an int into its float rows. */
		void SetBits(NativeSteps::Rows& a_rows, std::uint32_t a_row, std::uint32_t a_column, std::uint32_t a_bits);

		/**
		* @brief The copy of kMAIN into kSNOW_SWAP (ISCopySubRegionCS, AE 107219 / 107221 / 107217). Its rows are the region and the destination as
		* integers, with one group per 8x8 pixels.
		*/
		NativeStep SnowCopyStep();

		/** @brief Without the world's steps a_what is an error and draws nothing. */
		bool HasWorld(std::string_view a_what);

		void StageScope(const std::vector<NativeStep>& a_steps);

		/** @brief RenderSSAO's first call, or with a_composite its second. */
		void RunSsao(bool a_composite);
	}
}
