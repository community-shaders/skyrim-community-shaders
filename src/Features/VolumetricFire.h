#pragma once

#include "Buffer.h"
#include "Feature.h"

#include <atomic>
#include <deque>
#include <future>
#include <mutex>
#include <unordered_set>

/**
 * @brief Volumetric Fire: nearby fires drawn as ray-marched, animated 3D volumes instead of flat flame cards.
 *
 * A fire kind is a baked, looping volume (one BC1 3D texture per frame: temperature, flames and smoke density; the shader
 * blends neighbouring frames) plus a json of its size, frame rate and look, under Data\Shaders\VolumetricFire\<Kind>\, a
 * separate data download: with none installed the feature does nothing. A kind's frames are loaded (on a worker thread)
 * when a fire of that kind is in range and released when none has been for a while. Each frame the loaded references whose
 * model matches a kind are found near the camera; their flame cards (effect-shader geometry with the kind's flame texture)
 * are hidden while the volume draws in their place, and shown again beyond the draw distance, so distant fires keep the
 * mesh's own flames. The volumes are marched after the deferred composite, against the scene depth, and blended into the
 * HDR main target (emission added, the scene behind dimmed by the smoke) before upscaling and post-processing.
 */
struct VolumetricFire : Feature
{
	virtual inline std::string GetName() override { return "Volumetric Fire"; }
	virtual std::string GetDisplayName() override { return T("feature.volumetric_fire.name", "Volumetric Fire"); }
	virtual inline std::string GetShortName() override { return "VolumetricFire"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.volumetric_fire.description", "Draws nearby fires as animated, ray-marched volumes of flame and smoke instead of flat flame cards."),
			{ T("feature.volumetric_fire.key_feature_1", "Baked fire simulations played as looping 3D volumes"),
				T("feature.volumetric_fire.key_feature_2", "Flame colour from temperature, self-shadowed smoke lit by the flames"),
				T("feature.volumetric_fire.key_feature_3", "Distant fires keep their mesh flames"),
				T("feature.volumetric_fire.key_feature_4", "Not available in VR yet: the fires are drawn for one view") }
		};
	}

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void GameReset() override;
	virtual void DataLoaded() override;

	/** @brief Finds the fires, hides their flame cards and draws their volumes; called after the deferred composite. */
	void DrawFires();

	struct Settings
	{
		bool Enabled = true;
		float MaxDistance = 2500.0f;    // game units: fires beyond this keep their mesh flames
		int Quality = 1;                // 0 low, 1 medium, 2 high, 3 ultra: the march step and the step limit
		int MaxFires = 16;              // the nearest fires drawn
		float Intensity = 0.19f;        // emission gain (all kinds): the fire's light about vanilla's at the same view
		float CoreBoost = 1.5f;         // extra emission in the hottest, lowest part of the flames (the hot core); 0 = none
		float Highlight = 1.5f;         // the brightest a pixel of fire gets (max channel, soft): keeps the core yellow, not white
		float SizeScale = 0.8f;         // the volume's size against the flame cards it replaces
		int MaxSmallFires = 32;         // torches / sconces: a separate, cheaper budget
		float SmallDistance = 1500.0f;  // torches farther than this keep their cards
		float IndoorSmoke = 0.35f;      // the smoke's density indoors (a hall fills with a red curtain otherwise)
		float TopFade = 0.55f;          // the box height (0..1) where the flames and smoke start fading out
		bool HideFlameCards = true;     // hide the replaced flame cards while the volume draws
		float FlameOpacity = 1.0f;      // the kinds' flame absorption (FlameAbsorb, CoolAbsorb) scaled: 0 = see-through flames
		float DarkShading = 1.0f;       // the cool flame's extra absorption (CoolAbsorb) scaled: darker tongues against a bright scene
	} settings;

	// one fire kind: its look from Data\Shaders\VolumetricFire\<Kind>\<Kind>.json (read at start), its frames loaded on demand
	struct Kind
	{
		using Frames = std::vector<winrt::com_ptr<ID3D11ShaderResourceView>>;
		std::string name;
		std::filesystem::path dir;
		int frameCount = 0;           // frames in the data (frame_000.dds ...)
		Frames frames;                // resident frames: empty until a fire of this kind is in range
		std::future<Frames> pending;  // the worker loading them
		bool failed = false;          // a load failed: not retried until the kinds are read again
		uint32_t lastWanted = 0;      // frameIndex when a fire of this kind last wanted to draw
		size_t bytes = 0;             // video memory of the resident frames
		float fps = 60.0f;
		float3 sizeUnits = { 220.0f, 220.0f, 370.0f };  // box size at scale 1 (game units)
		float3 originUnits = { 0.0f, 0.0f, 0.0f };      // box bottom-centre offset from the anchor (game units, at scale 1)
		float refFlameRadius = 50.0f;                   // the flame cards' bound radius that maps to scale 1
		float anchorDrop = 0.8f;                        // anchor = card bound centre - anchorDrop x radius (z)
		bool line = false;                              // a piece of a line of fire: tiled along a long footprint (its Y axis)
		bool isSmall = false;                           // a torch / sconce flame: sized by the flame's height, its own budget
		float refFlameHeight = 33.0f;                   // small kinds: the visible flame's height (units) at scale 1
		float refWidth = 40.0f;                         // line kinds: the flames' width (units) at scale 1
		// where the flames sit in the box (0..1 of its height, from the baked volume): below flameBase the box is empty, above
		// flameTop only smoke. A fuel-anchored volume puts flameBase on the fuel top and flameTop at the original flame's top
		float flameBase = 0.0f;
		float flameTop = -1.0f;  // < 0 = the old shares (kFlameShare round, 0.5 line)
		float3 resolution = { 64.0f, 64.0f, 128.0f };
		float flamePeak = 1.0f, densityPeak = 1.0f;
		float voxelCm = 1.0f;               // the source voxel (cm): the look's per-cm values
		std::vector<float4> gradient;       // t, linear rgb
		float4 p[8]{};                      // the look, packed as the shader's P0..P7
		float3 cool{ 0.0f, 0.05f, 0.35f };  // CoolAbsorb (per cm at flame 1), CoolLo, CoolHi: the dark shading
	};

	struct alignas(16) FireCB
	{
		float4 BoxCenter;  // xyz camera-relative bottom-centre of the box, w = yaw cos
		float4 BoxSize;    // xyz size (game units), w = yaw sin
		float4 VolRes;     // xyz voxels, w = source cm per game unit (at this fire's scale)
		float4 Screen;     // xy dynamic-resolution size, zw 1 / that
		float4 P[11];      // P8: x highlight limit, yzw tint; P9: x top fade start, y smoke scale, z/w fade at the y=0 / y=1 end;
						   // P10: CoolAbsorb, CoolLo, CoolHi, coarsest mip
		float4 Grad[16];
		float4 Misc;  // x gradient stops, y blend toward the next frame, z show bounds, w noise frame
	};
	STATIC_ASSERT_ALIGNAS_16(FireCB);

	// a fire reference found near the camera: its flame cards (found from the cards themselves - effect-shader geometry with
	// a known flame texture, or a palette-mapped scrolling card named as a flame - never from a list of meshes) and the
	// mapping data read off them
	struct Tracked
	{
		RE::ObjectRefHandle ref;
		// observers only - the game owns its scene graph: holding NiPointers kept an unloaded cell's 3D alive and its last
		// release (and so its destruction) then ran inside our draw. Valid only while ref->Get3D() == root (Alive())
		RE::NiAVObject* root = nullptr;  // the reference's 3D when found (a new 3D = found again)
		std::vector<RE::NiAVObject*> cards;
		// other flame-named effect shapes (a pit's log-hugging flame mesh on a texture outside FlameTextures): not measured,
		// only hidden with the cards where the volume is drawn
		std::vector<RE::NiAVObject*> extraFlames;
		std::vector<RE::NiAVObject*> bed;  // the burning wood / coals the flames sit on (vanilla meshes): the volume's floor
		bool particleCards = false;        // a flame is a particle emitter: its bound is where the particles fly, not the fire
		uint32_t kind = 0;
		float phase = 0.0f;                  // seconds: each fire starts at its own point of the loop
		float speed = 1.0f;                  // from the cards' scroll controllers' frequency
		float gain = 1.0f;                   // from the cards' emissive colour x scale
		float3 tint = { 1.0f, 1.0f, 1.0f };  // the cards' emissive hue, lightly
		bool tooSmall = false;               // torch / candle sized: drawn with a small kind if one is installed
		bool hidden = false;

		// the fuel probe (log + debug box only, no change to the drawing): the wood / coal this fire burns on, read from the
		// loaded geometry once (world space - references do not move)
		struct Fuel
		{
			enum class How : uint8_t
			{
				kNone,
				kOwnWood,
				kNeighbourWood,
				kOwnCoal,
				kNeighbourCoal,
				kFoot,
				kSmall
			};
			How how = How::kNone;
			bool done = false;
			uint8_t tries = 0;
			uint32_t nextFrame = 0;
			RE::FormID fuelRef = 0;                   // the reference whose 3D holds the fuel (0: none)
			RE::NiPoint3 lo{}, hi{};                  // the fuel's world box (vertices, or bounds as the fallback)
			float topZ = 0.0f;                        // the fuel's top surface: 80th percentile of its vertex z
			float flameTop = 0.0f, flameFoot = 0.0f;  // the flame cards' highest and lowest point (world z)
			RE::NiPoint3 flameLo{}, flameHi{};        // the flame cards' world box
			uint8_t flameSamples = 0;                 // particle flames: samples of their height taken after the probe (kept: the max)
		} fuel;
		bool grouped = false;  // drawn as part of a fuel group this frame (not by the per-fire path)
	};

	// the detection data (Data/Shaders/VolumetricFire/Detection.ini, optional): new fire meshes need no per-mod patch
	struct Detection
	{
		std::vector<std::string> flameTextures = { "fireatlas", "gradflame" };                                // source / palette texture substrings
		std::vector<std::string> ignore = { "magic/", "actors/", "weapons/" };                                // model substrings never treated as fire
		std::vector<std::string> flameNames = { "flame", "fire" };                                            // shape / parent names for the scroller rule
		std::vector<std::string> ignoreNames = { "glow", "coal", "ember", "smoke" };                          // never flames, whatever the rule
		std::vector<std::string> ignoreTextures = { "vaportile", "smoke", "glow" };                           // haze / smoke / glow cards stay as they are
		std::vector<std::string> smallPatterns = { "fireatlas06t", "torch", "candle", "lantern", "sconce" };  // torch-sized fires
		bool scrollerRule = true;                                                                             // a palette-mapped effect card with a float controller and a flame name
		float minFlameHeight = 40.0f;                                                                         // smaller fires (torches, candles) are logged, not drawn
		float tileRatio = 1.8f;                                                                               // a footprint this many times longer than wide is tiled
		int maxTiles = 6;
		std::vector<std::pair<std::string, float2>> overrides;                           // texture substring -> (gain, speed)
		std::vector<std::string> hearthPatterns = { "fireplace", "firepit", "hearth" };  // model substrings drawn with the line kind
		float hearthRatio = 1.4f;                                                        // or a footprint this many times longer than tall
		float smallHeightPerRadius = 0.85f;                                              // a single torch card's bound is its diagonal: the flame is this x its radius
		// [Fuel]: the fuel probe (what a fire burns on)
		std::vector<std::string> fuelNames = { "log", "wood", "firewood", "branch", "deadwood", "book" };  // wood tier (shape names)
		std::vector<std::string> coalNames = { "coal", "ember", "ash" };                                   // coal tier (shape names)
		std::vector<std::string> fuelExclude = { "rock", "stone", "collision", "flame", "smoke", "glow", "warp", "flash", "splash" };
		bool fuelProbe = true;          // log each fire's fuel shapes in detail (the fuel and group lines are always logged)
		bool fuelBoxes = false;         // draw outline boxes (fuel: green / orange, volume: cyan) - a debug view
		float heightCap = 1.2f;         // the volume no taller than this x the fuel footprint's width
		float widthCap = 1.5f;          // a round kind's flames no wider than this x the fuel footprint's width
		float flameVisible = 0.6f;      // the visible share of the original flame cards' height (their bounds hold transparent tips)
		float neighbourReach = 160.0f;  // game units searched around the fire for a neighbour's fuel
		float mergeGap = 16.0f;         // fires whose fuel footprints overlap or lie this close (XY) ...
		float mergeTop = 48.0f;         // ... with fuel tops this close (z) are one fire: one volume
	} detection;

	std::vector<Kind> kinds;
	std::unordered_map<RE::FormID, Tracked> tracked;     // by reference FormID
	std::unordered_map<RE::FormID, bool> baseHasFlames;  // base form -> its 3D carries flame cards (found once per base)
	std::unordered_set<RE::FormID> logged;               // references already written to the log
	std::unordered_set<RE::FormID> drawLogged;           // references whose first draw (size, anchor) is logged
	std::unordered_set<std::string> groupLogged;         // fuel-probe group lines already written (by content)
	std::unordered_map<RE::FormID, uint8_t> baseFuel;    // base form -> fuel tiers in its 3D (1 wood, 2 coal; found once per base)
	uint32_t scanCountdown = 0;

	// references to (re)check: queued when their 3D loads or unloads (the game's object-loaded event) and by one sweep of
	// the loaded cells after a load or when the feature is switched on; worked off a slice per frame (a time budget), so
	// a crowded hall costs no frame a full scan
	struct LoadSink : RE::BSTEventSink<RE::TESObjectLoadedEvent>
	{
		VolumetricFire* owner = nullptr;
		RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override;
	} loadSink;
	std::mutex incomingLock;
	std::vector<RE::FormID> incoming;                    // from the event (any thread), moved to work on the render thread
	std::deque<RE::FormID> work;                         // references still to check
	std::vector<std::pair<RE::FormID, uint32_t>> retry;  // 3D attached but not placed yet: checked again after a few frames
	uint32_t frameIndex = 0;
	bool needSweep = true;
	std::unordered_map<RE::FormID, uint8_t> noRootTries;  // loaded without its 3D yet (AE sends the event earlier): tried again
	RE::TESObjectCELL* lastCell = nullptr;                // compared only, never dereferenced: an interior <-> exterior change sweeps
	uint32_t idleSweepFrames = 0;                         // a quiet re-sweep now and then: fires placed during play send no usable event on AE
	double clockSeconds = 0.0;
	int drawnLastFrame = 0;
	bool kindsLoaded = false;
	std::atomic<bool> listening = false;  // the object-loaded event is queued only while fires can draw (enabled, kinds installed)

	eastl::unique_ptr<ConstantBuffer> fireCB = nullptr;
	winrt::com_ptr<ID3D11VertexShader> fireVS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> firePS = nullptr;
	winrt::com_ptr<ID3D11SamplerState> volumeSampler = nullptr;
	winrt::com_ptr<ID3D11BlendState> blendState = nullptr;
	winrt::com_ptr<ID3D11RasterizerState> rasterState = nullptr;
	winrt::com_ptr<ID3D11DepthStencilState> depthState = nullptr;

private:
	void LoadKinds();
	bool KindReady(uint32_t a_kind);  // the kind's frames resident (true), or their load started / still running (false)
	void ReleaseKinds(bool a_idleOnly);
	void CompileShaders();
	void ScanFires();
	void Sweep();
	void CheckTracked();
	bool Classify(RE::FormID a_id, int& a_newBases);
	void SetCardsHidden(Tracked& a_fire, bool a_hidden);
	static bool Alive(const Tracked& a_fire);
	void UnhideAll();
	void LoadDetection();
	bool FindCards(RE::NiAVObject* a_root, Tracked& a_fire, std::string& a_found);
	void ProbeFuel(RE::FormID a_id, Tracked& a_fire);
	void ProbeAll(const RE::NiPoint3& a_eye);
	struct ProbeBox
	{
		RE::NiPoint3 lo, hi;
		float3 colour;
	};
	// fires on the same fuel (footprints overlapping or within mergeGap, tops within mergeTop, transitively): one volume
	struct Group
	{
		std::vector<std::pair<RE::FormID, Tracked*>> members;                              // sorted by FormID
		RE::NiPoint3 lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };  // the fuel footprint (world)
		float top = -FLT_MAX;                                                              // the fuel's top surface (the merge test)
		float foot = FLT_MAX;                                                              // the lowest original flame foot
		float base = 0.0f;                                                                 // the flames' root: the middle of the fuel pile (not below the original flames' foot)
		float flameTop = -FLT_MAX;                                                         // the tallest original flame's top (measured once per fire)
		float height = 1.0f;                                                               // the visible flames' height (capped)
		Tracked::Fuel::How how = Tracked::Fuel::How::kFoot;
	};
	std::vector<Group> BuildGroups(const RE::NiPoint3& a_eye, std::vector<ProbeBox>& a_boxes);
	std::unordered_map<std::string, uint32_t> groupLineCount;  // group lines logged per group key (a volume that keeps changing logs again, capped)
	size_t groupsLastFrame = 0;
	std::unordered_set<std::string> effectsLogged;  // models whose effect shapes were listed (what is hidden and why)
};
