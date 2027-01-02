#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShaderSnapshots.h"

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Shading/MaterialPort.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <utility>

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		// BSGeometry's update, then the quad writer, which grows the dynamic data when the live particles outgrow it (AE 70953) and writes the quads
		// under the geometry's lock. Slot 0x2D writes no quads.
		constexpr std::size_t kUpdateDownwardSlot = 0x2C;
		constexpr Engine::Offset kUpdateDownward{ { 107058 }, { 100342 } };
	}

	std::uint32_t AllocatedQuads(const RE::BSGeometry& a_geometry)
	{
		const auto& dynamic = static_cast<const RE::BSDynamicTriShape&>(a_geometry).GetDynamicTrishapeRuntimeData();
		return dynamic.dynamicData ? dynamic.dataSize / kQuadBytes : 0u;
	}

	Snapshots::Table Snapshots::table;

	namespace
	{
		/** @brief Under the geometry's lock. The quad writer has returned, so the count and allocation agree. */
		void FillSlot(const RE::BSGeometry& a_geometry, Snapshots::Slot& a_slot)
		{
			auto& shape = const_cast<RE::BSDynamicTriShape&>(static_cast<const RE::BSDynamicTriShape&>(a_geometry));
			const std::uint32_t vertices = static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData().vertexCount;
			auto& dynamic = shape.GetDynamicTrishapeRuntimeData();
			{
				RE::BSSpinLockGuard guard(dynamic.lock);
				const std::uint32_t allocated = dynamic.dynamicData ? dynamic.dataSize / kQuadBytes : 0u;
				a_slot.quads = std::min(vertices / 4, allocated);
				a_slot.vertices.resize(std::size_t(a_slot.quads) * kQuadBytes);
				if (a_slot.quads)
					std::memcpy(a_slot.vertices.data(), dynamic.dynamicData, a_slot.vertices.size());
			}
			if (const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get())
				std::memcpy(a_slot.property.data(), reinterpret_cast<const std::byte*>(property) + kPropertyStart, a_slot.property.size());
			const auto& w = a_geometry.world;
			const auto& r = w.rotate.entry;
			for (int row = 0; row < 3; ++row) {
				a_slot.world[row * 4 + 0] = r[row][0] * w.scale;
				a_slot.world[row * 4 + 1] = r[row][1] * w.scale;
				a_slot.world[row * 4 + 2] = r[row][2] * w.scale;
			}
			a_slot.world[3] = w.translate.x;
			a_slot.world[7] = w.translate.y;
			a_slot.world[11] = w.translate.z;
			a_slot.scale = w.scale;
			const auto& bound = a_geometry.worldBound;
			a_slot.bound[0] = bound.center.x;
			a_slot.bound[1] = bound.center.y;
			a_slot.bound[2] = bound.center.z;
			a_slot.bound[3] = bound.radius;
		}

		/** @brief Pushes a property recapture when its technique or textures changed. The record's writer only. */
		void NoteProperty(const RE::BSGeometry& a_geometry, Snapshots::WriterState& a_state)
		{
			// Core captures a property before TESEffectShader's first update sets its textures, technique and blend pair, and a later update can switch
			// them again. The writer sees them here, after the update, and recaptures the alpha record (the blend mode) or the property record (the
			// technique) and the port's snapshot (the textures). The alpha goes first, so the derivation that follows reads the new blend pair.
			const auto& data = a_geometry.GetGeometryRuntimeData();
			if (const auto* alpha = data.alphaProperty.get()) {
				const std::uint16_t alphaFlags = alpha->alphaFlags;
				if (a_state.alpha != alpha || a_state.alphaFlags != alphaFlags) {
					a_state.alpha = alpha;
					a_state.alphaFlags = alphaFlags;
					Scene::PushAlphaUpdate(alpha, SceneCapture::AlphaRecord::kFlags);
				}
			}
			const auto* property = data.shaderProperty.get();
			if (!property)
				return;
			const auto* bytes = reinterpret_cast<const std::byte*>(property);
			const std::uint32_t technique = TechniqueBitsOf(property);
			const std::array<const void*, 2> textures{ *reinterpret_cast<const void* const*>(bytes + kSourceTexture),
				*reinterpret_cast<const void* const*>(bytes + kGreyscaleTexture) };
			const bool changed = a_state.property != property || a_state.technique != technique || a_state.textures != textures;
			a_state.property = property;
			a_state.technique = technique;
			a_state.textures = textures;
			if (!changed)
				return;
			Scene::PushPropertyUpdate(property, SceneCapture::PropertyRecord::kMaterialOther);
			// Its port captures the property in place of a material.
			MaterialPort::PushCaptureOf(*property);
		}

		/** @brief Whether the geometry's property has what its port needs. The engine attaches a geometry first and fills it in after, with no event. */
		bool Finished(const RE::BSGeometry& a_geometry)
		{
			const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
			return property && (!TechniqueBitsOf(property) || Engine::At<const void*>(property, kGreyscaleTexture));
		}

		// The geometries Core captured too early, by address. One that dies first leaves its entry, which at most costs the next geometry at its
		// address one recapture. The count lets a writer skip the lock.
		std::mutex awaitedLock;
		std::unordered_set<const void*> awaited;
		std::atomic<std::uint32_t> awaitedCount{ 0 };

		/** @brief Pushes a leaf recapture of a geometry that Core captured too early, once its property is finished. Any thread. */
		void NoteUnfollowed(const RE::BSGeometry& a_geometry)
		{
			if (!awaitedCount.load(std::memory_order_acquire) || !Finished(a_geometry))
				return;
			{
				std::scoped_lock lock(awaitedLock);
				if (!awaited.erase(&a_geometry))
					return;
				awaitedCount.store(static_cast<std::uint32_t>(awaited.size()), std::memory_order_release);
			}
			Scene::PushLeafUpdate(a_geometry);
		}

		/** @brief After the engine wrote a_geometry's quads. Any thread. */
		void Capture(const RE::BSGeometry& a_geometry)
		{
			const bool followed = Snapshots::table.Write(&a_geometry, [&](Snapshots::Slot& a_slot, Snapshots::WriterState& a_state) -> std::optional<std::uint32_t> {
				FillSlot(a_geometry, a_slot);
				// A re-capture sizes a new block. Asked once per allocation.
				const std::uint32_t block = a_state.blockQuads.load(std::memory_order_relaxed);
				const std::uint32_t allocated = AllocatedQuads(a_geometry);
				if (block && allocated > block && allocated > a_state.askedQuads) {
					a_state.askedQuads = allocated;
					Extensions::PushPaletteUnitsUpdate(&a_geometry);
				}
				NoteProperty(a_geometry, a_state);
				return a_slot.quads;
			});
			if (!followed)
				NoteUnfollowed(a_geometry);
		}

		struct UpdateHook
		{
			static void thunk(RE::BSGeometry* a_geometry, RE::NiUpdateData* a_data, std::uint32_t a_arg)
			{
				func(a_geometry, a_data, a_arg);
				if (a_geometry)
					Capture(*a_geometry);
			}
			static inline REL::Relocation<decltype(thunk)> func;
			static constexpr std::size_t size = kUpdateDownwardSlot;
		};
	}

	void Snapshots::Install()
	{
		static bool installed = false;
		if (std::exchange(installed, true))
			return;
		REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_BSParticleShaderGeometry[0] };
		const auto* slots = reinterpret_cast<const std::uintptr_t*>(vtable.address());
		if (slots[kUpdateDownwardSlot] != REL::Offset(kUpdateDownward).address())
			logger::info("[DCLF] particle shader snapshots: BSParticleShaderGeometry::UpdateDownwardPass is hooked by {}; DCLF's thunk chains onto it",
				HookSites::ModuleOf(slots[kUpdateDownwardSlot]));
		stl::write_vfunc<kUpdateDownwardSlot, UpdateHook>(RE::VTABLE_BSParticleShaderGeometry[0]);
		logger::info("[DCLF] particle shader snapshots installed on BSParticleShaderGeometry's update");
	}

	void Snapshots::NoteCaptured(const RE::BSGeometry& a_geometry)
	{
		if (Finished(a_geometry))
			return;
		std::scoped_lock lock(awaitedLock);
		awaited.insert(&a_geometry);
		awaitedCount.store(static_cast<std::uint32_t>(awaited.size()), std::memory_order_release);
	}

	const Snapshots::Slot* Snapshots::Take(Table::Record& a_record, std::uint32_t a_blockQuads)
	{
		a_record.writer.blockQuads.store(a_blockQuads, std::memory_order_relaxed);
		const auto* slot = table.Take(a_record, [&](std::uint32_t a_quads) { return a_quads <= a_blockQuads; });
		// It can be from before the object got a smaller block.
		return slot && slot->quads <= a_blockQuads ? slot : nullptr;
	}

	namespace
	{
		[[maybe_unused]] const bool g_particleShaderHolders = RegisterSnapshotHolders<Snapshots::table>("DCLF.ParticleShader.Records", "DCLF.ParticleShader.Retired");
	}
}
