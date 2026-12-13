#pragma once

#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpaceBlock.h"
#include "RenderGraph/Engine/Native/WaterEffects.h"
#include "RenderGraph/Frame/PostChain.h"
#include "State.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	namespace NativePost
	{
		/** @brief The engine global at Address Library id a_se (SE) or a_ae (AE), a_offset bytes in. The NativePost files below share it. */
		template <class T>
		T* At(std::uint64_t a_se, std::uint64_t a_ae, std::ptrdiff_t a_offset = 0)
		{
			return reinterpret_cast<T*>(REL::RelocationID(a_se, a_ae).address() + a_offset);
		}
	}

	namespace NativePost
	{
		namespace Family
		{
			inline constexpr std::uint8_t kHdr = 1;
			inline constexpr std::uint8_t kEof = 2;
			inline constexpr std::uint8_t kComposites = 4;
			inline constexpr std::uint8_t kPost = 8;
			// The deferred containers (NativeWorld.cpp).
			inline constexpr std::uint8_t kReflections = 16;
			inline constexpr std::uint8_t kSsao = 32;
			inline constexpr std::uint8_t kWaterBlend = 64;
		}
	}

	namespace NativePost
	{
		struct Config
		{
			// Families whose container or effect holds another mod's hook. They stay on the engine path.
			std::uint8_t foreign = 0;
			// Slot effects whose Render or UpdateParams holds another mod's hook: the engine's RenderEffect draws them.
			std::uint8_t foreignSlots = 0;
		};

		Config& Settings();

		/** @brief Whether a family runs natively: unless another mod hooks it. */
		bool Native(std::uint8_t a_family);

		/** @brief The engine globals the families read and write back, resolved once at Install. The comments give the AE ids. */
		struct Globals
		{
			// HDR settings (:Display) and their world map forms.
			const bool* filmic = nullptr;              // 391339 bUseFilmicCurve
			const float* reinhardWhite = nullptr;      // 391342
			const float* filmicWhite = nullptr;        // 391345
			const float* saturationBoost = nullptr;    // 391312
			const float* contrastBoost = nullptr;      // 391305, map 391324
			const float* contrastBoostMap = nullptr;
			const float* brightnessBoost = nullptr;    // 391309, map 391321
			const float* brightnessBoostMap = nullptr;
			const float* adaptSpeed = nullptr;         // 391330 fGlobalEyeAdaptSpeedScale
			const float* adaptStrength = nullptr;      // 391333 fGlobalEyeAdaptStrengthScale
			const float* menuTimer = nullptr;          // 391327 fConstHDRAdaptTimerForMenu
			const float* bloomBoost = nullptr;         // 391315 fGlobalBloomThresholdBoost, map 391318
			const float* bloomBoostMap = nullptr;
			const bool* stopAt2 = nullptr;             // 391336: the luminance chain stops at 2x2
			const bool* worldMap = nullptr;            // 415052
			const bool* adaptOff = nullptr;            // 415051: no adaptation, and the chain goes to 1x1
			bool* adaptReset = nullptr;                // 415053: Sky::Update sets it, the HDR effect clears it
			const float* frameTime = nullptr;          // 390954
			const float* range = nullptr;              // 390973, the framebuffer range
			// TAA.
			bool* taaReset = nullptr;                  // 391591: ConfigureTAA and the loading menu set it
			const float* taaK = nullptr;               // 391592
			const float* taaBlend = nullptr;           // 391593, four floats
			const float* taaThreshold = nullptr;       // 391611 fTAAEffectThreshold
			// State the HDR effect keeps.
			std::int32_t* lumParity = nullptr;         // 415054
			RE::ImageSpaceTexture* adapted = nullptr;  // 391302, its target at +8 (391303)
			// The bloom blur's weights by radius (0x142033cf8: 0xF0 bytes per radius, a float4 per tap, the weight in x).
			const std::byte* blurWeights = nullptr;    // 391307 - 0xE8
			const bool* eof = nullptr;                 // 391055 gEnableEOFImageSpace
			const bool* hdr = nullptr;                 // 391301
			const bool* volumetric = nullptr;          // 414913
			RE::NiCamera** currentCamera = nullptr;    // 414580
			const std::uintptr_t* worldSceneGraph = nullptr;  // 415032, its camera at +0x128
			const std::uintptr_t* dofCamera = nullptr;  // 415007, the camera whose near and far the depth of field takes
			const std::uint32_t* frameCounter = nullptr;  // 411489
			const RE::BSGraphics::RenderTargetManager* targets = nullptr;  // 411451, the object itself
			// Engine functions: the VL settings and their colour, ApplyVL, the VL blur, the lens flare gather, the composites,
			// SetRenderTarget and SetCurrentDepthStencilTarget.
			std::uintptr_t (*vlSettings)() = nullptr;                                          // 107014
			void (*vlColour)(std::uintptr_t, float*, float*, float*) = nullptr;                // 107017
			std::uint32_t (*applyVl)(std::uintptr_t, std::uint32_t, std::uint32_t) = nullptr;  // 107193
			std::uint32_t (*blurVl)(std::uintptr_t, std::uint32_t, std::uint32_t, std::uint32_t) = nullptr;  // 107206
			void (*lensFlares)(RE::NiCamera*) = nullptr;                                       // 106988
			void (*composites)(void*, std::uintptr_t, std::uintptr_t) = nullptr;              // 105675
			void (*setTarget)(const void*, std::uint32_t, std::int32_t, std::uint32_t, bool) = nullptr;  // 77453
			void (*setDepth)(const void*, std::int32_t, std::uint32_t, bool) = nullptr;       // 77454
			std::uintptr_t eofCallSite = 0;            // 107148 + 0x1E7, a call to RenderEndOfFrameEffects that Upscaling and HDR hook
			// The slot effects.
			bool* refractionDrawn = nullptr;           // 415291 and 415292: refraction geometry was drawn; IsActive reads +1, Render clears both
			const std::int32_t* underwater = nullptr;  // 391008: 1 or 2 under water, which picks the depth of field's underwater forms
			// 415121 to 415127: the underwater fog the Fogged composites take. TESWaterSystem::Update writes them each update from the
			// current water type: its colour times a colour multiplier the update keeps, the multiplier's w, then the fog far, near and amount.
			std::array<const float*, 7> underwaterFog{};
			std::array<const float*, 7> dofCustom{};   // 415136 to 415142, the depth of field's custom range (mode bit 0x80)
			const bool* dofCompute = nullptr;          // 391684: the depth of field blurs with its compute shaders
			bool* underwaterMaskWritten = nullptr;     // 391616: the underwater mask was drawn; the depth of field's Render clears it
			// The full-screen blur and get hit.
			const float* blurCamera = nullptr;         // 415441: the world camera's values Main::RenderWorld keeps (three floats), (1, 1, 1) when reset
			const bool* blurCameraMoved = nullptr;     // 415422: the camera moved this frame; the full-screen blur then blurs at radius 2 or more
			const bool* blurCameraGate = nullptr;      // 414598: Main::RenderWorld tracks the camera for the blur
			const float* getHitScale = nullptr;        // 415419
			const float* getHitAmount = nullptr;       // 415420
			const float* timer = nullptr;              // 390953: the timer get hit's double vision turns with
			const float* worldMapDof = nullptr;        // 415301: the world map's blur row (four floats), which MapMenu writes
			bool ready = false;
		};

		Globals& G();

		void ResolveGlobals();
		inline constexpr float kDofEpsilon = 1.1920929e-07f;  // 0x1417afdc0, FLT_EPSILON

		/** @brief ImageSpaceManager +0xC8 to +0x15C: the blended ImageSpace data (HDR, cinematic, tint, fade, blurs, DoF). */
		inline constexpr std::uintptr_t kDataFirst = 0xC8, kDataEnd = 0x15C;

		/**
		* @brief The frame's inputs. Values only, no pointers. The game's part (GameInputs) comes from the snapshot in native mode and is
		* read at Renderer::Begin (A) and the post chain's entry (B) in guest mode. The rest is render state, read at A, B or the
		* end-of-frame entry.
		*/
		struct ImageSpaceFrame : GameInputs
		{
			bool readB = false;
			// A: target sizes, from the render target manager.
			std::array<std::pair<std::uint32_t, std::uint32_t>, RE::RENDER_TARGET::kTOTAL> sizes{};
			float ratioX = 1, ratioY = 1;
			bool locked = false;
			bool upsample = false;
			bool volumetric = false;          // B: VL is on and its effect is active
			std::array<float, 3> vlColour{};  // B
			// B.
			std::uint8_t slots = 0;          // active end-of-frame slots: the game's, and refraction, which turns on mid-frame
			std::uint32_t vlParity = 0;      // VL Render bumps the counter during the frame
			float cameraNear = 0, cameraFar = 0;  // the world camera, current at the end of frame
			std::array<float, 2> jitter{};   // CS's (PostChain::Jitter)
			std::array<bool, 5> dofSteps{};  // the depth of field's step flags (its +0x98 array): downsample, blur, composites 2 to 4
			float dofNear = 0, dofFar = 0;   // the camera RenderWorldPostProcess copies into the depth of field (+0x14C, +0x150)
			bool fullBlurAtLeast2 = false;   // the full-screen blur's camera test (Main::RenderWorld)
			// The end-of-frame entry: Upscaling's call-site hook turns TAA on just before it, and sets the dynamic resolution.
			bool taa = false;
			std::int32_t taaMode = 0;
			bool taaWater = false;

			float D(std::uintptr_t a_offset) const { return data[(a_offset - kDataFirst) / 4]; }
			std::pair<float, float> Size(std::int32_t a_target) const
			{
				if (a_target < 0 || a_target >= static_cast<std::int32_t>(sizes.size()))
					return { 1.0f, 1.0f };
				return { static_cast<float>(sizes[a_target].first), static_cast<float>(sizes[a_target].second) };
			}
			bool DynamicResolution() const { return !locked && (ratioX != 1.0f || ratioY != 1.0f); }
		};

		/**
		* @brief CS's post state: what the containers kept between frames. It starts each frame from the engine's copy at A, which CS's
		* write-back keeps current, so a frame whose family runs on the engine continues it.
		*/
		struct PostState
		{
			std::int32_t lumParity = 0;      // flips on the luminance chain's last level
			std::int32_t adaptTarget = -1;   // the adapted luminance's engine target, -1 for none
			bool resetPending = false;       // the adaptation reset
			std::int32_t taaParity = 0;      // TAA object +0x34
			bool operator==(const PostState&) const = default;
		};

		/** @brief A step CS stages: its key, group and rows, and a compute step's thread groups. */
		struct NativeStep
		{
			StepKey key;
			std::uint8_t group = 0;
			std::size_t effect = 0;
			NativeSteps::Rows rows;
			bool compute = false;
			std::array<std::uint32_t, 3> groups{};
			// A StepArea::Dynamic step draws in the dynamic-resolution part of its output. False for a composite whose selector is off:
			// its shader then reads the image unscaled, so it draws the whole output (SetLegacySelector).
			bool dynamicViewport = true;
		};

		struct Runtime
		{
			ImageSpaceFrame frame;
			PostState state;
			std::uint64_t frameNumber = UINT64_MAX;
			std::uint64_t staged = 0;
			// Per-family counts of frames run natively and on the engine path, for the log: hdr, eof, composites, post, then the
			// reflections, RenderSSAO's calls and the water blend.
			std::array<std::uint64_t, 7> native{}, engine{};
			std::uint64_t slotNative = 0, slotEngine = 0;  // slot effects staged natively, and run through the engine's RenderEffect
			std::uint8_t lastSlots = 0;  // the last B read's, for the log
			std::uint32_t adaptResets = 0;  // the snapshot's adaptation reset count the HDR effect last applied (native)
			// The snapshot's TAA reset count last applied, and whether the render frame taaResetFrame applies one (TaaResetDue, native).
			std::uint32_t taaResets = 0, taaResetsApplied = 0;
			std::uint64_t taaResetFrame = UINT64_MAX;
			bool taaResetNow = false;
			// Native: Main::RenderWorld's camera test for the full-screen blur, kept by CS per render (StepBlurCamera).
			std::array<float, 3> blurRotation{}, blurPosition{};
			bool blurMoved = false;
		};
		/**
		* @brief The snapshot's save screenshot count the end-of-frame effects copied last (native). Written by the render side, read by the
		* render side's due test and the capture on the game thread (Screenshots.cpp).
		*/
		extern std::atomic<std::uint32_t> g_saveShotsDone;

		/** @brief Done once, at the first frame with the ImageSpace manager (ImageSpace.cpp, after the hooks it checks). */
		void CheckForeignHooksOnce();

		Runtime& R();

		std::uintptr_t ManagerBase();

		template <class T>
		T& Field(std::uintptr_t a_object, std::uintptr_t a_offset)
		{
			return *reinterpret_cast<T*>(a_object + a_offset);
		}

		/** @brief The engine's state copy, which CS writes back. */
		PostState EngineState();

		/**
		* @brief The game's inputs guest reads at Renderer::Begin (A): the ImageSpace data, the HDR, adaptation and TAA settings, the
		* bloom's blur effects and the chain's switches. Native mode reads them in the snapshot capture.
		*/
		void ReadGameA(GameInputs& a_in);

		/**
		* @brief The game's inputs guest reads at the post chain's entry (B): the slots the game turns on, VL's activity, a save's
		* screenshot request, the frame counter and the slot effects' inputs. Native mode reads them in the snapshot capture.
		*/
		void ReadGameB(GameInputs& a_in);

		/** @brief The adopted snapshot's ImageSpace block in native mode, else null: guest reads the game at its hooks. */
		const Block* NativeBlock();

		/** @brief Read point A, Renderer::Begin: the game's inputs (native: the snapshot's) and the render state. Render owner. */
		void ReadA();

		/** @brief Read point B, RenderWorldPostProcess's entry: refraction's slot and the render state the frame wrote so far. Render owner. */
		void ReadB();

		/** @brief The end-of-frame entry: the TAA state Upscaling's call-site hook sets just before it. */
		void ReadEndOfFrame();

		/**
		* @brief Whether the frame holds what the chain's steps are drawn from: the game's inputs (ReadA and ReadB) and the registered
		* steps. Without them a_what is an error and draws nothing.
		*/
		bool HasFrame(std::string_view a_what);

		/** @brief Rows for a param effect, every id zero, laid out as BuildRows lays out the engine's. */
		NativeSteps::Rows RowsOf(std::size_t a_effect);

		/** @brief Rows an explicit setter copies as its struct: row r at register r. */
		NativeSteps::Rows ExplicitRows(std::uint32_t a_count);

		void SetId(NativeSteps::Rows& a_rows, std::uint32_t a_id, float a_x, float a_y = 0.0f, float a_z = 0.0f, float a_w = 0.0f);

		std::size_t EffectIndex(Effects::ImageSpaceEffectEnum a_effect);

		NativeStep Step(WorldScope a_scope, Effects::ImageSpaceEffectEnum a_effect, std::uint16_t a_variant, std::uint8_t a_group);

		/**
		* @brief The rows and thread groups of a pass of the engine's separable compute blur (AE 0x1414d40b0 and 0x1414d42d0, rows from
		* 0x1414d44d0), from a_input into a_output at the dynamic-resolution ratios a_rx and a_ry (1 when locked). a_grid is the shader's
		* GRIDSIZE_X or GRIDSIZE_Y.
		*/
		void SetBlurCs(NativeStep& a_step, std::pair<float, float> a_input, std::pair<float, float> a_output, float a_rx, float a_ry, bool a_vertical, std::uint32_t a_grid);

		/** @brief The VL composite (AE 107213) when VL is on. */
		std::vector<NativeStep> CompositeSteps(const ImageSpaceFrame& a_f);

		/** @brief Stages a predicted step as the frame's own, from its rows. False when the build the frame runs has no pass for it. */
		bool Stage(const NativeStep& a_step);

		/** @brief The shadow state's render targets as a container leaves them: a_target as RT0 (none for -1), nothing else bound. */
		void KeepTargets(std::int32_t a_target);

		/** @brief The native HDR effect from a_source into a_output, in its own scope, as the HDR effect's hook runs it. */
		void RunHdr(std::int32_t a_source, std::int32_t a_output);

		/**
		* @brief Native: the menu scene's HDR effect (UI3DSceneManager::Render's RenderEndOfFrameEffects with an override; AE 0x140972590),
		* staged with CS's rows into the menu composite's steps, through the tonemap call site as the world's. False without an override.
		*/
		bool RunMenuHdr(std::int32_t a_source, std::int32_t a_final);

		/**
		* @brief Native: the local map's ISLocalMap (LocalMapRenderer::Render's RenderEffect(0x62) from kLOCAL_MAP_SWAP into kLOCAL_MAP, AE
		* 0x140242e00), staged with CS's row into its menu composite step: param row 0 = (1 / width, 1 / height) of the local map's size.
		*/
		bool RunLocalMap(float a_texelX, float a_texelY);
	}

	/** @brief The HDR effect's hook: CS's in the world chain, the engine's container for a menu scene or under another mod's hook. */
	template <class Engine>
	void HdrFamily(void* a_effect, Engine&& a_engine)
	{
		using namespace NativePost;
		auto& chain = Chain();
		auto& r = R();
		if (chain.inEndOfFrame && Native(Family::kHdr)) {
			if (!HasFrame("the HDR effect"))
				return;
			// The effect's texture list names the source and the output (RenderEffect set them): texture 1 and texture 0.
			std::int32_t input = -1, output = -1;
			NativeSteps::TextureTargets(*static_cast<const RE::BSImagespaceShader*>(static_cast<const RE::ImageSpaceEffect*>(a_effect)), input, output);
			RunHdr(input >= 0 ? input : RE::RENDER_TARGET::kMAIN, output);
			return;
		}
		a_engine();
		if (chain.inEndOfFrame)
			r.state = EngineState();
	}

	namespace NativePost
	{
		/**
		* @brief The native end-of-frame effects (AE 105674) from a_source into a_final. CS routes the frame and stages the HDR effect, TAA,
		* the screenshot copy, the upsample and the slot effects from the snapshot. A slot another mod hooks goes through the engine's
		* RenderEffect. A slot CS has no steps for is an error, and the image goes past it.
		*/
		void RunEndOfFrame(std::int32_t a_source, std::int32_t a_final);
		/**
		* @brief RenderWorldPostProcess's body (AE 107148), without the engine's container. Its side effects are written back: the current
		* camera, the depth of field's near and far, the unbound targets. VL goes to the apply and blur functions CS's ORG VL detours, the
		* lens flare gather stays the engine's, and the end-of-frame effects are called through their call site's current target, so
		* Upscaling's, HDR Display's and any other hook there run in their order. Render owner.
		*/
		void RunBody(std::uint32_t a_target);

		/**
		* @brief Native: RenderPostProcess (SE 100430, AE 107148) driven by CS. The engine's function is not entered: CS calls its points in
		* its order, with no flush and no render-target, depth-of-field or camera writes (nothing native reads them): VL's apply and blur, the
		* lens flares (CS's port of the gather, LensFlares.cpp), the pre-tonemap composites and the end-of-frame effects through their call
		* site, so the hooks there run in their order. Render owner.
		*/
		void RunNativeBody(std::uint32_t a_target);
	}

	/** @brief The world chain's end-of-frame effects: CS's, or the engine's under another mod's hook. Between OnEndOfFrame's begin and end. */
	template <class Engine>
	void EofFamily(std::int32_t a_source, std::int32_t a_final, Engine&& a_engine)
	{
		using namespace NativePost;
		auto& r = R();
		ReadEndOfFrame();
		if (Native(Family::kEof)) {
			if (HasFrame("the end-of-frame effects"))
				RunEndOfFrame(a_source, a_final);
			return;
		}
		++r.engine[1];
		a_engine();
		r.state = EngineState();
	}

	/**
	* @brief The pre-tonemap composites: CS's, or the engine's under another mod's hook. The engine's indirect lighting and image-based
	* lens flares have no steps: either one on is an error.
	*/
	template <class Engine>
	void CompositesFamily(Engine&& a_engine)
	{
		using namespace NativePost;
		auto& r = R();
		if (Native(Family::kComposites)) {
			if (!HasFrame("the pre-tonemap composites"))
				return;
			if (r.frame.sil || r.frame.iblf)
				Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Post,
					fmt::format("{} on, which no graph mode draws", r.frame.sil ? "the engine's screen-space indirect lighting (SIL) is" :
																				  "the engine's image-based lens flares (ToggleIBLF) are"));
			EnterScope(ScopeKind::Composites);
			{
				const ChainCompositesGuard chain;
				for (const auto& step : CompositeSteps(r.frame))
					Stage(step);
				LeaveScope();
			}
			// The composite (AE 107213) unbinds its target and resets the blend mode.
			KeepTargets(-1);
			auto& shadow = RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData();
			if (shadow.alphaBlendMode != 0) {
				shadow.alphaBlendMode = 0;
				shadow.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
			}
			++r.native[2];
			return;
		}
		a_engine();
	}

	namespace NativePost
	{
		/**
		* @brief Why a CS-detoured container holds another mod's hook, or empty: its entry must lead to CS's module, and the original code
		* CS's detour calls (a_original) must not start with a jump out of the game.
		*/
		std::string ForeignAt(std::string_view a_name, std::uintptr_t a_entry, std::uintptr_t a_original);

		/** @brief Why an effect's vtable slot is not the engine's function a_expected, or empty. */
		std::string ForeignSlot(std::string_view a_name, const void* a_object, std::uint32_t a_slot, std::uintptr_t a_expected);
		/** @brief The lens flares' game inputs. Game thread (the snapshot capture). */
		LensFlareInputs ReadLensFlares();

		/**
		* @brief Native: the lens flare gather (SE 100274, AE 106988) from the snapshot: the visibility pass over the frame's flare texels,
		* then each visible flare's sprites (the sun's first, then the light set's lights with lens flare data), staged as the lens flare
		* steps. Render owner, inside the world post chain.
		*/
		void RunLensFlares();

		/**
		* @brief The screenshot function records its file instead of saving the engine's target. Test commands that ask as the game does: "call imagespace.printscreen" (PrintScreen's request), "call imagespace.save=quick|auto"
		* (the save request pump's quicksave or autosave, both of which wait for a save screenshot).
		*/
		void InstallScreenshots();

		/**
		* @brief Game thread, in a snapshot's capture: PrintScreen's request (MenuControls' screenshot handler +0x10, which Main::DrawFrame
		* would consume after the capture) and the files asked for since the last capture; in native mode also the save screenshot
		* handshake.
		*/
		void CaptureScreenshots(Block& a_block);

		/** @brief Render owner, each render frame's Begin (both graph modes): the snapshot's new vanilla screenshots go to the Screenshot feature. */
		void RenderScreenshots();
		/** @brief The engine globals the deferred families read and write, resolved once at Install. The comments give the AE ids. */
		struct WorldGlobals
		{
			RE::NiCamera** ssrCamera = nullptr;  // 415058: the reflections pass keeps the world camera here for its ray march
			const bool* ssrBlur = nullptr;       // 415059: the reflections are blurred (kSSR), else the composite reads kSSR_RAW
			const bool* ssrDownsample = nullptr;  // 391448: the ray march reads a downsampled normals mask
			const std::int32_t* ssrDivider = nullptr;  // 391287: the mask's divider; 4 downsamples with the compute shader
			std::array<const float*, 3> ssrRay{};  // 391433, 391436, 391442: the ray march's thickness, radius and alpha weight
			// RenderSSAO's settings: 415060 to 415066 (the raw AO's power, its z row, radius, two more rows, the contrast, camera Z's w).
			const float* saoPower = nullptr;
			const float* saoBias = nullptr;
			const float* saoRadius = nullptr;
			const float* saoRow3x = nullptr;
			const float* saoRow3z = nullptr;
			const float* saoContrast = nullptr;
			const float* saoCameraZw = nullptr;
			const bool* saoHalf = nullptr;          // 415067: the raw AO and its blur at half size
			const bool* saoContrastOn = nullptr;    // 415069
			const bool* saoFog = nullptr;           // 415070: ToggleFog; the composite fogs with the portal graph's fog
			bool* saoReflections = nullptr;         // 415072: Main::RenderWorld copies the reflections' activity here before the composite
			const std::uint32_t* saoLevels = nullptr;  // 415050
			const bool* saoTemporal = nullptr;      // 391450
			const bool* improvedSnow = nullptr;     // 391105 bEnableImprovedSnow
			// The snow sparkles (391479 to 391524) and two reflection settings of the composite's last row (391424, 391445).
			const bool* sparkleToggle = nullptr;    // 391479
			const bool* sparkleOnly = nullptr;      // 391482
			std::array<const float*, 6> sparkle{};  // 391485, 391488, 391491, 391494, 391497, 391500
			const bool* sparkleNoAo = nullptr;      // 391503
			const float* sparkleMaxDistance = nullptr;  // 391506
			const bool* sparkleNoise = nullptr;     // 391509 bUsePrecomputedNoise
			const float* sparkleShadow = nullptr;   // 391512
			const std::int32_t* sparkleColourMode = nullptr;  // 391515
			std::array<const float*, 3> sparkleColour{};  // 391518, 391521, 391524
			const float* ssrCompositeA = nullptr;   // 391424
			const float* ssrCompositeB = nullptr;   // 391445
			const std::int32_t* portalIndex = nullptr;  // 390982
			std::uintptr_t (*portalFog)(std::int32_t) = nullptr;  // 105637: the portal graph's fog property, or null
			// BSGraphics::State's camera data for a camera and jitter flag (77507), and the State object.
			std::uintptr_t (*cameraData)(void*, const RE::NiCamera*, bool) = nullptr;
			// BSShaderManager::State (390951). Its first word is shadowSceneNode[0], whose sunShadowDirLight (+0x210) and sunLight (+0x200)
			// the rows read. CommonLib's State::GetSingleton() returns the same object.
			const std::uintptr_t* shaderState = nullptr;
		};

		WorldGlobals& WG();

		void ResolveWorldGlobals();

		/** @brief The reflections pass's and RenderSSAO's settings. Native mode reads them in the snapshot capture; guest at their hooks. */
		WorldSettings ReadWorldSettings();

		/**
		* @brief The ImageSpace block, in the snapshot capture (game thread). In a native world snapshot it also takes the adaptation reset
		* Sky::Update asks for, which the HDR effect cleared when it ran, unless another mod keeps the HDR effect on the engine. In any
		* native snapshot it takes TAA's reset, which TAA's helper cleared, unless another mod keeps the end-of-frame effects on the engine.
		*/
		void CaptureBlock(Snapshot::Builder& a_builder);

		/** @brief ImageSpace::TaaResetDue: the first native world render after the snapshot's TAA reset count moved. Render owner. */
		bool TaaResetDue();

		/** @brief Writes raw bits into row a_row, as the engine copies an int into its float rows. */
		void SetBits(NativeSteps::Rows& a_rows, std::uint32_t a_row, std::uint32_t a_column, std::uint32_t a_bits);

		/**
		* @brief Main::RenderWorld's copy of kMAIN into kSNOW_SWAP (ISCopySubRegionCS, AE 107219 / 107221 / 107217): the region from (0, 0)
		* at the render target manager's size, which is kMAIN's shape in the adopted revision, to (0, 0). Its block is the region and the
		* destination as integers; one group per 8x8 pixels.
		*/
		NativeStep SnowCopyStep();

		/** @brief Whether a deferred family's container is replaced now: CS draws the world steps and no other mod hooks it. Render owner. */
		bool WorldNative(std::uint8_t a_family);

		/** @brief Stages a_steps in one scope of a_kind. */
		void StageScope(ScopeKind a_kind, const std::vector<NativeStep>& a_steps);

		/**
		* @brief The reflections pass without its container. Write-back: the State's camera data for the world camera (the pass sets it
		* for what follows in RenderPreResolve), the camera and normals target it keeps, its drawn flag, and the targets it leaves unbound.
		*/
		void RunReflections();

		/**
		* @brief RenderSSAO without its container. The first call bumps the SAO counter (+0x54) and leaves kSAO bound; the composite leaves
		* its destination bound with the main depth target. Returns a_destination, as the engine does.
		*/
		std::uint64_t RunSsao(void* a_helper, bool a_composite, std::uint64_t a_destination);

		/**
		* @brief The water blend without its container: the clear request, then the blend into a_destination and the water history of the
		* frame's parity. Write-back: no targets bound, depth test off, blend mode 0 and write mode 1, as it leaves them. Returns the target
		* the frame continues in: a_source when the blend is off.
		*/
		std::int32_t RunWaterBlend(void* a_blend, std::int32_t a_source, std::int32_t a_destination);
	}

	namespace NativeStart
	{
		void Stage(const Native::WaterEffects::Work& a_work);
	}
}
