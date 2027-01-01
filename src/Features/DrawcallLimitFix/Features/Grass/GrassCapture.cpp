// Hooks the engine's grass groups and pushes them as events. Any thread. The engine keeps each grass type of a 12x12 cell block in one
// BSMultiStreamInstanceTriShape, with a group of instances per cell that comes and goes with it.

#include "Features/DrawcallLimitFix/Features/Grass/Grass.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/GrassLighting.h"
#include "Features/GrassOptimizations/GrassMeshLibrary.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Render/Dropped.h"
#include "Snapshot/EngineReads.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace DCLF::Features::Grass
{
	namespace
	{
		// Every hook pushes its events under this lock, so they are in the order of the shape's lifecycle and a group's removal is handed on before
		// a later group can reuse its index. Recursive, in case an engine call made under it reaches another hook.
		std::recursive_mutex lifecycleMutex;

		struct EngineShape
		{
			// The groups handed on, by index. An index the engine used again holds another group, so the group is remembered too.
			std::unordered_map<std::uint32_t, const void*> handedOn;
			// From LoadGrassType, which names the shape. Its groups are then handed on again.
			::GrassMeshLibrary::RegisteredMesh* mesh = nullptr;
			GrassWindClass windClass = GrassWindClass::kNormal;
			bool pinBase = true;        // GrassMeshLibrary::NeedsBasePin of the full mesh
			float canopyHeight = 0.0f;  // GrassLighting::GetCanopyHeight of the full mesh; 0 until it is asked for
		};
		// Under lifecycleMutex. The destructor's hook ends a record before the address can be reused.
		std::unordered_map<RE::BSMultiStreamInstanceTriShape*, EngineShape> engineShapes;
		// Set by the producers that queue groups, taken by the attach.
		std::atomic<bool> pendingAttach{ false };

		// Set while this thread runs one of the engine's group adds.
		thread_local bool inGroupAdd = false;

		/** @brief Restores the outer state when nested. */
		template <class F>
		decltype(auto) WithGroupAdd(F&& add)
		{
			struct Scope
			{
				bool previous = std::exchange(inGroupAdd, true);
				~Scope() { inGroupAdd = previous; }
			} scope;
			return add();
		}

		bool IsGrassProperty(const RE::BSShaderProperty* prop)
		{
			return prop && prop->GetRTTI() == globals::rtti::BSGrassShaderPropertyRTTI.get();
		}

		class EngineGroupLock
		{
		public:
			EngineGroupLock()
			{
				while (_InterlockedCompareExchange(word.get(), 1, 0))
					std::this_thread::yield();
			}
			~EngineGroupLock() { _InterlockedExchange(word.get(), 0); }
			EngineGroupLock(const EngineGroupLock&) = delete;
			EngineGroupLock& operator=(const EngineGroupLock&) = delete;

		private:
			inline static REL::Relocation<volatile long*> word{ REL::RelocationID(524610, 411250) };
		};

		/** @brief SetupGrassMaterial interned the material when it set kMenuScreen. */
		void ReadPbr(BucketSource& a_out, const BSLightingShaderMaterialPBR& a_material)
		{
			const auto& defaults = CS_ENGINE_READ(GraphicsState, globals::game::graphicsState)->GetRuntimeData();
			const auto unless = [](const RE::NiPointer<RE::NiSourceTexture>& a_texture, const RE::NiPointer<RE::NiSourceTexture>& a_placeholder) {
				return a_texture == a_placeholder ? RE::NiPointer<RE::NiSourceTexture>{} : a_texture;
			};
			a_out.normal = a_material.normalTexture;
			a_out.rmaos = a_material.rmaosTexture;
			a_out.features0 = unless(a_material.featuresTexture0, defaults.defaultTextureWhite);
			a_out.features1 = unless(a_material.featuresTexture1, defaults.defaultTextureWhite);
			a_out.emissive = unless(a_material.emissiveTexture, defaults.defaultTextureBlack);
			a_out.displacement = unless(a_material.displacementTexture, defaults.defaultTextureBlack);
			a_out.pbr = ::TruePBR::GetGrassPBRConstants(&a_material);
		}

		GrassWindClass ClassifyWind(const RE::GrassParam* param, float a_canopyHeight)
		{
			if (!param)
				return GrassWindClass::kNormal;

			// Negative marks ground cover, whose magnitude comes from the bounds.
			const float canopyHeight = std::abs(a_canopyHeight);

			if (const auto* grass = RE::TESForm::LookupByID<RE::TESGrass>(param->grassFormID)) {
				using State = RE::TESGrass::GRASS_WATER_STATE;
				const auto state = grass->data.underwater.get();
				const float waterDistance = static_cast<float>(grass->data.distanceFromWaterLevel);

				// "Both" types also grow on dry land, so they keep the air wind. So does a shallow plant ("at most N below") taller than N, which reaches
				// out of the water. "At least N below" plants are kelp and river-bed grass, often taller than N, so they get no height check.
				if (state == State::kBelowOnlyAtLeast)
					return GrassWindClass::kUnderwater;
				if (state == State::kBelowOnlyAtMost && canopyHeight <= waterDistance)
					return GrassWindClass::kUnderwater;
			}

			// Authors freeze ground cover (litter, needles, pebbles) with a near-zero wave period. Tall plants with a low one (lupins) still sway.
			constexpr float kStillWavePeriod = 20.0f;
			constexpr float kStillMaxCanopy = 45.0f;
			if (param->wavePeriod < kStillWavePeriod && canopyHeight < kStillMaxCanopy)
				return GrassWindClass::kStill;

			return GrassWindClass::kNormal;
		}

		/** @brief Hands one group on, or reports it if it can't be read. An index without a group is left for the scan that finds one there. */
		void CaptureGroup(RE::BSMultiStreamInstanceTriShape* shape, EngineShape& known, uint32_t index)
		{
			auto& geometry = shape->GetGeometryRuntimeData();
			auto* prop = static_cast<RE::BSGrassShaderProperty*>(geometry.shaderProperty.get());  // lifetime-ok: the shape holds it during the hook
			const uint64_t descVal = *reinterpret_cast<const uint64_t*>(&geometry.vertexDesc);

			EngineGroupLock engineLock;
			const auto& groups = shape->GetMultiStreamTrishapeRuntimeData().instanceGroups;
			const auto* group = index < groups.size() ? groups[index] : nullptr;
			if (!group)
				return;
			known.handedOn.insert_or_assign(index, group);
			if (!group->instanceCount)
				return;
			const auto* vertexBuffer = group->vertexBuffer;
			const uint32_t count = group->instanceCount;
			// The engine writes only the low 32 bits of this 64-bit field.
			const uint32_t stride = vertexBuffer ? static_cast<uint32_t>(vertexBuffer->byteWidth) / count : 0;

			auto* tex = prop->GetBaseTexture();
			auto* material = prop->material;
			auto* rendererData = geometry.rendererData;
			if (!vertexBuffer || !vertexBuffer->m_data || stride != sizeof(GrassInstances::Instance) || !tex || !material ||
				material->GetType() != RE::BSShaderMaterial::Type::kLighting || !rendererData || !rendererData->vertexBuffer || !rendererData->indexBuffer) {
				NoteDropped("grass",
					std::format("a group of {} byte records (expected {}), texture {}, material {}, mesh {}, vertex layout {:016X}", stride, sizeof(GrassInstances::Instance), tex != nullptr,
						material && material->GetType() == RE::BSShaderMaterial::Type::kLighting, rendererData && rendererData->vertexBuffer && rendererData->indexBuffer, descVal),
					shape->name.c_str() ? shape->name.c_str() : "");
				return;
			}

			Event event{ .kind = Event::Kind::Add, .shape = shape, .group = index, .lodMesh = known.mesh, .instances = std::vector<GrassInstances::Instance>(count) };
			std::memcpy(event.instances.data(), vertexBuffer->m_data, count * sizeof(GrassInstances::Instance));
			const auto& world = shape->world;
			event.origin = { world.translate.x, world.translate.y, world.translate.z };

			auto& key = event.key;
			key.mesh = rendererData;
			key.material = material;
			key.diffuse = tex;
			key.vertexDesc = descVal;
			key.clampMode = (uint32_t)static_cast<RE::BSLightingShaderMaterialBase*>(material)->textureClampMode;  // lifetime-ok: the shape's property holds it during the hook
			// (int)(NiAlphaProperty::alphaThreshold * property alpha) / 255, or 0 without an alpha property.
			if (const auto* alpha = geometry.alphaProperty.get())
				key.alphaRef = static_cast<float>(static_cast<int>(static_cast<float>(alpha->alphaThreshold) * prop->alpha)) / 255.0f;
			// The wind's world direction in xy: the shape's model Y axis, unitized.
			RE::NiPoint3 windDirection{ world.rotate.entry[1][0], world.rotate.entry[1][1], world.rotate.entry[1][2] };
			windDirection.Unitize();
			key.windDirection = { windDirection.x, windDirection.y };
			key.windClass = known.windClass;
			key.pinBase = known.pinBase;
			// SetupGrassMaterial's flag. A plugin can swap the material and leave it set.
			key.pbr = prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen) && IsMaterialOfType<BSLightingShaderMaterialPBR>(material);
			key.sphereNormal = prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting);
			key.uniformScale = prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale);

			auto& source = event.source;
			source.diffuse.reset(tex);
			const auto& bound = shape->GetModelData().modelBound;
			source.boundCenter[0] = bound.center.x;
			source.boundCenter[1] = bound.center.y;
			source.boundCenter[2] = bound.center.z;
			source.modelRadius = bound.radius;
			if (known.canopyHeight == 0.0f)
				known.canopyHeight = GrassLighting::GetCanopyHeight(shape);
			source.canopyHeight = known.canopyHeight;
			source.wavePeriod = prop->GetGrassRuntimeData().wavePeriod;
			source.triangleCount = shape->GetTrishapeRuntimeData().triangleCount;
			if (key.pbr)
				ReadPbr(source, *static_cast<const BSLightingShaderMaterialPBR*>(material));

			// Held until the render thread leases them.
			event.mesh.key = rendererData;
			event.mesh.vertexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(rendererData->vertexBuffer));
			event.mesh.indexBuffer.copy_from(reinterpret_cast<ID3D11Buffer*>(rendererData->indexBuffer));
			event.mesh.vertexDesc = descVal;
			event.mesh.indexCount = source.triangleCount * 3;
			event.mesh.vertexCount = shape->GetTrishapeRuntimeData().vertexCount;
			events.Push(std::move(event));
		}

		void AddedGroup(RE::BSMultiStreamInstanceTriShape* shape, uint32_t index)
		{
			if (!shape || index == UINT32_MAX || !IsGrassProperty(shape->GetGeometryRuntimeData().shaderProperty.get()))
				return;

			std::scoped_lock lock(lifecycleMutex);
			CaptureGroup(shape, engineShapes[shape], index);
		}

		/** @brief Under lifecycleMutex: takes back the groups that left without RemoveGroup, and hands on those that were not yet. */
		void MatchGroups(RE::BSMultiStreamInstanceTriShape* shape, EngineShape& known)
		{
			auto& handedOn = known.handedOn;
			std::vector<uint32_t> gone, added;
			{
				EngineGroupLock engineLock;
				const auto& groups = shape->GetMultiStreamTrishapeRuntimeData().instanceGroups;
				for (const auto& [index, group] : handedOn)
					if (index >= groups.size() || groups[index] != group)
						gone.push_back(index);
				for (uint32_t index = 0; index < groups.size(); ++index)
					if (const auto it = handedOn.find(index); groups[index] && (it == handedOn.end() || it->second != groups[index]))
						added.push_back(index);
			}
			for (const uint32_t index : gone) {
				handedOn.erase(index);
				events.Push(Event{ .kind = Event::Kind::RemoveGroup, .shape = shape, .group = index });
			}
			for (const uint32_t index : added)
				CaptureGroup(shape, known, index);
		}

		void AttachedGroups()
		{
			std::scoped_lock lock(lifecycleMutex);
			for (auto& [shape, known] : engineShapes)
				if (IsGrassProperty(shape->GetGeometryRuntimeData().shaderProperty.get()))
					MatchGroups(shape, known);
		}

		struct CallSite
		{
			const char* name;
			std::uintptr_t address;
		};
		std::array<CallSite, 4> CaptureCallSites()
		{
			return { {
				{ "the grass cache's queued GID buffer add", REL::RelocationID(15205, 15373).address() + Util::VersionedRelocation::Select(0x7FF, 0x756, 0x768) },
				{ "the grass cache's queued GID file add", REL::RelocationID(15206, 15374).address() + REL::Relocate(0x394, 0x384) },
				{ "the grass cache's GID buffer add", REL::RelocationID(15205, 15373).address() + Util::VersionedRelocation::Select(0x806, 0x75D, 0x76F) },
				{ "the grass cache's GID file add", REL::RelocationID(15206, 15374).address() + REL::Relocate(0x39B, 0x38B) },
			} };
		}

		struct Hooks
		{
			struct BSMultiStreamInstanceTriShape_dtor
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* This)
				{
					{
						std::scoped_lock lock(lifecycleMutex);
						// For every shape, grass or not. The drain ignores those it does not hold.
						events.Push(Event{ .kind = Event::Kind::Remove, .shape = This });
						engineShapes.erase(This);
					}
					func(This);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// The vertex buffer for a group's records. DCLF draws from its own copy, and the engine accepts a null one and frees both CPU allocations.
			struct CreateGroupBuffer
			{
				static RE::BSGraphics::VertexBuffer* thunk(void* manager, std::uint32_t byteWidth, void* data, std::uint64_t vertexDesc)
				{
					if (!inGroupAdd || !data)
						return func(manager, byteWidth, data, vertexDesc);

					auto* vertexBuffer = static_cast<RE::BSGraphics::VertexBuffer*>(RE::malloc(sizeof(RE::BSGraphics::VertexBuffer)));
					void* copy = RE::malloc(byteWidth);
					std::memcpy(copy, data, byteWidth);
					vertexBuffer->buffer = nullptr;
					vertexBuffer->m_data = copy;
					vertexBuffer->byteWidth = byteWidth;
					return vertexBuffer;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// DoneAddingInstances adds each chunk of generated instances through this virtual.
			struct AddGroup
			{
				static std::uint32_t thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t count, std::uint16_t* instanceData, std::uint32_t instanceShorts, float boundPadding)
				{
					const auto index = WithGroupAdd([&] { return func(shape, count, instanceData, instanceShorts, boundPadding); });
					AddedGroup(shape, index);
					return index;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// Generated grass: each chunk goes through AddGroup, or onto the attach queue while the engine queues.
			struct DoneAddingInstances
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSTArray<std::uint32_t>& groupIndices)
				{
					pendingAttach.store(true, std::memory_order_release);
					WithGroupAdd([&] { func(shape, groupIndices); });
					pendingAttach.store(true, std::memory_order_release);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// Every cell of a 12x12 block shares a grass shape, so a cell unload removes its groups here.
			struct RemoveGroup
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t index)
				{
					std::scoped_lock lock(lifecycleMutex);
					func(shape, index);
					if (index == UINT32_MAX)
						return;
					if (const auto it = engineShapes.find(shape); it != engineShapes.end())
						it->second.handedOn.erase(index);
					events.Push(Event{ .kind = Event::Kind::RemoveGroup, .shape = shape, .group = index });
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			struct AddGroupGIDBuffer
			{
				static std::uint32_t thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSMultiStreamInstanceTriShape::GroupHeader* a2, std::uint16_t* a3)
				{
					const auto index = WithGroupAdd([&] { return func(a1, a2, a3); });
					AddedGroup(a1, index);
					return index;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			struct AddQueuedGroupGIDBuffer
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSMultiStreamInstanceTriShape::GroupHeader* header, std::uint16_t* instanceData, RE::BSTArray<std::uint32_t>& groupIndices)
				{
					pendingAttach.store(true, std::memory_order_release);
					WithGroupAdd([&] { func(shape, header, instanceData, groupIndices); });
					pendingAttach.store(true, std::memory_order_release);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			struct AddQueuedGroupGIDFile
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* shape, RE::BSStream* stream, RE::BSTArray<std::uint32_t>& groupIndices)
				{
					pendingAttach.store(true, std::memory_order_release);
					WithGroupAdd([&] { func(shape, stream, groupIndices); });
					pendingAttach.store(true, std::memory_order_release);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// Puts each queued group into a free slot of its shape, without AddGroup.
			struct AttachQueuedGroups
			{
				static void thunk()
				{
					const bool pending = pendingAttach.exchange(false, std::memory_order_acq_rel);
					func();
					if (pending || pendingAttach.load(std::memory_order_acquire))
						AttachedGroups();
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			struct AddGroupGIDFile
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSStream* a2)
				{
					WithGroupAdd([&] { func(a1, a2); });
					// The file loader does not return a group index.
					if (!a1 || !IsGrassProperty(a1->GetGeometryRuntimeData().shaderProperty.get()))
						return;
					std::scoped_lock lock(lifecycleMutex);
					MatchGroups(a1, engineShapes[a1]);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			struct LoadGrassType
			{
				static RE::BSMultiStreamInstanceTriShape* thunk(RE::BGSGrassManager* grassManager, RE::GrassParam* a_param, uint32_t CellXDivided, uint32_t CellYDivided, uint64_t* typeKey, RE::BSFixedString* modelPath)
				{
					auto* shape = func(grassManager, a_param, CellXDivided, CellYDivided, typeKey, modelPath);

					if (shape && modelPath && modelPath->c_str() && *modelPath->c_str()) {
						std::scoped_lock lock(lifecycleMutex);
						// Every cell of a 12x12 block gets the same shape, so only its first naming is news.
						auto* mesh = &::GrassMeshLibrary::Get().RegisterMesh(modelPath->c_str());
						auto& known = engineShapes[shape];
						if (std::exchange(known.mesh, mesh) != mesh) {
							known.canopyHeight = GrassLighting::GetCanopyHeight(shape);
							known.windClass = ClassifyWind(a_param, known.canopyHeight);
							known.pinBase = ::GrassMeshLibrary::NeedsBasePin(shape);
							// Handed on again, now with the mesh and wind.
							if (IsGrassProperty(shape->GetGeometryRuntimeData().shaderProperty.get())) {
								known.handedOn.clear();
								MatchGroups(shape, known);
							}
						}
					}

					return shape;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			static void Install()
			{
				// These chain onto another plugin's hook. PreflightHooks checked that each is a CALL.
				const auto sites = CaptureCallSites();

				stl::write_vfunc<0x0, BSMultiStreamInstanceTriShape_dtor>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);
				stl::write_vfunc<0x1E, CreateGroupBuffer>(RE::VTABLE_BSShaderResourceManager[0]);
				stl::write_vfunc<0x3A, DoneAddingInstances>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);
				stl::write_vfunc<0x3C, AddGroup>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);
				stl::write_vfunc<0x3D, RemoveGroup>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);

				stl::write_thunk_call<AddQueuedGroupGIDBuffer>(sites[0].address);
				stl::write_thunk_call<AddQueuedGroupGIDFile>(sites[1].address);
				stl::detour_thunk<AttachQueuedGroups>(REL::RelocationID(74603, 76335));

				stl::write_thunk_call<AddGroupGIDBuffer>(sites[2].address);
				stl::write_thunk_call<AddGroupGIDFile>(sites[3].address);

				// NGIO can call the loader outside the engine's grass tasks.
				stl::detour_thunk<LoadGrassType>(REL::RelocationID(15214, 15383));

				logger::info("[DCLF] grass: installed the capture hooks");
			}
		};
	}

	void InstallHooks()
	{
		Hooks::Install();
		HookSites::NoteDetour("the grass capture's attach queue detour", Hooks::AttachQueuedGroups::func.address());
	}

	void PreflightHooks()
	{
		for (const auto& site : CaptureCallSites())
			HookSites::RequireCall(site.name, site.address);
	}
}
