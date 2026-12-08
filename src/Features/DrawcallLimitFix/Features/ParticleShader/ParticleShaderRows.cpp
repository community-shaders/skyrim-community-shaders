// The particle shader geometries' palette rows class. A geometry's block is one header unit and one unit per quad of its allocation,
// filled each frame from the geometry's newest snapshot, so the draw reads no engine memory:
// - header rows 0-10: SetupGeometry's VS PerGeometry fVars0-4, Color1-3, Velocity, Acceleration and Wind (Particle.hlsl's order),
// - header row 11: SetupTechnique's ScaleAdjust.xy, SetupGeometry's PS ColorScale, and the snapshot's quad count (asuint),
// - from row 12: the quads' vertices as the engine wrote them, 0x30 bytes (three rows) each.
// The draw's geometry is a DCLF-owned quad pattern per block size: its indices name the vertices, the shader pulls them from the block.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShaderSnapshots.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PaletteRows.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		constexpr std::uint32_t kRowsPerUnit = kQuadBytes / 16;  // a quad's vertices: 12 rows
		static_assert(kRowsPerUnit == 12);
		constexpr std::uint32_t kHeaderRows = kRowsPerUnit;  // one unit
		constexpr std::uint32_t kRowsPerVertex = kVertexBytes / 16;

		// Rounding to four sizes an octave keeps the slots few. The maximum only keeps a block's rows inside 32 bits (a power of two, as
		// pow2 rules need).
		constexpr Api::PaletteRowsContribution::BlockRule kBlockRule{ .rowsPerUnit = kRowsPerUnit,
			.minUnits = 2,
			.maxUnits = std::bit_floor(std::numeric_limits<std::uint32_t>::max() / kRowsPerUnit),
			.pow2 = true,
			.octaveSteps = 4 };

		// Core's draws take 16-bit indices, so a quad pattern names at most this many quads.
		constexpr std::uint32_t kIndexedQuads = 0x10000 / 4;
		// The most quads the engine gives a glow: the quad writer (AE 107058, SE 100342) grows the allocation up to this and no further.
		constexpr std::uint32_t kEngineMaxQuads = 0x3FFF;
		static_assert(kEngineMaxQuads <= kIndexedQuads, "a glow the engine can make must fit one quad pattern");

		namespace Address
		{
			// SetupTechnique's ScaleAdjust: the render target manager's screen width and height, and a BSShaderManager::State scale.
			inline constexpr Engine::Offset kScreenWidth{ { 411453 }, { 524972 } };
			inline constexpr Engine::Offset kScreenHeight{ { 411454 }, { 524973 } };
			inline constexpr Engine::Offset kParticleScale{ { 391777 }, { 513786 } };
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

		template <class T>
		T Field(const void* a_base, std::size_t a_offset)
		{
			T value;
			std::memcpy(&value, static_cast<const std::byte*>(a_base) + a_offset, sizeof(T));
			return value;
		}

		const void* At(const Engine::Offset& a_offset) { return reinterpret_cast<const void*>(REL::Offset(a_offset).address()); }

		void CaptureGlobals(float* a_out)
		{
			CS_ENGINE_READ_MARK(ShaderManagerState, CapturePoint);
			const auto width = Field<std::uint32_t>(At(Address::kScreenWidth), 0);
			const auto height = Field<std::uint32_t>(At(Address::kScreenHeight), 0);
			const auto scale = Field<float>(At(Address::kParticleScale), 0);
			a_out[0] = 1.0f / scale;
			a_out[1] = height ? (static_cast<float>(width) / static_cast<float>(height)) / scale : 0.0f;
			a_out[2] = Field<float>(At(Address::kVParams), 0);
			a_out[3] = 1.0f;
		}

		std::uint32_t PaletteUnits(const void* a_geometry)
		{
			// The allocation, not the vertex count: the engine grows it in the update and never shrinks it. A geometry is captured when
			// it attaches, before its first update allocates, so it gets a block for one quad: with a block the rows class follows it,
			// and its writer asks for a bigger block once the allocation outgrows it.
			const std::uint32_t quads = AllocatedQuads(*static_cast<const RE::BSGeometry*>(a_geometry));
			return std::max(quads, 1u) + 1;
		}

		/** @brief One block size's quad pattern: quad q's indices 4q + {0, 1, 2, 0, 2, 3}, and a vertex buffer the stages never read. */
		struct QuadPattern
		{
			winrt::com_ptr<ID3D11Buffer> indices, vertices;
			std::uint32_t quads = 0;
		};
		std::mutex patternsLock;
		std::map<std::uint32_t, std::unique_ptr<QuadPattern>> patterns;  // by block units

		const QuadPattern* PatternFor(std::uint32_t a_units)
		{
			std::scoped_lock guard(patternsLock);
			auto& pattern = patterns[a_units];
			if (pattern)
				return pattern->indices ? pattern.get() : nullptr;
			pattern = std::make_unique<QuadPattern>();
			// Past the engine's maximum, a block cannot come from the engine's quad writer. Its record waits for a geometry slot
			// and nothing is drawn cut short.
			if (a_units - 1 > kIndexedQuads) {
				logger::error("[DCLF] particle shader: a block of {} quads is past what 16-bit indices name ({}); the engine makes at most {}",
					a_units - 1, kIndexedQuads, kEngineMaxQuads);
				return nullptr;
			}
			pattern->quads = a_units - 1;
			std::vector<std::uint16_t> indices(std::size_t(pattern->quads) * 6);
			for (std::uint32_t q = 0; q < pattern->quads; ++q) {
				const auto base = static_cast<std::uint16_t>(q * 4);
				const std::uint16_t quad[6]{ base, static_cast<std::uint16_t>(base + 1), static_cast<std::uint16_t>(base + 2), base,
					static_cast<std::uint16_t>(base + 2), static_cast<std::uint16_t>(base + 3) };
				std::memcpy(&indices[std::size_t(q) * 6], quad, sizeof(quad));
			}
			D3D11_BUFFER_DESC desc{};
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(std::uint16_t));
			desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
			D3D11_SUBRESOURCE_DATA initial{ indices.data(), desc.ByteWidth, 0 };
			// The vertex buffer only gives the slot a stream of the right size (4 bytes a vertex, kSlotVertexDesc's stride).
			std::vector<std::uint32_t> zero(std::size_t(pattern->quads) * 4, 0u);
			D3D11_BUFFER_DESC vertexDesc{};
			vertexDesc.Usage = D3D11_USAGE_IMMUTABLE;
			vertexDesc.ByteWidth = static_cast<UINT>(zero.size() * sizeof(std::uint32_t));
			vertexDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			D3D11_SUBRESOURCE_DATA vertexInitial{ zero.data(), vertexDesc.ByteWidth, 0 };
			if (!globals::d3d::device || FAILED(globals::d3d::device->CreateBuffer(&desc, &initial, pattern->indices.put())) ||
				FAILED(globals::d3d::device->CreateBuffer(&vertexDesc, &vertexInitial, pattern->vertices.put()))) {
				pattern->indices = nullptr;
				logger::error("[DCLF] particle shader: the quad pattern for {} quads could not be made", pattern->quads);
				return nullptr;
			}
			Util::SetResourceName(pattern->indices.get(), "DCLF::ParticleShader::QuadPatternIndices");
			Util::SetResourceName(pattern->vertices.get(), "DCLF::ParticleShader::QuadPatternVertices");
			return pattern.get();
		}

		bool GeometrySource(Api::PaletteGeometrySource& a_source)
		{
			if (a_source.units < 2)
				return false;
			const auto* pattern = PatternFor(a_source.units);
			if (!pattern)
				return false;
			// Position only, 4 bytes a vertex (Particles' kSlotVertexDesc): the stages pull everything from the block.
			constexpr std::uint64_t kVertexDesc = 0x0000200000000001ull;
			a_source.key = pattern;
			a_source.vertexBuffer = pattern->vertices.get();
			a_source.indexBuffer = pattern->indices.get();
			a_source.vertexDesc = kVertexDesc;
			a_source.vertexCount = pattern->quads * 4;
			a_source.indexCount = pattern->quads * 6;
			return true;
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

		void BeginRun(const Api::PaletteRowsRun& a_run)
		{
			auto& snapshots = Snapshots::Get();
			for (auto& item : a_run.items)
				item.state = snapshots.Follow(item.geometry);
		}

		/** @brief The header rows from the snapshot's property values, as SetupGeometry writes its constants. */
		void WriteHeader(const Snapshots::Slot& a_slot, const FrameInput& a_input, float* a_rows)
		{
			const auto P = [&](std::size_t a_offset) { return Field<float>(a_slot.property.data(), a_offset - kPropertyStart); };
			const auto U = [&](std::size_t a_offset) { return Field<std::uint32_t>(a_slot.property.data(), a_offset - kPropertyStart); };
			const auto set = [&](std::uint32_t a_row, float a_x, float a_y, float a_z, float a_w) {
				float* row = a_rows + a_row * 4;
				row[0] = a_x;
				row[1] = a_y;
				row[2] = a_z;
				row[3] = a_w;
			};
			const bool worldSpace = Field<std::uint8_t>(a_slot.property.data(), 0x88 - kPropertyStart) != 0;
			const float* w = a_slot.world;  // row-major 3x4, rotation times scale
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
			auto& snapshots = Snapshots::Get();
			for (auto& write : a_chunk.writes) {
				auto* record = static_cast<Snapshots::Record*>(write.state);
				if (!record || write.rows < 2 * kRowsPerUnit)
					continue;
				const std::uint32_t blockQuads = write.rows / kRowsPerUnit - 1;
				const auto* slot = snapshots.Take(*record, blockQuads);
				if (!slot) {
					// No snapshot yet: a header with no quads, so every vertex degenerates.
					std::memset(write.palette, 0, kHeaderRows * 16);
					continue;
				}
				WriteHeader(*slot, input, write.palette);
				if (slot->quads)
					std::memcpy(write.palette + kHeaderRows * 4, slot->vertices.data(), std::size_t(slot->quads) * kQuadBytes);
				std::memcpy(write.world, slot->world, sizeof(write.world));
				std::memcpy(write.bound, slot->bound, sizeof(write.bound));
				write.placed = true;
			}
		}

		void EndRun(const Api::PaletteRowsRun&)
		{
			Snapshots::Get().EndRun();
		}
	}

	void RegisterRows(Api::InstallContext& a_context)
	{
		static_assert(kRowsPerVertex == 3);
		// The quads and the bound change with each update, invisibly to the walk, so these are movers placed every frame.
		a_context.RegisterGeometryType({ .geometryType = kGeometryType,
			.ported = true,
			.itemClass = Api::FrameValueItemClass::EffectParticles,
			.moves = true,
			.paletteUnits = &PaletteUnits });
		globalsSlot = a_context.RegisterFrameGlobals({ .name = "particle-shader", .floats = kGlobalsFloats, .capture = &CaptureGlobals });
		a_context.RegisterPaletteRows({ .name = "particle-shader",
			.itemClass = Api::FrameValueItemClass::EffectParticles,
			.rule = kBlockRule,
			.geometrySource = &GeometrySource,
			.kick = &Kick,
			.beginRun = &BeginRun,
			.sampleChunk = &SampleChunk,
			.endRun = &EndRun });
	}
}
