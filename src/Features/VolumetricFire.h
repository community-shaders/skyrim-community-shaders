#pragma once

#include "Buffer.h"
#include "Feature.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

/**
 * @brief Volumetric Fire: nearby fires drawn as ray-marched, animated 3D volumes instead of flat flame cards.
 *
 * Where each volume goes is data: FireMeshes.json (with the fire data) has a row per fire mesh - the volumes in the mesh's
 * own space - and the reference's own transform places them, once, when its 3D loads. A mesh with no row is measured from
 * its flame cards, also once, and logged so a row can be added.
 *
 * A fire kind is a baked, looping volume (one BC1 3D texture per frame: temperature, flames and smoke density; the shader
 * blends neighbouring frames) plus a json of its size, frame rate and look, under Data\Shaders\VolumetricFire\<Kind>\, a
 * separate data download: with none installed the feature does nothing. A kind's frames are loaded (on a worker thread)
 * when a fire of that kind is in range and released when none has been for a while. Each frame the loaded references whose
 * model matches a kind are found near the camera; their flame cards (effect-shader geometry with the kind's flame texture)
 * are hidden while the volume draws in their place, and shown again beyond the draw distance, so distant fires keep the
 * mesh's own flames. The volumes are marched after the deferred composite, against the scene depth, and blended into the
 * HDR main target (emission added, the scene behind dimmed by the smoke) before upscaling and post-processing.
 *
 * The translated look (the default, with the Translated kind installed): a table row's "look" is the mesh's own flame card -
 * its texture, palette, texture window, scroll and vertex colour ramps, read offline - and the volume is that card extruded
 * toward the camera inside a round, tapering envelope, sampling the textures the game already has loaded for the card, so
 * each fire keeps its own flame (vanilla, Embers XD, any mod's) and needs no frames.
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
	/** @brief Installs the 3D-attach hook that queues a placed or enabled fire the frame its 3D is set. */
	virtual void PostPostLoad() override;

	/** @brief Finds the fires, hides their flame cards and draws their volumes; called after the deferred composite. */
	void DrawFires();

	struct Settings
	{
		bool Enabled = true;
		float MaxDistance = 2500.0f;  // game units: fires beyond this keep their mesh flames
		int Quality = 1;              // 0 low, 1 medium, 2 high, 3 ultra: the march step and the step limit
		// the nearest fires drawn. A hall's every fire fits (Dragonsreach with Embers XD: about 20 fires, 70 volumes): a
		// budget that cut through it swapped fires 800-1800 units away between volume and mesh flames while walking.
		// A far fire costs little (its march covers few pixels)
		int MaxFires = 32;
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
		// the scene's budget (fires, not torches): volumes drawn, and the screen they cover (in screens, at Medium's step; a
		// finer quality counts more) - the nearest fires first, the rest keep their mesh flames
		int MaxVolumes = 96;

		bool HalfResolution = true;  // march at half resolution, then a depth-aware upsample onto the scene
		// draw each fire's OWN flame as a volume (its cards' texture, palette, colour ramps and scroll, from FireMeshes.json)
		// instead of a baked fire kind; needs the Translated kind (Translated\Translated.json) in the fire data
		bool Translated = true;
		// debug, the kitchen spike bisect (set live): 0 off, 1 a translated fire's draw binds no card textures, 2 a translated
		// fire is not drawn (its textures still looked up, its stamps kept)
		int SpikeBisect = 0;
	} settings;

	// one fire kind: its look from Data\Shaders\VolumetricFire\<Kind>\<Kind>.json (read at start), its frames loaded on demand
	struct Kind
	{
		using Frames = std::vector<winrt::com_ptr<ID3D11ShaderResourceView>>;
		std::string name;
		std::filesystem::path dir;
		int frameCount = 0;  // frames in the data (frame_000.dds ...)
		int priority = 0;    // its pack's priority: a kind of the same name in a higher pack wins
		std::string pack;
		// what the worker hands back: the frames and the optional channels it could load whole (a channel with a missing
		// frame is dropped, the baked frames kept)
		struct Loaded
		{
			Frames frames;
			bool aux = false, colour = false;
		};
		Frames frames;                                         // resident frames: empty until a fire of this kind is in range
		std::future<Loaded> pending;                           // the worker loading them
		bool failed = false;                                   // a load failed: not retried until the kinds are read again
		uint32_t lastWanted = 0;                               // frameIndex when a fire of this kind last wanted to draw
		std::chrono::steady_clock::time_point lastWantedAt{};  // and when, in time: a kind stays resident kReleaseSeconds after
		size_t bytes = 0;                                      // video memory of the resident frames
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
		// flameTop only smoke
		float flameBase = 0.0f;
		float flameTop = -1.0f;  // < 0 = the old shares (kFlameShare round, 0.5 line)
		float3 resolution = { 64.0f, 64.0f, 128.0f };
		float flamePeak = 1.0f, densityPeak = 1.0f;
		float voxelCm = 1.0f;               // the source voxel (cm): the look's per-cm values
		std::vector<float4> gradient;       // t, linear rgb
		float4 p[8]{};                      // the look, packed as the shader's P0..P7
		float3 cool{ 0.0f, 0.05f, 0.35f };  // CoolAbsorb (per cm at flame 1), CoolLo, CoolHi: the dark shading
		// the plain look ("plainLook" in the kind's json): the baked fire's own math as its source renderer draws it - no top
		// fade, cool tint or fade, hot core, highlight limit or card tint; its look values are calibrated for exactly that
		bool plain = false;
		// the translated kind ("translated": true): no frames - each fire's own flame cards are drawn as the volume (TranslatedPS)
		// with these values: emission, absorption, cool absorption, the envelope's taper; and the second card layer's weight
		bool translated = false;
		// optional channels per frame (EmberGen's other grids): aux_###.dds (rgb velocity, a fuel) and colour_###.dds (rgb),
		// loaded with the frames into Frames after them: [0, frameCount) frames, then aux, then colour
		bool hasAux = false, hasColour = false;
		float velocityMax = 0.0f;  // voxels per second at the aux channel's ends
		float fuelGlow = 0.0f;
		float colourMix = 1.0f;
		// colour by temperature: the gradient (default) or a blackbody; Kelvin at temperature 0 / 1, the gradient's share kept
		bool blackbody = false;
		float2 kelvin{ 800.0f, 2400.0f };
		float gradientShare = 0.0f;
		// the detail motion on the flame tips: displacement (voxels), noise cell (voxels), upward scroll (cells / s), the
		// height band it ramps in over, the flow period (s, along the velocity), a second octave
		float turbulence = 0.0f, turbulenceScale = 8.0f, turbulenceSpeed = 0.6f, turbulenceStart = 0.25f, turbulenceFull = 0.7f, flowPeriod = 1.5f;
		bool turbulenceOctave = false;
		float softness = 0.0f;    // the tips and thin edges fade out softly (0 = as baked)
		float highlight = -1.0f;  // the highlight roll-off's limit for this kind (< 0 = the user's Highlight Limit)
		float4 translatedLook{ 2.2f, 1.6f, 2.0f, 0.65f };
		float secondWeight = 0.3f;
	};

	static constexpr int kMaxCopies = 12;  // copies of one fire marched together (the shader's kMaxCopies)

	struct alignas(16) FireCB
	{
		float4 BoxCenter;  // xyz camera-relative bottom-centre of the box, w = yaw cos
		float4 BoxSize;    // xyz size (game units), w = yaw sin
		float4 VolRes;     // xyz voxels, w = source cm per game unit (at this fire's scale)
		float4 Screen;     // xy dynamic-resolution size, zw 1 / that
		float4 P[12];      // P8: x highlight limit, yzw tint; P9: x top fade start, y smoke scale, z/w fade at the y=0 / y=1 end;
						   // P10: CoolAbsorb, CoolLo, CoolHi, coarsest mip; P11: x plain look
		float4 Grad[16];
		float4 Misc;  // x gradient stops, y blend toward the next frame, z show bounds, w noise frame
		// a fire's copies, marched together in one box: bottom centre (camera-relative) + yaw cos, size + yaw sin, x source cm
		// per game unit, y brightness
		float4 CopyA[kMaxCopies];
		float4 CopyB[kMaxCopies];
		float4 CopyC[kMaxCopies];
		// the optional channels and the detail motion (the shader's Ext0..Ext3; all 0 = the plain baked fire)
		float4 Ext[5];
	};
	STATIC_ASSERT_ALIGNAS_16(FireCB);

	// a flame card's look, read offline from the mesh (tools/translate_look.py): what the translated mode draws as the volume
	struct LookLayer
	{
		std::string texture, palette;             // the card's flame texture and palette (lower case, as the material names them)
		float4 window{ 0.0f, 1.0f, 0.0f, 1.0f };  // u0, u1, v0, v1: the texture window one card shows
		float period = 4.267f;                    // seconds: the V scroll's loop (negative: scrolls the other way)
		float4 alpha{ 1.0f, 1.0f, 0.8f, 0.0f };   // vertex alpha at 0, 1/3, 2/3, 1 of the card's height
		float4 red{ 0.3f, 0.2f, 0.1f, 0.0f };     // vertex red at those heights
		float aspect = 0.8f;                      // the card's width over its height
		float mult = 1.0f;                        // emissive multiple
		float baseRed = 1.0f, baseAlpha = 1.0f;   // the material's base colour: red indexes the palette's colour row, alpha its alpha row
		bool particles = false;                   // a particle flame's 4 x 2 atlas: its tiles in turn
	};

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
		std::vector<RE::NiAVObject*> culledByUs;  // the shapes the hide turned from shown to culled: only these are shown again
		// its shapes are not in its 3D any more (a new 3D at the old address): never drawn or touched, found again
		bool stale = false;
		RE::FormID base = 0;     // the base it was classified with (Base Object Swapper may swap it: classified again)
		uint32_t signature = 0;  // FNV-1a of the 3D's geometry names (sorted): which variant of a mesh path this is

		// a volume of this fire, in world space: fixed when the 3D loads (references do not move), never measured again
		struct Volume
		{
			RE::NiPoint3 bottom{};  // the box's bottom centre
			float3 size{};          // the box (game units)
			float yaw = 0.0f;
			float phase = 0.0f;  // seconds into the loop
			float gain = 1.0f;
			uint32_t kind = 0;
			bool fadeLo = false;  // a line piece's end: fades toward its y = 0 / y = 1 end
			bool fadeHi = false;
			// another fire's volume already covers this spot (stacked references: Embers XD places several on one pit) - not
			// drawn; decided when a fire's 3D loads or goes, the lower FormID kept
			bool covered = false;
			std::vector<std::pair<RE::FormID, float>> coverers;  // the other fires' kept copies over it: each fire's share of it
			// the copy's share of brightness where its neighbours' flames overlap it (1 / (1 + the overlap)): a pit's copies
			// do not add up to white, a single flame keeps its full strength; set with covered
			float overlapGain = 1.0f;
		};
		std::vector<Volume> volumes;
		RE::NiPoint3 centre{};    // the volumes' middle: the fire's distance
		bool suppressed = false;  // its table row says another reference draws this fire: its flames are hidden, nothing drawn
		bool torch = false;       // a torch: its own distance and budget
		// the translated look (its table row's) and the shapes whose materials hold each layer's textures (observers, valid
		// while Alive()); the second layer's shape (a heat-haze card) is hidden with the cards: it is part of the volume
		LookLayer look[2];
		int lookLayers = 0;
		RE::NiAVObject* lookShape[2]{};
		// the debug view of a fuel anchor (world): points along each fitted log's axis, its raised end and the core (size)
		std::vector<std::pair<RE::NiPoint3, float>> fuelMarks;
		// a fuel-anchored fire: its copies marched as one (one frame, one box) and merged by a smooth union of this width
		bool merged = false;
		float blend = 0.0f;
	};

	// FireMeshes.json: the volumes of a fire mesh in its own space (the reference's, before its scale) - the flames' bottom
	// centre, their size (w, d, h: the kind is drawn at its own proportions, h its flame band's height), turn, brightness and
	// point of the loop
	struct TableVolume
	{
		float3 offset{};
		float3 size{};
		float yaw = 0.0f;  // degrees, about the mesh's z
		float gain = 1.0f;
		float phase = 0.0f;  // seconds
	};
	struct TableRow
	{
		bool anySignature = true;  // no signature given: any mesh at this path
		uint32_t signature = 0;    // else the variant whose geometry names hash to this (vanilla, Embers XD, ...)
		std::string kind;          // the fire kind drawn (by name)
		bool suppress = false;     // draw nothing: another reference on the same spot draws this fire
		std::vector<TableVolume> volumes;
		bool defaultFire = false;  // "fire": "defaultfire" - the Default Fire (baked) instead of its own flame translated
		bool measure = false;      // placed in game from its own flame card (torches), not from volumes here
		LookLayer look[2];         // the translated look: the main flame card and the second card (the haze / glow under it)
		int lookLayers = 0;        // 0 = no look (only a baked kind can draw it)
		// where it came from and how it merges (several packs, drop-in layers, other plugins): higher priority wins, then the
		// pack name sorting last; a patch changes only the keys it sets (fields) on the full row that wins
		int priority = 0;
		std::string pack;
		bool patch = false;
		uint32_t fields = 0;
		float gain = 1.0f;               // every volume's brightness x this
		std::vector<std::string> cells;  // only in these cells / worldspaces (editor IDs, lower case); empty = anywhere
		// "anchor": "fuel" - the copies placed on the fuel shapes (logs, coals) read from the loaded 3D once, not the table's
		// offsets; the table row is the fallback when the 3D has none
		bool anchorFuel = false;
		std::vector<std::string> fuelNames;  // the row's own fuel shape names (else Detection.ini FuelNames)
		// "blend": a fuel-anchored fire's copies are marched together and merged by a smooth union this wide (in flame
		// density, 0..2; 0 = the densest copy only), so the core and its licks read as one fire
		float blend = 0.3f;
	};

	// the detection data (Data/Shaders/VolumetricFire/Detection.ini, optional): new fire meshes need no per-mod patch
	struct Detection
	{
		std::vector<std::string> flameTextures = { "fireatlas", "gradflame" };                                // source / palette texture substrings
		std::vector<std::string> ignore = { "magic\\", "actors\\", "weapons\\" };                             // model substrings never treated as fire (separators as Lower writes them)
		std::vector<std::string> flameNames = { "flame", "fire" };                                            // shape / parent names for the scroller rule
		std::vector<std::string> ignoreNames = { "glow", "coal", "ember", "smoke" };                          // never flames, whatever the rule
		std::vector<std::string> ignoreTextures = { "vaportile", "smoke", "glow" };                           // haze / smoke / glow cards stay as they are
		std::vector<std::string> smallPatterns = { "fireatlas06t", "torch", "candle", "lantern", "sconce" };  // torch-sized fires
		bool scrollerRule = true;                                                                             // a palette-mapped effect card with a float controller and a flame name
		float minFlameHeight = 40.0f;                                                                         // smaller fires (torches, candles) are logged, not drawn
		float tileRatio = 1.8f;                                                                               // a footprint this many times longer than wide is tiled
		int maxTiles = 6;
		std::vector<std::pair<std::string, float2>> overrides;                                     // texture substring -> (gain, speed)
		std::vector<std::string> hearthPatterns = { "fireplace", "firepit", "hearth" };            // model substrings drawn with the line kind
		float hearthRatio = 1.4f;                                                                  // or a footprint this many times longer than tall
		float smallHeightPerRadius = 0.85f;                                                        // a single torch card's bound is its diagonal: the flame is this x its radius
		std::vector<std::string> fuelNames = { "coal", "log", "burningwood", "woodfire", "ash" };  // fuel shapes ("anchor": "fuel")
		bool debugBoxes = false;                                                                   // outline every drawn volume (a debug view)
		float gpuSpikeLog = 0.0f;                                                                  // ms: a fire pass slower than this is logged, step by step (0 = off)
		float coverOverlap = 0.3f;                                                                 // a volume whose footprint other fires' kept copies cover this much is not drawn
	} detection;

	std::vector<Kind> kinds;
	std::unordered_map<RE::FormID, Tracked> tracked;     // by reference FormID
	std::unordered_map<RE::FormID, bool> baseHasFlames;  // base form -> its 3D carries flame cards (found once per base)
	std::unordered_set<RE::FormID> logged;               // references already written to the log
	std::unordered_set<int> coveredLogged;               // covered-volume counts already written to the log
	// the rows by match key, each list best first (docs/volumetric-fire/packs.md): merged at load, never per frame
	using Rows = std::vector<TableRow>;
	std::unordered_map<std::string, Rows> meshRows;  // "model|signature" / "model|*"
	std::unordered_map<RE::FormID, Rows> refRows;    // by reference (resolved once the plugins are loaded)
	std::unordered_map<RE::FormID, Rows> baseRows;   // by base object
	std::unordered_map<std::string, Rows> keywordRows, editorRows;
	struct Unresolved
	{
		bool reference;
		std::string plugin;
		RE::FormID id;
		TableRow row;
	};
	std::vector<Unresolved> unresolved;
	// packs side by side: Data/Shaders/VolumetricFire/Packs/<folder>/manifest.json
	struct Pack
	{
		std::string folder, name, version;
		int priority = 0;
		bool anchorFuel = false;  // the pack's default "anchor"
		float blend = 0.3f;       // the pack's default "blend"
		std::filesystem::path dir;
	};
	std::vector<Pack> packs;
	// rows other plugins sent (SKSE message kMessageRows: a JSON table), kept for every reload
	static constexpr uint32_t kMessageRows = 0x56464952;  // 'VFIR'
	struct ApiMessage
	{
		std::string sender, text;
	};
	std::mutex apiLock;
	std::vector<ApiMessage> apiMessages;
	std::atomic<bool> apiDirty = false;
	std::recursive_mutex tableLock;  // the row maps: loaded on the render thread, resolved at data load
	bool dataLoaded = false;
	std::unordered_set<std::string> untabled;  // meshes with no row, logged once each
	uint32_t scanCountdown = 0;

	// references to (re)check: queued when their 3D loads or unloads (the game's object-loaded event) and by one sweep of
	// the loaded cells after a load or when the feature is switched on; worked off a slice per frame (a time budget), so
	// a crowded hall costs no frame a full scan
	struct LoadSink : RE::BSTEventSink<RE::TESObjectLoadedEvent>
	{
		VolumetricFire* owner = nullptr;
		RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override;
	} loadSink;
	// a reference's 3D attached (TESObjectREFR::Set3D): the first moment a placed or enabled fire can be looked at. The
	// object-loaded event alone missed placed fires on AE (they waited for the idle sweep, 4-7 s)
	struct Set3DHook
	{
		static void thunk(RE::TESObjectREFR* a_ref, RE::NiAVObject* a_object, bool a_queue3DTasks);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	// a reference's 3D load started (TESObjectREFR::Load3D): queued too, and looked at until its 3D is there (round 9 on
	// AE: no fire was picked up through Set3D)
	struct Load3DHook
	{
		static RE::NiAVObject* thunk(RE::TESObjectREFR* a_ref, bool a_backgroundLoading);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	enum class Source : uint8_t
	{
		kEvent,
		kAttach,
		kLoad,
		kCheck
	};
	// the fire check: the loaded cells' references of a base known to burn and not tracked, at most 512 references and 120 us a
	// frame, going on where the last frame stopped (the whole scene within a second or so at 60 fps, whatever the game's
	// events and calls did) - cheap: a base lookup per reference
	void FireCheck();
	void SkipCheck(RE::FormID a_id);
	uint32_t fireCheckCursor = 0;
	RE::TESObjectCELL* fireCheckCell = nullptr;                 // the cell the check is part way through
	uint32_t fireCheckRef = 0;                                  // where in it the next frame goes on
	std::vector<RE::FormID> fireCheckIds;                       // the cell's reference IDs, copied when a pass over it starts
	static constexpr uint32_t kFireCheckRefsPerFrame = 512;     // references looked at in one frame at most
	static constexpr double kFireCheckBudgetUs = 120.0;         // and the time they may take (the limit is 200 us)
	std::unordered_map<RE::FormID, RE::NiAVObject*> checkSkip;  // looked at with this 3D and not a fire to draw: not queued again for it
	double fireCheckMaxUs = 0.0;
	int fireCheckLines = 0;
	int fireCheckFlagLines = 0;
	static const char* SourceName(Source a_source);
	struct Incoming
	{
		RE::FormID id;
		Source source;
		std::chrono::steady_clock::time_point at;
	};
	void Queue(RE::FormID a_id, Source a_source);
	std::mutex incomingLock;
	std::vector<Incoming> incoming;  // from the event or the 3D attach (any thread), moved to work on the render thread
	struct Queued
	{
		Source source;
		std::chrono::steady_clock::time_point at;
		uint32_t frame;
	};
	std::unordered_map<RE::FormID, Queued> queuedAt;  // when an event or an attach queued a reference (the pickup line's timing)
	static constexpr int kPickupLineCap = 200;        // pickup lines per session
	int pickupLines = 0;
	void LogPickup(RE::FormID a_id);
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
	winrt::com_ptr<ID3D11PixelShader> compositePS = nullptr;     // the half-resolution fires onto the scene
	winrt::com_ptr<ID3D11PixelShader> translatedPS = nullptr;    // the translated look: a fire's own flame card as the volume
	winrt::com_ptr<ID3D11SamplerState> cardSampler = nullptr;    // the cards' textures: wrapped (they scroll)
	winrt::com_ptr<ID3D11BlendState> accumulateState = nullptr;  // into the fire target: light added, transmittance multiplied
	winrt::com_ptr<ID3D11Texture2D> fireTexture = nullptr;       // the fires at half resolution: rgb light, a transmittance
	winrt::com_ptr<ID3D11RenderTargetView> fireRTV = nullptr;
	winrt::com_ptr<ID3D11ShaderResourceView> fireSRV = nullptr;
	// each fire's side of the selection (drawn or on its mesh flames): it changes over only after kSwitchFrames frames
	// wanting the other side
	struct SelectState
	{
		bool drawn = false;
		uint16_t run = 0;  // frames in a row wanting the other side
		uint32_t lastFrame = 0;
	};
	std::unordered_map<RE::FormID, SelectState> selectState;
	std::unordered_set<RE::FormID> coverLogged;  // fires whose copies' cover by other fires was logged
	std::unordered_set<uint64_t> pairLogged;     // neighbouring fires (low FormID << 32 | high) whose shares were logged
	std::unordered_set<RE::FormID> closeLogged;  // fires whose box was marched at a longer step close to the camera (logged once)
	winrt::com_ptr<ID3D11SamplerState> volumeSampler = nullptr;
	winrt::com_ptr<ID3D11BlendState> blendState = nullptr;
	winrt::com_ptr<ID3D11RasterizerState> rasterState = nullptr;
	winrt::com_ptr<ID3D11DepthStencilState> depthState = nullptr;
	// [Detection] GpuSpikeLog: a GPU timestamp before every march, read back kProbeFrames frames later; a frame whose fire
	// pass took longer than the limit is logged with its longest steps (which fire, which kind, how much screen)
	struct SpikeProbe
	{
		winrt::com_ptr<ID3D11Query> disjoint;
		std::vector<winrt::com_ptr<ID3D11Query>> stamps;
		std::vector<std::string> labels;  // what ran from each stamp to the next
		std::vector<int64_t> cpu;         // the CPU clock (QueryPerformanceCounter) at each stamp: a CPU stall shows in both
		std::string loading;              // the kinds whose frames were loading on the worker that frame
		uint32_t used = 0, frame = 0;
		bool issued = false;
	};
	static constexpr uint32_t kProbeFrames = 4;
	static constexpr int kSpikeLineCap = 200;  // spike lines per session (the last one says so)
	SpikeProbe probes[kProbeFrames];
	uint32_t probeSlot = 0;
	int spikeLines = 0;
	bool probeAnnounced = false;
	void ProbeBegin();
	void ProbeStamp(std::string a_label);
	void ProbeEnd();

private:
	void LoadKinds();
	bool KindReady(uint32_t a_kind);  // the kind's frames resident (true), or their load started / still running (false)
	void ReleaseKinds(bool a_idleOnly);
	void CompileShaders();
	void ScanFires();
	void Sweep();
	void CheckTracked();
	void RetryDue();
	void ResolveCover();  // which volumes another fire's already cover (stacked references): when the tracked set changes
	bool coverDirty = false;
	bool Classify(RE::FormID a_id, int& a_newBases);
	void SetCardsHidden(Tracked& a_fire, bool a_hidden);
	static bool Alive(const Tracked& a_fire);
	static bool ShapesValid(const Tracked& a_fire);  // Alive and every shape it keeps still in its 3D (walked down from the root)
	void Sanitize();                                 // every setting inside its range
	void UnhideAll();
	void LoadDetection();
	bool FindCards(RE::NiAVObject* a_root, Tracked& a_fire, std::string& a_found);
	void LoadTable();
	std::optional<TableRow> FindRow(RE::TESObjectREFR* a_ref, const std::string& a_model, uint32_t a_signature, std::string& a_from) const;
	bool ReadRow(const json& a_j, const std::string& a_where, TableRow& a_row);
	void AddRow(std::unordered_map<std::string, Rows>& a_map, const std::string& a_key, TableRow&& a_row);
	void AddRows(const json& a_j, const std::string& a_source, const std::string& a_pack, int a_priority, bool a_patch, bool a_anchorFuel = false, float a_blend = 0.3f);
	void ResolveKeys();
	void ScanPacks();
	// "anchor": "fuel": the logs found in a model's fuel shapes, fitted as cylinders in the model's own space - once per
	// model, variant and fuel name list
	struct FuelLog
	{
		RE::NiPoint3 low{}, high{};  // the axis' ends: high = the raised end
		float radius = 0.0f;
		float error = 0.0f;  // the spread of the surface's distance from the axis / the radius (0 = a perfect cylinder)
	};
	struct FuelFit
	{
		std::vector<FuelLog> logs;
		RE::NiPoint3 apex{};   // the core: the middle of the logs' crossings at the highest one's height, else above the logs
		bool crossed = false;  // the logs do cross
		std::string note;
	};
	std::unordered_map<std::string, FuelFit> fuelFits;
	const FuelFit& FitFuel(const std::string& a_key, RE::NiAVObject* a_root, const std::vector<std::string>& a_names);
	bool FuelRow(const TableRow& a_row, RE::NiAVObject* a_root, const std::string& a_key, Tracked& a_fire, TableRow& a_out, std::string& a_note);
	bool appliedTranslated = true;                                // the Each Fire's Own Flame the tracked fires were placed with
	std::unordered_set<ID3D11ShaderResourceView*> textureLogged;  // card textures whose size and format were logged (spike log)

	static void OnMessage(SKSE::MessagingInterface::Message* a_message);

public:
	virtual void Load() override;

private:
	void PlaceRow(Tracked& a_fire, const TableRow& a_row, RE::NiAVObject* a_root);
	uint32_t FindLook(Tracked& a_fire, const TableRow& a_row, RE::NiAVObject* a_root);
	void TranslateMeasured(Tracked& a_fire, const TableRow& a_row, RE::NiAVObject* a_root);
	static bool InScene(const Tracked& a_fire);  // its cell is the loaded scene the player is in (not the cell just left)
	bool cellChanged = false;                    // this frame: the player entered another cell
	void MeasureVolumes(Tracked& a_fire, RE::FormID a_id, RE::TESObjectREFR* a_ref);
	std::unordered_set<std::string> effectsLogged;  // models whose effect shapes were listed (what is hidden and why)
};
