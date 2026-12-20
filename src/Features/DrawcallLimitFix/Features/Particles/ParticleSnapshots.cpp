// Particle snapshots: update-slot thunks capture each followed system, and the producer expands the snapshots into the frame's
// palettes on DCLF's pool. The expansion ports FUN_140e51320.

#include "Features/DrawcallLimitFix/Features/Particles/ParticleSnapshots.h"
#include "Snapshot/Holders.h"

#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Render/Dropped.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <utility>

namespace DCLF::Features::Particles
{
	using Engine::At;
	using Engine::Global;

	namespace
	{
		constexpr std::size_t kSceneGraphCamera = 0x128;
		// The renderer's particle quads (FUN_140e4d280): an R16 index list and a half2 texcoord stream. Immutable once initialised.
		constexpr Engine::Offset kQuadIndices{ { 411353 }, { 524734 } };
		constexpr Engine::Offset kQuadTexcoords{ { 411354 }, { 524735 } };
		// NiParticleSystem's vtable slots UpdateDownwardPass and UpdateSelectedDownwardPass, and what they hold (AE 0x140dd48a0, 0x140dd4910).
		constexpr std::size_t kUpdateDownwardSlot = 0x2C;
		constexpr std::size_t kUpdateSelectedSlot = 0x2D;
		constexpr Engine::Offset kUpdateDownward{ { 74501 }, { 72801 } };
		constexpr Engine::Offset kUpdateSelected{ { 74502 }, { 72802 } };
		// NiParticles +0x160: four distances (ushort) of the draw's per-particle fade by the camera's distance (FUN_140d40ba0).
		constexpr std::size_t kParticlesFadeDistances = 0x160;
		// FUN_140e51320's constants: rotated particles with faded alpha at or under this get no size (DAT_1417743ec), and the vertex colour scale (DAT_141ad29a8).
		constexpr float kRotatedAlphaCut = 0.05f;
		constexpr float kColourScale = 255.0f;
		// SetupGeometry's IndexedTexCoord block holds 0x80 rows, zero past the data's offsets.
		constexpr std::uint32_t kSubtextureRows = 0x80;
		// A record no plan named for this many runs leaves the table.
		constexpr std::uint32_t kPruneRuns = 8;
		// latest: the slot index in bits 0-1, and whether it holds a snapshot the reader has not taken.
		constexpr std::uint32_t kSlotMask = 3;
		constexpr std::uint32_t kFresh = 4;

		// DCLF's own address per quad bucket, so no engine TriShape can share a geometry slot key with them.
		constexpr std::uint32_t kOctaves = std::countr_zero(ParticleSnapshots::kMaxQuads) + 1;
		constexpr std::uint32_t kBuckets = kOctaves * ParticleSnapshots::kOctaveSteps;
		alignas(8) std::byte quadSlotKeys[kBuckets]{};

		Api::MoveWriterId moveWriter;

		std::uint64_t Mix(const void* a_pointer)
		{
			auto value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_pointer));
			value ^= value >> 33;
			value *= 0xff51afd7ed558ccdull;
			value ^= value >> 33;
			return value;
		}

		// FUN_140d40ba0: the particle's alpha factor by its distance from the camera (a_distances: NiParticles +0x160..+0x166).
		float DistanceFade(const float (&a_distances)[4], const float (&a_eye)[3], const float (&a_position)[3])
		{
			const float farStart = a_distances[1];
			const float dy = a_eye[1] - a_position[1], dx = a_eye[0] - a_position[0], dz = a_eye[2] - a_position[2];
			const float distance = std::sqrt(dy * dy + dx * dx + dz * dz);
			if ((distance < a_distances[0] || farStart <= 0.0f) && a_distances[3] < distance) {
				if (distance < farStart || farStart <= 0.0f) {
					if (distance <= a_distances[2])
						return (distance - a_distances[3]) / (a_distances[2] - a_distances[3]);
					return 1.0f;
				}
				return 1.0f - (distance - farStart) / (a_distances[0] - farStart);
			}
			return 0.0f;
		}

		// FUN_140e51320's vertex colour: each channel times 255 truncated (cvttss2si), its low byte; red lowest.
		std::uint32_t PackColour(const float (&a_colour)[4], float a_fade)
		{
			const auto channel = [](float a_value) { return static_cast<std::uint32_t>(static_cast<std::int64_t>(a_value * kColourScale)); };
			return (((channel(a_fade * a_colour[3]) << 8 | (channel(a_colour[2]) & 0xFF)) << 8 | (channel(a_colour[1]) & 0xFF)) << 8) |
			       (channel(a_colour[0]) & 0xFF);
		}

		// FUN_140d4ff00: the engine's quicksort by depth, farthest first. Same partitioning so ties fall the same way.
		void SortByDepth(std::uint16_t* a_order, const float* a_depth, int a_first, int a_last)
		{
			while (true) {
				const std::uint16_t pivot = a_order[a_first];
				const float pivotDepth = a_depth[pivot];
				int low = a_first, high = a_last;
				while (low < high) {
					while (a_depth[a_order[high]] <= pivotDepth && low < high)
						--high;
					if (low != high)
						a_order[low++] = a_order[high];
					while ((pivotDepth < a_depth[a_order[low]] || pivotDepth == a_depth[a_order[low]]) && low < high)
						++low;
					if (low != high)
						a_order[high--] = a_order[low];
				}
				a_order[low] = pivot;
				if (a_first < low)
					SortByDepth(a_order, a_depth, a_first, low - 1);
				if (a_last <= low)
					return;
				a_first = low + 1;
			}
		}
	}

	/** @brief A followed system's snapshots: a triple buffer with one writer at a time and the producer as reader. */
	class ParticleSnapshots::Record
	{
	public:
		struct Particle
		{
			float position[3];
			float size;       // radius * size, the draw's
			float colour[4];  // white without a colour array
			float angle;      // the rotation angle, with a rotation array
			float rect[4];    // its subtexture rect (IndexedTexCoord[textureIndex]), the identity without subtextures
			float velocity[3];  // NiPSysData's particle info (+0x90, NiParticleInfo::velocity) for aligned quads, zero otherwise
		};
		struct Slot
		{
			std::vector<Particle> particles;
			std::vector<float> strips;  // a strip system's points, as CopyStrips hands them out
			RE::NiTransform world;
			float worldBound[4]{};
			float modelCentre[3]{};
			float fadeDistances[4]{};
			bool rotations = false;
			bool aligned = false;
			// The data's aspect flags (FUN_140e51320, without rotations). +0x88 aligns the long axis with the projected velocity, and +0x89
			// scales the aspect by that speed using +0x6c to +0x78.
			bool alignVelocity = false, speedAspect = false;
			float aspect[4]{};
			std::uint64_t sequence = 0;  // 0: never written
		};

		explicit Record(const void* a_key) :
			key(a_key) {}

		const void* key;
		std::array<Slot, 3> slots;
		std::atomic<std::uint32_t> latest{ 1 };
		std::uint32_t writeSlot = 0;  // the writer's
		std::uint32_t readSlot = 2;   // the producer's
		std::atomic<bool> writing{ false };
		std::uint64_t written = 0;    // the writer's sequence
		// The engine passes a system twice a frame, so an update pass with no system update and no movement copies nothing.
		float capturedTime = -1.0f;
		RE::NiTransform capturedWorld;
		bool captured = false;
		std::uint32_t listedRun = 0;
		std::vector<std::uint16_t> order;
		std::vector<float> depth;
		// How many runs in a row the same snapshot was expanded or held. A system the engine stopped updating draws from its last state.
		std::uint64_t expandedSequence = 0;
		std::uint32_t sameRuns = 0;
		// Hold's copy of the snapshot with this sequence, handed out again while the snapshot is unchanged.
		std::shared_ptr<const Slot> held;
	};

	/** @brief An immutable open-addressed table of the followed records, by the system's address. */
	struct ParticleSnapshots::Table
	{
		std::vector<std::pair<const void*, Record*>> entries;  // a power of two, at most half full
		Record* Find(const void* a_key) const
		{
			if (entries.empty())
				return nullptr;
			const std::size_t mask = entries.size() - 1;
			for (std::size_t i = Mix(a_key) & mask;; i = (i + 1) & mask) {
				const auto& [key, record] = entries[i];
				if (key == a_key)
					return record;
				if (!key)
					return nullptr;
			}
		}
	};

	namespace
	{
		// A direction in 32 bits: its octahedral map, two snorm16.
		std::uint32_t PackDirection(const float (&a_direction)[3])
		{
			const float sum = std::abs(a_direction[0]) + std::abs(a_direction[1]) + std::abs(a_direction[2]);
			if (!(sum > 0.0f))
				return 0;
			float x = a_direction[0] / sum, y = a_direction[1] / sum;
			if (a_direction[2] < 0.0f) {
				const float folded = (1.0f - std::abs(y)) * (x < 0.0f ? -1.0f : 1.0f);
				y = (1.0f - std::abs(x)) * (y < 0.0f ? -1.0f : 1.0f);
				x = folded;
			}
			const auto snorm = [](float a_value) { return static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(std::clamp(a_value, -1.0f, 1.0f) * 32767.0f))); };
			return snorm(x) | std::uint32_t(snorm(y)) << 16;
		}

		// The texture rect FUN_1414bde90's TexCoordIndex applies to a particle: IndexedTexCoord[index], the identity without subtextures.
		void RectOf(const RE::NiParticlesData& a_data, std::uint32_t a_particle, float (&a_rect)[4])
		{
			const auto& p = a_data.GetParticlesRuntimeData();
			if (!p.subTextureOffsetsCount) {
				a_rect[0] = a_rect[2] = 0.0f;
				a_rect[1] = a_rect[3] = 1.0f;
				return;
			}
			const std::uint32_t subtextures = p.subtextureOffsets ? std::min(p.subTextureOffsetsCount, kSubtextureRows) : 0u;
			const std::uint32_t index = p.textureIndices ? p.textureIndices[a_particle] : 0u;
			if (index < subtextures) {
				const auto& offset = p.subtextureOffsets[index];
				a_rect[0] = offset.red;
				a_rect[1] = offset.green;
				a_rect[2] = offset.blue;
				a_rect[3] = offset.alpha;
			} else {
				std::fill_n(a_rect, 4, 0.0f);
			}
		}

		/**
		 * @brief FUN_140e51f00: each particle's ring of points from its oldest, a strip of fewer than two drawing nothing.
		 * Returns false when the strips past kMaxStripPoints were left out.
		 */
		bool FillStrips(const RE::NiParticlesData& a_data, std::vector<float>& a_rows)
		{
			const auto* strips = At<const RE::StripData*>(&a_data, Engine::kStripDataStrips);
			const auto& p = a_data.GetParticlesRuntimeData();
			std::uint32_t first = 0;
			for (std::uint32_t i = 0; strips && i < p.numVertices; ++i) {
				const auto& strip = strips[i];
				const std::uint32_t points = strip.pointCount;
				if (points < 2 || !strip.ptRingBuffer || strip.ptCapacity <= 0)
					continue;
				if (first + points > ParticleSnapshots::kMaxStripPoints)
					return false;
				float rect[4];
				RectOf(a_data, i, rect);
				const float step = 1.0f / (static_cast<float>(strip.segmentCount) - 1.0f);
				float u = 0.0f;
				a_rows.resize(std::size_t(first + points) * ParticleSnapshots::kRowsPerStripPoint * 4);
				auto* row = a_rows.data() + std::size_t(first) * ParticleSnapshots::kRowsPerStripPoint * 4;
				for (std::uint32_t k = 0; k < points; ++k) {
					const auto& point = strip.ptRingBuffer[(static_cast<std::uint16_t>(strip.headIndex) + k) % static_cast<std::uint32_t>(strip.ptCapacity)];
					for (int v = 0; v < 4; ++v) {
						row[v * 4 + 0] = point.verts[v].x;
						row[v * 4 + 1] = point.verts[v].y;
						row[v * 4 + 2] = point.verts[v].z;
					}
					const float white[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
					const float colour[4]{ point.pointColor.red, point.pointColor.green, point.pointColor.blue, point.pointColor.alpha };
					row[3] = std::bit_cast<float>(PackColour(p.color ? colour : white, 1.0f));
					row[7] = rect[1] * u + rect[0];
					// The vertex stage expands the normal as it does a mesh's unorm one, so the direction it shades with is the expanded one's.
					for (int ribbon = 0; ribbon < 2; ++ribbon) {
						const auto& side = point.tangentSideVectors[ribbon];
						row[11 + ribbon * 4] = std::bit_cast<float>(PackDirection({ side.x * 2.0f - 1.0f, side.y * 2.0f - 1.0f, side.z * 2.0f - 1.0f }));
					}
					row[16] = rect[2];
					row[17] = rect[3] + rect[2];
					row[18] = std::bit_cast<float>(first);
					row[19] = std::bit_cast<float>(points);
					u += step;
					row += ParticleSnapshots::kRowsPerStripPoint * 4;
				}
				first += points;
			}
			return true;
		}

		/** @brief Notes a system whose snapshot leaves particles out, so that part of it is not drawn. */
		void NoteCut(const RE::NiParticleSystem& a_system, std::string_view a_reason)
		{
			if (DropsNoted())
				NoteDropped("particles", a_reason, a_system.name.c_str() ? a_system.name.c_str() : "");
		}

		/** @brief A system's state as a snapshot slot holds it, read now. */
		void FillSlot(const RE::NiParticleSystem& a_system, ParticleSnapshots::Record::Slot& a_slot)
		{
			const auto& system = static_cast<const RE::NiParticles&>(a_system);
			const auto* data = static_cast<const RE::NiParticlesData*>(system.GetParticlesRuntimeData().particleData.get());
			const bool strips = a_system.GetType().get() == RE::BSGeometry::Type::kStripParticles;
			a_slot.particles.clear();
			a_slot.strips.clear();
			a_slot.rotations = a_slot.aligned = a_slot.alignVelocity = a_slot.speedAspect = false;
			if (data && strips) {
				if (!FillStrips(*data, a_slot.strips))
					NoteCut(a_system, "its strips have more points than a snapshot holds (kMaxStripPoints)");
			} else if (data) {
				const auto& p = data->GetParticlesRuntimeData();
				const std::uint32_t count = std::min<std::uint32_t>(p.numVertices, ParticleSnapshots::kMaxQuads);
				if (count < p.numVertices)
					NoteCut(a_system, "it has more particles than a snapshot holds (kMaxQuads)");
				if (count && !(p.positions && p.radii && p.sizes))
					NoteCut(a_system, "its particle data has no positions, radii or sizes");
				if (p.positions && p.radii && p.sizes) {
					a_slot.particles.resize(count);
					a_slot.rotations = p.rotationAngles != nullptr;
					a_slot.aligned = p.unk88 || p.unk89;
					a_slot.alignVelocity = p.unk88 != 0;
					a_slot.speedAspect = p.unk89 != 0;
					a_slot.aspect[0] = p.aspectRatio;
					a_slot.aspect[1] = p.speedToAspectAspect2;
					a_slot.aspect[2] = p.speedToAspectAspect1;
					a_slot.aspect[3] = p.speedToAspectSpeed2;
					const RE::NiParticleInfo* info = nullptr;
					if (a_slot.aligned)
						if (const auto* psys = netimmerse_cast<RE::NiPSysData*>(const_cast<RE::NiObject*>(static_cast<const RE::NiObject*>(data))))
							info = psys->GetPSysRuntimeData().particleInfo;
					for (std::uint32_t i = 0; i < count; ++i) {
						auto& out = a_slot.particles[i];
						out.position[0] = p.positions[i].x;
						out.position[1] = p.positions[i].y;
						out.position[2] = p.positions[i].z;
						out.size = p.sizes[i] * p.radii[i];
						if (p.color) {
							out.colour[0] = p.color[i].red;
							out.colour[1] = p.color[i].green;
							out.colour[2] = p.color[i].blue;
							out.colour[3] = p.color[i].alpha;
						} else {
							out.colour[0] = out.colour[1] = out.colour[2] = out.colour[3] = 1.0f;
						}
						out.angle = p.rotationAngles ? p.rotationAngles[i] : 0.0f;
						out.velocity[0] = info ? info[i].velocity.x : 0.0f;
						out.velocity[1] = info ? info[i].velocity.y : 0.0f;
						out.velocity[2] = info ? info[i].velocity.z : 0.0f;
						RectOf(*data, i, out.rect);
					}
				}
			}
			a_slot.world = a_system.world;
			const auto& bound = a_system.worldBound;
			a_slot.worldBound[0] = bound.center.x;
			a_slot.worldBound[1] = bound.center.y;
			a_slot.worldBound[2] = bound.center.z;
			a_slot.worldBound[3] = bound.radius;
			// Strips keep their space: SetupGeometry (0x1414eab10) folds the bound's centre into the world for quads only.
			const auto centre = strips ? RE::NiPoint3{} : a_system.GetModelData().modelBound.center;
			a_slot.modelCentre[0] = centre.x;
			a_slot.modelCentre[1] = centre.y;
			a_slot.modelCentre[2] = centre.z;
			for (std::size_t d = 0; d < 4; ++d)
				a_slot.fadeDistances[d] = static_cast<float>(At<std::uint16_t>(&a_system, kParticlesFadeDistances + 2 * d));
		}
	}

	template <std::size_t kSlot, bool kStrips>
	struct ParticleSnapshots::UpdateHook
	{
		static void thunk(RE::NiParticleSystem* a_system, RE::NiUpdateData* a_data, std::uint32_t a_arg)
		{
			func(a_system, a_data, a_arg);
			if (a_system)
				(kStrips ? Strips() : Get()).Capture(*a_system);
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static constexpr std::size_t size = kSlot;
	};

	ParticleSnapshots::ParticleSnapshots() = default;
	ParticleSnapshots::~ParticleSnapshots() = default;

	ParticleSnapshots& ParticleSnapshots::Get()
	{
		static ParticleSnapshots snapshots;
		return snapshots;
	}

	ParticleSnapshots& ParticleSnapshots::Strips()
	{
		static ParticleSnapshots snapshots;
		return snapshots;
	}

	std::uint32_t ParticleSnapshots::QuadsOf(std::uint32_t a_capacity)
	{
		return kBlockRule.Units(a_capacity);
	}

	const void* ParticleSnapshots::QuadSlotKey(std::uint32_t a_quads)
	{
		const std::uint32_t quads = QuadsOf(a_quads);
		const std::uint32_t octave = std::bit_floor(quads);
		const std::uint32_t step = std::max(octave / kOctaveSteps, 1u);
		const std::uint32_t bucket = std::countr_zero(octave) * kOctaveSteps + (quads - octave) / step;
		return &quadSlotKeys[std::min(bucket, kBuckets - 1)];
	}

	void ParticleSnapshots::Install(Api::InstallContext& a_context)
	{
		static bool installed = false;
		if (std::exchange(installed, true))
			return;
		moveWriter = a_context.ReserveMoveWriter("particle update");
		// The thunks call what the slots held first, so another plugin's hook there is chained.
		const auto note = [](const char* a_class, const REL::VariantID& a_vtable) {
			const auto* slots = reinterpret_cast<const std::uintptr_t*>(a_vtable.address());
			if (slots[kUpdateDownwardSlot] != REL::Offset(kUpdateDownward).address())
				logger::info("[DCLF] particle snapshots: {}::UpdateDownwardPass is hooked by {}; DCLF's thunk chains onto it", a_class, HookSites::ModuleOf(slots[kUpdateDownwardSlot]));
			if (slots[kUpdateSelectedSlot] != REL::Offset(kUpdateSelected).address())
				logger::info("[DCLF] particle snapshots: {}::UpdateSelectedDownwardPass is hooked by {}; DCLF's thunk chains onto it", a_class, HookSites::ModuleOf(slots[kUpdateSelectedSlot]));
		};
		note("NiParticleSystem", RE::VTABLE_NiParticleSystem[0]);
		stl::write_vfunc<kUpdateDownwardSlot, UpdateHook<kUpdateDownwardSlot, false>>(RE::VTABLE_NiParticleSystem[0]);
		stl::write_vfunc<kUpdateSelectedSlot, UpdateHook<kUpdateSelectedSlot, false>>(RE::VTABLE_NiParticleSystem[0]);
		// BSStripParticleSystem inherits both updates in a vtable of its own.
		note("BSStripParticleSystem", RE::VTABLE_BSStripParticleSystem[0]);
		stl::write_vfunc<kUpdateDownwardSlot, UpdateHook<kUpdateDownwardSlot, true>>(RE::VTABLE_BSStripParticleSystem[0]);
		stl::write_vfunc<kUpdateSelectedSlot, UpdateHook<kUpdateSelectedSlot, true>>(RE::VTABLE_BSStripParticleSystem[0]);
		logger::info("[DCLF] particle snapshots installed on NiParticleSystem's and BSStripParticleSystem's updates");
	}

	ParticleSnapshots::QuadBuffers ParticleSnapshots::EngineQuads() const
	{
		return { quadVertices.load(std::memory_order_acquire), quadIndices.load(std::memory_order_acquire) };
	}

	void ParticleSnapshots::BeginFrame()
	{
		// The renderer's own globals, written only at its initialisation.
		if (!quadVertices.load(std::memory_order_relaxed) || !quadIndices.load(std::memory_order_relaxed)) {
			auto* vertices = Global<ID3D11Buffer*>(kQuadTexcoords);
			auto* indices = Global<ID3D11Buffer*>(kQuadIndices);
			if (vertices && indices) {
				quadVertices.store(vertices, std::memory_order_release);
				quadIndices.store(indices, std::memory_order_release);
			}
		}
		// SetCameraData gives the view data the world rotation's columns: forward first, up second, right third.
		frameCamera = {};
		const auto* sceneGraph = Global<const std::byte*>(Engine::Address::kWorldSceneGraph);
		const auto* camera = sceneGraph ? At<const RE::NiCamera*>(sceneGraph, kSceneGraphCamera) : nullptr;
		if (!camera)
			return;
		const auto& r = camera->world.rotate.entry;
		for (int i = 0; i < 3; ++i) {
			frameCamera.forward[i] = r[i][0];
			frameCamera.up[i] = r[i][1];
			frameCamera.right[i] = r[i][2];
		}
		frameCamera.eye[0] = camera->world.translate.x;
		frameCamera.eye[1] = camera->world.translate.y;
		frameCamera.eye[2] = camera->world.translate.z;
		frameCamera.valid = true;
	}

	const ParticleSnapshots::Table* ParticleSnapshots::PinTable() const
	{
		// Count in before reading the table. A replaced table is not freed until EndRun sees the count at zero.
		writersInside.fetch_add(1, std::memory_order_seq_cst);
		return current.load(std::memory_order_seq_cst);
	}

	void ParticleSnapshots::Capture(const RE::NiParticleSystem& a_system)
	{
		const Table* table = PinTable();
		Record* record = table ? table->Find(&a_system) : nullptr;
		if (record) {
			if (record->writing.exchange(true, std::memory_order_acquire)) {
				// Another thread is writing it because the engine updated it twice at once. That capture stands.
				contended.fetch_add(1, std::memory_order_relaxed);
			} else if (const float time = a_system.GetParticleSystemRuntimeData().lastUpdate;
					   record->captured && time == record->capturedTime && std::memcmp(&a_system.world, &record->capturedWorld, sizeof(RE::NiTransform)) == 0) {
				record->writing.store(false, std::memory_order_release);
				unchanged.fetch_add(1, std::memory_order_relaxed);
			} else {
				record->captured = true;
				record->capturedTime = time;
				record->capturedWorld = a_system.world;
				auto& slot = record->slots[record->writeSlot];
				FillSlot(a_system, slot);
				slot.sequence = ++record->written;
				const std::uint32_t previous = record->latest.exchange(record->writeSlot | kFresh, std::memory_order_acq_rel);
				record->writeSlot = previous & kSlotMask;
				record->writing.store(false, std::memory_order_release);
				captures.fetch_add(1, std::memory_order_relaxed);
				// The move event lets the scene pass's light path take the system only when it moves.
				if (Extensions::GeometryTypeOn(static_cast<std::uint8_t>(a_system.GetType().get()))) {
					Extensions::PushReservedMove(moveWriter, &a_system, Api::MoveReach::ScenePass);
				}
				// The simulation publication's scene family: the bounds above the system.
				ScenePublish::NoteParticleSystem(&a_system);
				// The update moves the nearest BSOrderedNode's bound, which the blended leaves beside it sort by. Fires and waterfalls rely on this.
				static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
				for (const auto* node = a_system.parent; node; node = node->parent)
					if (node->GetRTTI() == orderedRtti.get()) {
						Extensions::PushReservedMove(moveWriter, node, Api::MoveReach::Placements);
						break;
					}
			}
		}
		writersInside.fetch_sub(1, std::memory_order_seq_cst);
	}

	ParticleSnapshots::Record* ParticleSnapshots::Follow(const void* a_geometry)
	{
		if (!a_geometry)
			return nullptr;
		auto& record = records[a_geometry];
		if (!record) {
			record = std::make_unique<Record>(a_geometry);
			dirty = true;
		}
		record->listedRun = runs.load(std::memory_order_relaxed) + 1;
		return record.get();
	}

	namespace
	{
		using Slot = ParticleSnapshots::Record::Slot;
		using Particle = ParticleSnapshots::Record::Particle;

		/**
		 * @brief The camera in a system's model space and its quads' axes, as FUN_140e51320 computes them.
		 * For aligned quads the axes and aspect carry over from one particle to the next, as the engine's registers do.
		 */
		struct QuadFrame
		{
			float up[3], right[3];
			float plainX[3], plainY[3];
			float axisA[3], axisB[3], normal[3];
			float aspect = 0.0f;
		};

		void FrameOf(const Slot& a_slot, const ParticleSnapshots::Camera& a_camera, QuadFrame& a_frame)
		{
			const auto& r = a_slot.world.rotate.entry;
			auto& up = a_frame.up;
			auto& right = a_frame.right;
			for (int j = 0; j < 3; ++j) {
				up[j] = r[1][j] * a_camera.up[1] + a_camera.up[0] * r[0][j] + r[2][j] * a_camera.up[2];
				right[j] = a_camera.right[0] * r[0][j] + a_camera.right[1] * r[1][j] + a_camera.right[2] * r[2][j];
			}
			for (int j = 0; j < 3; ++j) {
				a_frame.plainX[j] = up[j] + right[j];
				a_frame.plainY[j] = up[j] - right[j];
				a_frame.axisA[j] = up[j];
				a_frame.axisB[j] = right[j];
			}
			a_frame.normal[0] = up[2] * right[1] - right[2] * up[1];
			a_frame.normal[1] = up[0] * right[2] - right[0] * up[2];
			a_frame.normal[2] = up[1] * right[0] - right[1] * up[0];
			a_frame.aspect = a_slot.aspect[0];
		}

		// Back to front by distance along the camera's forward (FUN_140d4fcb0, then FUN_140d4ff00).
		void OrderBackToFront(std::vector<std::uint16_t>& order, std::vector<float>& depth, const Slot& a_slot, const ParticleSnapshots::Camera& a_camera,
			std::uint32_t a_count)
		{
			order.resize(a_count);
			std::iota(order.begin(), order.end(), std::uint16_t{ 0 });
			if (a_count >= 2) {
				depth.resize(a_count);
				for (std::uint32_t i = 0; i < a_count; ++i) {
					const auto& p = a_slot.particles[i].position;
					depth[i] = p[1] * a_camera.forward[1] + p[0] * a_camera.forward[0] + a_camera.forward[2] * p[2];
				}
				SortByDepth(order.data(), depth.data(), 0, static_cast<int>(a_count) - 1);
			}
		}

		void AlignedAxes(const Slot& a_slot, const Particle& a_particle, QuadFrame& a_frame, float (&a_x)[3], float (&a_y)[3])
		{
			auto& axisA = a_frame.axisA;
			auto& axisB = a_frame.axisB;
			const auto& normal = a_frame.normal;
			const auto& v = a_particle.velocity;
			if (a_slot.speedAspect) {
				const float onB = v[0] * axisB[0] + v[1] * axisB[1] + v[2] * axisB[2];
				const float onA = v[0] * axisA[0] + v[1] * axisA[1] + v[2] * axisA[2];
				const float p0 = onA * axisA[0] + onB * axisB[0], p1 = onA * axisA[1] + onB * axisB[1], p2 = onA * axisA[2] + onB * axisB[2];
				const float speed = std::sqrt(p0 * p0 + p2 * p2 + p1 * p1);
				float clamped = a_slot.aspect[3];
				if (speed <= clamped) {
					clamped = speed;
					if (speed <= a_slot.aspect[2])
						clamped = a_slot.aspect[2];
				}
				a_frame.aspect = ((clamped - a_slot.aspect[2]) / (a_slot.aspect[3] - a_slot.aspect[2])) * (a_slot.aspect[1] - a_slot.aspect[0]) + a_slot.aspect[0];
			}
			if (a_slot.alignVelocity) {
				// A along the projected velocity (zero for a zero one), B = A x E. Both carry to the next particle.
				const float onB = v[0] * axisB[0] + v[1] * axisB[1] + v[2] * axisB[2];
				const float onA = v[0] * axisA[0] + v[1] * axisA[1] + v[2] * axisA[2];
				float a[3]{ axisA[0] * onA + onB * axisB[0], axisA[1] * onA + onB * axisB[1], axisA[2] * onA + onB * axisB[2] };
				const float lengthSq = a[0] * a[0] + a[1] * a[1] + a[2] * a[2];
				const float length = std::sqrt(lengthSq);
				for (int j = 0; j < 3; ++j)
					a[j] = lengthSq == std::numeric_limits<float>::infinity() ? std::numeric_limits<float>::quiet_NaN() : length != 0.0f ? a[j] / length : 0.0f;
				axisA[0] = a[0];
				axisA[1] = a[1];
				axisA[2] = a[2];
				axisB[0] = normal[2] * a[1] - a[2] * normal[1];
				axisB[1] = normal[0] * a[2] - a[0] * normal[2];
				axisB[2] = normal[1] * a[0] - a[1] * normal[0];
			}
			const float stretch = 1.0f / a_frame.aspect;
			for (int j = 0; j < 3; ++j) {
				a_x[j] = (stretch * axisA[j] + axisB[j]) * a_particle.size;
				a_y[j] = (stretch * axisA[j] - axisB[j]) * a_particle.size;
			}
		}

		void QuadAxes(const Slot& a_slot, const Particle& a_particle, float a_fade, bool a_alignedQuads, QuadFrame& a_frame, float (&a_x)[3], float (&a_y)[3])
		{
			if (a_slot.rotations) {
				const float size = a_fade * a_particle.colour[3] <= kRotatedAlphaCut ? 0.0f : a_particle.size;
				const float sine = std::sin(a_particle.angle), cosine = std::cos(a_particle.angle);
				const float a = (cosine + sine) * size, b = (cosine - sine) * size;
				for (int j = 0; j < 3; ++j) {
					a_x[j] = a * a_frame.right[j] + b * a_frame.up[j];
					a_y[j] = a * a_frame.up[j] - b * a_frame.right[j];
				}
			} else if (a_alignedQuads) {
				AlignedAxes(a_slot, a_particle, a_frame, a_x, a_y);
			} else {
				for (int j = 0; j < 3; ++j) {
					a_x[j] = a_frame.plainX[j] * a_particle.size;
					a_y[j] = a_frame.plainY[j] * a_particle.size;
				}
			}
		}

		// Corners are relative to the model bound's centre, which the placement's translation carries. The packed colour is w's bits.
		void WriteQuad(const Slot& a_slot, const Particle& a_particle, const float (&a_x)[3], const float (&a_y)[3], float a_colour, float* a_out)
		{
			const auto& p = a_particle.position;
			const float centre[3]{ p[0] - a_slot.modelCentre[0], p[1] - a_slot.modelCentre[1], p[2] - a_slot.modelCentre[2] };
			const float signs[4][2]{ { -1.0f, 0.0f }, { 0.0f, -1.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f } };  // v0 -X, v1 -Y, v2 +X, v3 +Y
			for (int c = 0; c < 4; ++c) {
				for (int j = 0; j < 3; ++j)
					a_out[c * 4 + j] = signs[c][0] != 0.0f ? centre[j] + signs[c][0] * a_x[j] : centre[j] + signs[c][1] * a_y[j];
				a_out[c * 4 + 3] = a_colour;
			}
			std::copy_n(a_particle.rect, 4, a_out + 16);
		}

		// The model bound's centre is folded into the translation, as BSEffectShader::SetupGeometry does for particles (0x1414eab10).
		void PlacementOf(const Slot& a_slot, ParticleSnapshots::Expanded& a_out)
		{
			const auto& r = a_slot.world.rotate.entry;
			const float scale = a_slot.world.scale;
			const float t[3]{ a_slot.world.translate.x, a_slot.world.translate.y, a_slot.world.translate.z };
			const auto& c = a_slot.modelCentre;
			for (int row = 0; row < 3; ++row) {
				a_out.world[row * 4 + 0] = r[row][0] * scale;
				a_out.world[row * 4 + 1] = r[row][1] * scale;
				a_out.world[row * 4 + 2] = r[row][2] * scale;
				a_out.world[row * 4 + 3] = (r[row][0] * c[0] + r[row][1] * c[1] + r[row][2] * c[2]) * scale + t[row];
			}
			std::copy_n(a_slot.worldBound, 4, a_out.bound);
		}

		/** @brief Expands a_slot faced to a_camera into a_rows, back to front, as FUN_140e51320 does. True for aligned quads. */
		bool ExpandSlot(const Slot& a_slot, std::vector<std::uint16_t>& a_order, std::vector<float>& a_depth, const ParticleSnapshots::Camera& a_camera,
			std::uint32_t a_quads, float* a_rows, ParticleSnapshots::Expanded& a_out)
		{
			const std::uint32_t count = std::min<std::uint32_t>(static_cast<std::uint32_t>(a_slot.particles.size()), a_quads);
			const auto& r = a_slot.world.rotate.entry;
			const float scale = a_slot.world.scale;
			const float t[3]{ a_slot.world.translate.x, a_slot.world.translate.y, a_slot.world.translate.z };
			QuadFrame frame;
			FrameOf(a_slot, a_camera, frame);
			OrderBackToFront(a_order, a_depth, a_slot, a_camera, count);
			const bool alignedQuads = !a_slot.rotations && (a_slot.alignVelocity || a_slot.speedAspect);
			for (std::uint32_t k = 0; k < count; ++k) {
				const auto& particle = a_slot.particles[a_order[k]];
				const auto& p = particle.position;
				const float world[3]{ (p[0] * r[0][0] + p[1] * r[0][1] + p[2] * r[0][2]) * scale + t[0], (p[0] * r[1][0] + p[1] * r[1][1] + p[2] * r[1][2]) * scale + t[1],
					(p[0] * r[2][0] + p[1] * r[2][1] + p[2] * r[2][2]) * scale + t[2] };
				const float fade = DistanceFade(a_slot.fadeDistances, a_camera.eye, world);
				const float colour = std::bit_cast<float>(PackColour(particle.colour, fade));
				float x[3], y[3];
				QuadAxes(a_slot, particle, fade, alignedQuads, frame, x, y);
				WriteQuad(a_slot, particle, x, y, colour, a_rows + std::size_t(k) * ParticleSnapshots::kRowsPerParticle * 4);
			}
			std::fill(a_rows + std::size_t(count) * ParticleSnapshots::kRowsPerParticle * 4, a_rows + std::size_t(a_quads) * ParticleSnapshots::kRowsPerParticle * 4, 0.0f);
			PlacementOf(a_slot, a_out);
			a_out.particles = count;
			a_out.snapshot = true;
			return alignedQuads;
		}
	}

	void ParticleSnapshots::Expand(Record& a_record, const Camera& a_camera, std::uint32_t a_quads, float* a_rows, Expanded& a_out)
	{
		a_out = {};
		const std::size_t rows = std::size_t(a_quads) * kRowsPerParticle;
		if (a_record.latest.load(std::memory_order_acquire) & kFresh)
			a_record.readSlot = a_record.latest.exchange(a_record.readSlot, std::memory_order_acq_rel) & kSlotMask;
		const auto& slot = a_record.slots[a_record.readSlot];
		if (!slot.sequence || !a_camera.valid) {
			std::fill_n(a_rows, rows * 4, 0.0f);
			withoutSnapshot.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const bool alignedQuads = ExpandSlot(slot, a_record.order, a_record.depth, a_camera, a_quads, a_rows, a_out);
		a_record.sameRuns = slot.sequence == a_record.expandedSequence ? a_record.sameRuns + 1 : 0;
		a_record.expandedSequence = slot.sequence;
		if (a_record.sameRuns == kFrozenRuns)
			frozen.fetch_add(1, std::memory_order_relaxed);
		expansions.fetch_add(1, std::memory_order_relaxed);
		expandedParticles.fetch_add(a_out.particles, std::memory_order_relaxed);
		if (alignedQuads)
			aligned.fetch_add(1, std::memory_order_relaxed);
	}

	void ParticleSnapshots::CopyStrips(Record& a_record, std::uint32_t a_points, float* a_rows, Expanded& a_out)
	{
		a_out = {};
		if (a_record.latest.load(std::memory_order_acquire) & kFresh)
			a_record.readSlot = a_record.latest.exchange(a_record.readSlot, std::memory_order_acq_rel) & kSlotMask;
		const auto& slot = a_record.slots[a_record.readSlot];
		const std::size_t floats = std::size_t(a_points) * kRowsPerStripPoint * 4;
		// A block smaller than the snapshot belongs to a record the walk is about to write again.
		const std::size_t used = slot.sequence && slot.strips.size() <= floats ? slot.strips.size() : 0;
		std::copy_n(slot.strips.data(), used, a_rows);
		std::fill(a_rows + used, a_rows + floats, 0.0f);
		if (!slot.sequence) {
			withoutSnapshot.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		PlacementOf(slot, a_out);
		a_out.particles = static_cast<std::uint32_t>(used / (kRowsPerStripPoint * 4));
		a_out.snapshot = true;
		expansions.fetch_add(1, std::memory_order_relaxed);
		expandedParticles.fetch_add(a_out.particles, std::memory_order_relaxed);
	}

	std::shared_ptr<const void> ParticleSnapshots::Hold(Record& a_record, std::uint32_t a_quads, Expanded& a_out)
	{
		a_out = {};
		holds.fetch_add(1, std::memory_order_relaxed);
		if (a_record.latest.load(std::memory_order_acquire) & kFresh)
			a_record.readSlot = a_record.latest.exchange(a_record.readSlot, std::memory_order_acq_rel) & kSlotMask;
		const auto& slot = a_record.slots[a_record.readSlot];
		if (!slot.sequence) {
			withoutSnapshot.fetch_add(1, std::memory_order_relaxed);
			return nullptr;
		}
		// The writer reuses the slot once the reader gives it back, so the renders expand a copy of their own.
		if (!a_record.held || a_record.held->sequence != slot.sequence) {
			a_record.held = std::make_shared<const Record::Slot>(slot);
			copies.fetch_add(1, std::memory_order_relaxed);
		}
		PlacementOf(slot, a_out);
		a_out.particles = std::min<std::uint32_t>(static_cast<std::uint32_t>(slot.particles.size()), a_quads);
		a_out.snapshot = true;
		a_record.sameRuns = slot.sequence == a_record.expandedSequence ? a_record.sameRuns + 1 : 0;
		a_record.expandedSequence = slot.sequence;
		if (a_record.sameRuns == kFrozenRuns)
			frozen.fetch_add(1, std::memory_order_relaxed);
		return a_record.held;
	}

	std::uint32_t ParticleSnapshots::ExpandHeld(const void* a_held, const Camera& a_camera, std::uint32_t a_quads, std::uint32_t a_liveQuads, float* a_rows)
	{
		const std::uint32_t live = std::min(a_liveQuads, a_quads);
		const auto* slot = static_cast<const Record::Slot*>(a_held);
		if (!slot || !a_camera.valid) {
			std::fill_n(a_rows, std::size_t(live) * kRowsPerParticle * 4, 0.0f);
			return 0;
		}
		// The order and depth scratch are the expanding thread's: renders expand on DCLF's pool.
		thread_local std::vector<std::uint16_t> order;
		thread_local std::vector<float> depth;
		// ExpandSlot zeroes the quads from the snapshot's count up to the count it is given: only those that held quads before.
		const std::uint32_t count = std::min<std::uint32_t>(static_cast<std::uint32_t>(slot->particles.size()), a_quads);
		Expanded out;
		const bool alignedQuads = ExpandSlot(*slot, order, depth, a_camera, std::max(count, live), a_rows, out);
		expansions.fetch_add(1, std::memory_order_relaxed);
		expandedParticles.fetch_add(out.particles, std::memory_order_relaxed);
		if (alignedQuads)
			aligned.fetch_add(1, std::memory_order_relaxed);
		return count;
	}

	void ParticleSnapshots::ExpandNow(const RE::NiParticleSystem& a_system, const Camera& a_camera, std::uint32_t a_quads, float* a_rows, Expanded& a_out)
	{
		a_out = {};
		Record::Slot slot;
		FillSlot(a_system, slot);
		std::vector<std::uint16_t> order;
		std::vector<float> depth;
		ExpandSlot(slot, order, depth, a_camera, a_quads, a_rows, a_out);
	}

	ID3D11Buffer* ParticleSnapshots::QuadIndexBuffer()
	{
		return Global<ID3D11Buffer*>(kQuadIndices);
	}

	void ParticleSnapshots::EndRun()
	{
		const std::uint32_t run = runs.load(std::memory_order_relaxed) + 1;
		for (auto it = records.begin(); it != records.end();) {
			if (run - it->second->listedRun > kPruneRuns) {
				retired.push_back(std::move(it->second));
				it = records.erase(it);
				dirty = true;
				pruned.fetch_add(1, std::memory_order_relaxed);
			} else {
				++it;
			}
		}
		bool replaced = false;
		if (dirty) {
			auto table = std::make_unique<Table>();
			if (!records.empty()) {
				table->entries.resize(std::bit_ceil(records.size() * 2));
				const std::size_t mask = table->entries.size() - 1;
				for (const auto& [key, record] : records) {
					std::size_t i = Mix(key) & mask;
					while (table->entries[i].first)
						i = (i + 1) & mask;
					table->entries[i] = { key, record.get() };
				}
			}
			current.store(table.get(), std::memory_order_seq_cst);
			tables.push_back(std::move(table));
			dirty = false;
			replaced = true;
			published.fetch_add(1, std::memory_order_relaxed);
		}
		// With no writer inside after the store, every later writer reads the newest table, so older tables and retired records are free.
		if ((replaced || tables.size() > 1 || !retired.empty()) && writersInside.load(std::memory_order_seq_cst) == 0) {
			if (tables.size() > 1)
				tables.erase(tables.begin(), tables.end() - 1);
			retired.clear();
		}
		followed.store(static_cast<std::uint32_t>(records.size()), std::memory_order_relaxed);
		waiting.store(static_cast<std::uint32_t>(retired.size() + (tables.empty() ? 0 : tables.size() - 1)), std::memory_order_relaxed);
		runs.store(run, std::memory_order_relaxed);
	}

	ParticleSnapshots::Counters ParticleSnapshots::Take()
	{
		Counters c;
		c.captures = captures.exchange(0), c.expansions = expansions.exchange(0), c.expandedParticles = expandedParticles.exchange(0);
		c.withoutSnapshot = withoutSnapshot.exchange(0), c.aligned = aligned.exchange(0), c.contended = contended.exchange(0);
		c.published = published.exchange(0), c.pruned = pruned.exchange(0);
		c.unchanged = unchanged.exchange(0), c.frozen = frozen.exchange(0);
		c.holds = holds.exchange(0), c.copies = copies.exchange(0);
		c.followed = followed.load(std::memory_order_relaxed);
		return c;
	}

	bool ParticleSnapshots::RegisterHolders()
	{
		Snapshot::Holders::Register({ .name = "DCLF.Particles.Records", .bound = Snapshot::Holders::Bound::Process, .side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = Get().followed.load(std::memory_order_relaxed) }; },
			.limit = "the systems listed in the last 8 runs: an unlisted one is pruned after them; out of the world, at the next world's first runs", .varies = "the systems the last runs listed",
			.holds = "a followed particle system's record (keys and values, no references), as the last run left them" });
		Snapshot::Holders::Register({ .name = "DCLF.Particles.Retired", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = Get().waiting.load(std::memory_order_relaxed) }; },
			.holds = "a retired record or replaced table waiting for no writer inside, as the last run left them" });
		Snapshot::Holders::Register({ .name = "DCLF.Strips.Records", .bound = Snapshot::Holders::Bound::Process, .side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = Strips().followed.load(std::memory_order_relaxed) }; },
			.limit = "the systems listed in the last 8 runs: an unlisted one is pruned after them; out of the world, at the next world's first runs", .varies = "the systems the last runs listed",
			.holds = "a followed particle system's record (keys and values, no references), as the last run left them" });
		Snapshot::Holders::Register({ .name = "DCLF.Strips.Retired", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = Strips().waiting.load(std::memory_order_relaxed) }; },
			.holds = "a retired record or replaced table waiting for no writer inside, as the last run left them" });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_particlesHolders = ParticleSnapshots::RegisterHolders();
	}
}
