// The palette rows class. A geometry's block has one header unit and one unit per quad of its allocation, filled each frame from its newest
// snapshot:
// - rows 0-10: SetupGeometry's VS PerGeometry fVars0-4, Color1-3, Velocity, Acceleration and Wind (Particle.hlsl's order),
// - row 11: SetupTechnique's ScaleAdjust.xy, SetupGeometry's PS ColorScale, and the snapshot's quad count (asuint),
// - from row 12: the quads' vertices as the engine wrote them, 0x30 bytes each.
// The draw's geometry is a quad pattern (QuadPattern.h), whose indices name the vertices the shader pulls.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShaderSnapshots.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/QuadPattern.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		constexpr std::uint32_t kRowsPerUnit = kQuadBytes / 16;
		static_assert(kRowsPerUnit == 12);
		constexpr std::uint32_t kHeaderRows = kRowsPerUnit;
		constexpr std::uint32_t kRowsPerVertex = kVertexBytes / 16;

		// Four sizes an octave keep the slots few. The maximum keeps a block's rows inside 32 bits (a power of two, as pow2 rules need).
		constexpr Api::PaletteRowsContribution::BlockRule kBlockRule{ .rowsPerUnit = kRowsPerUnit,
			.minUnits = 2,
			.maxUnits = std::bit_floor(std::numeric_limits<std::uint32_t>::max() / kRowsPerUnit),
			.pow2 = true,
			.octaveSteps = 4 };

		// The quad writer (AE 107058, SE 100342) grows the allocation up to this.
		constexpr std::uint32_t kEngineMaxQuads = 0x3FFF;
		static_assert(kEngineMaxQuads <= Extensions::kIndexedQuads, "a glow the engine can make must fit one quad pattern");

		namespace Address
		{
			// SetupGeometry's ColorScale factor (BSShaderManager::State VParams).
			inline constexpr Engine::Offset kVParams{ { 390973 }, { 513233 } };
		}

		// ScaleAdjust.xy, VParams, and 1 once captured.
		constexpr std::uint32_t kGlobalsFloats = 4;
		Api::FrameGlobalsSlot globalsSlot;

		struct FrameInput
		{
			float scaleAdjust[2]{};
			float vParams = 0.0f;
		};

		void CaptureGlobals(float* a_out)
		{
			CS_ENGINE_READ_MARK(ShaderManagerState);
			const auto scaleAdjust = Engine::ParticleScaleAdjust();
			a_out[0] = scaleAdjust[0];
			a_out[1] = scaleAdjust[1];
			a_out[2] = Engine::Global<float>(Address::kVParams);
			a_out[3] = 1.0f;
		}

		std::uint32_t PaletteUnits(const void* a_geometry)
		{
			// The allocation, not the vertex count. A geometry is captured before its first update allocates, so it gets a block for one quad: with that
			// the rows class follows it, and its writer asks for a bigger block once the allocation outgrows it.
			const auto& geometry = *static_cast<const RE::BSGeometry*>(a_geometry);  // lifetime-ok: in a_geometry's capture
			Snapshots::NoteCaptured(geometry);
			const std::uint32_t quads = AllocatedQuads(geometry);
			return std::max(quads, 1u) + 1;
		}

		bool GeometrySource(Api::PaletteGeometrySource& a_source)
		{
			// One unit is the header. A block past the engine's maximum has no pattern, so its record waits for a geometry slot and nothing is cut short.
			return a_source.units >= 2 && Extensions::QuadPatternSource(a_source.units - 1, a_source);
		}

		void Kick(const Api::PaletteRowsKick& a_kick)
		{
			auto& input = a_kick.input.As<FrameInput>();
			input = {};
			const auto& globals = FrameGlobals::Current().features;
			if (globalsSlot && globals[globalsSlot.first + 3] != 0.0f) {
				input.scaleAdjust[0] = globals[globalsSlot.first];
				input.scaleAdjust[1] = globals[globalsSlot.first + 1];
				input.vParams = globals[globalsSlot.first + 2];
			}
		}

		/** @brief The geometry's world does not carry such particles. */
		bool WorldSpace(const Snapshots::Slot& a_slot) { return Engine::At<std::uint8_t>(a_slot.property.data(), 0x88 - kPropertyStart) != 0; }

		/** @brief As SetupGeometry writes its constants. */
		void WriteHeader(const Snapshots::Slot& a_slot, const FrameInput& a_input, float* a_rows)
		{
			const auto P = [&](std::size_t a_offset) { return Engine::At<float>(a_slot.property.data(), a_offset - kPropertyStart); };
			const auto U = [&](std::size_t a_offset) { return Engine::At<std::uint32_t>(a_slot.property.data(), a_offset - kPropertyStart); };
			const auto set = [&](std::uint32_t a_row, float a_x, float a_y, float a_z, float a_w) {
				float* row = a_rows + a_row * 4;
				row[0] = a_x;
				row[1] = a_y;
				row[2] = a_z;
				row[3] = a_w;
			};
			const bool worldSpace = WorldSpace(a_slot);
			const float* w = a_slot.world;
			set(0, 0.0f, P(0x8C), P(0x94), P(0x9C));
			set(1, P(0xF4), P(0xF8), P(0xFC), 0.0f);
			set(2, P(0x130), P(0x134), P(0x138), P(0x13C));
			set(3, worldSpace ? w[3] : 0.0f, worldSpace ? w[7] : 0.0f, worldSpace ? w[11] : 0.0f, P(0x30));
			set(4, 1.0f / static_cast<float>(U(0x174)), 1.0f / static_cast<float>(U(0x178)), 0.0f, 0.0f);
			set(5, P(0x100), P(0x104), P(0x108), P(0x10C));
			set(6, P(0x110), P(0x114), P(0x118), P(0x11C));
			set(7, P(0x120), P(0x124), P(0x128), P(0x12C));
			set(8, P(0xA0), P(0xA4), P(0xA8), 0.0f);
			set(9, P(0xAC), P(0xB0), P(0xB4), 0.0f);
			// The wind point, in the geometry's space unless the particles are in world space: R^T (p - t) / s, with R s the world's rows.
			float wind[3]{ P(0x17C), P(0x180), P(0x184) };
			if (!worldSpace && a_slot.scale != 0.0f) {
				const float d[3]{ wind[0] - w[3], wind[1] - w[7], wind[2] - w[11] };
				const float s2 = a_slot.scale * a_slot.scale;
				for (int i = 0; i < 3; ++i)
					wind[i] = (w[0 * 4 + i] * d[0] + w[1 * 4 + i] * d[1] + w[2 * 4 + i] * d[2]) / s2;
			}
			set(10, wind[0], wind[1], wind[2], P(0x188));
			set(11, a_input.scaleAdjust[0], a_input.scaleAdjust[1], a_input.vParams * P(0xF0), std::bit_cast<float>(a_slot.quads));
		}

		void SampleChunk(const Api::PaletteRowsChunk& a_chunk)
		{
			const auto& input = a_chunk.input.As<FrameInput>();
			for (auto& write : a_chunk.writes) {
				auto* record = static_cast<Snapshots::Table::Record*>(write.state);
				if (!record || write.rows < 2 * kRowsPerUnit)
					continue;
				const std::uint32_t blockQuads = write.rows / kRowsPerUnit - 1;
				const auto* slot = Snapshots::Take(*record, blockQuads);
				if (!slot) {
					// No quads, so every vertex degenerates.
					std::memset(write.palette, 0, kHeaderRows * 16);
					continue;
				}
				WriteHeader(*slot, input, write.palette);
				if (slot->quads)
					std::memcpy(write.palette + kHeaderRows * 4, slot->vertices.data(), std::size_t(slot->quads) * kQuadBytes);
				std::memcpy(write.world, slot->world, sizeof(write.world));
				std::memcpy(write.bound, slot->bound, sizeof(write.bound));
				write.placed = true;
				write.blends = !WorldSpace(*slot);
			}
		}
	}

	void RegisterRows(Api::InstallContext& a_context)
	{
		static_assert(kRowsPerVertex == 3);
		// The quads and the bound change with each update, invisibly to the walk, so these are movers placed every frame.
		a_context.RegisterGeometryType({ .geometryType = kGeometryType,
			.itemClass = Api::FrameValueItemClass::EffectParticles,
			.moves = true,
			.paletteUnits = &PaletteUnits });
		globalsSlot = a_context.RegisterFrameGlobals({ .name = "particle-shader", .floats = kGlobalsFloats, .capture = &CaptureGlobals });
		a_context.RegisterPaletteRows({ .name = "particle-shader",
			.itemClass = Api::FrameValueItemClass::EffectParticles,
			.rule = kBlockRule,
			.geometrySource = &GeometrySource,
			.kick = &Kick,
			.beginRun = &BeginSnapshotRun<Snapshots::table>,
			.sampleChunk = &SampleChunk,
			.endRun = &EndSnapshotRun<Snapshots::table> });
	}
}
