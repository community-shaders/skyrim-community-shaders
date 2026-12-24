#include "GrassCapture.h"
#include "Snapshot/EngineReads.h"

#include "GrassMeshLibrary.h"
#include "EnginePorts/Engine.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/NativeHooks.h"
#include "Utils/VersionedRelocation.h"

#include <thread>

namespace GrassShared
{
	namespace
	{
		constexpr uint32_t kMaxSinks = 2;

		// Filled before InstallCapture, during PostPostLoad, then only read; the count publishes each entry.
		std::array<Sink, kMaxSinks> sinks{};
		std::atomic<uint32_t> sinkCount{ 0 };

		// Every hook hands its event to the sinks under this lock, so each sink sees one order of a shape's lifecycle: a group's
		// removal is handed on before a later group can reuse its index. Recursive, in case an engine call made under it reaches
		// another hook.
		std::recursive_mutex lifecycleMutex;

		// The grass shapes LoadGrassType named, with the groups handed on of each (under lifecycleMutex): the attach scan's, which
		// finds the groups the engine attached from its queue without AddGroup.
		std::unordered_map<RE::BSMultiStreamInstanceTriShape*, std::unordered_set<uint32_t>> namedShapes;
		// Set by the queued producers (DoneAddingInstances' queued chunks, the queued GID buffer and file adds), taken by the attach.
		std::atomic<bool> pendingAttach{ false };

		std::atomic<uint64_t> nextSeq{ 1 };
		std::atomic<RE::BSShader*> grassShader{ nullptr };

		// Set while this thread runs one of the engine's group adds (AddGroup, the GID buffer and file loaders, their queued forms).
		thread_local bool inGroupAdd = false;

		/** @brief Marks the engine's group add on this thread, restoring the outer state when nested. */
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

		uint64_t TakeSeq() { return nextSeq.fetch_add(1, std::memory_order_relaxed); }

		template <class F>
		void ForEachSink(F&& f)
		{
			const uint32_t n = sinkCount.load(std::memory_order_acquire);
			for (uint32_t i = 0; i < n; ++i)
				f(sinks[i]);
		}

		bool IsGrassProperty(const RE::BSShaderProperty* prop)
		{
			return prop && prop->GetRTTI() == globals::rtti::BSGrassShaderPropertyRTTI.get();
		}

		/** @brief The engine's lock over a shape's instance groups, as Grass Optimizations' store takes it. */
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

		/** @brief Reads TruePBR's grass material, which SetupGrassMaterial interned when it set kMenuScreen. */
		void ReadPbr(AddEvent::Pbr& out, RE::BSShaderMaterial* material)
		{
			const auto* pbr = static_cast<const BSLightingShaderMaterialPBR*>(material);
			const auto& defaults = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState)->GetRuntimeData();
			const RE::NiSourceTexture* white = defaults.defaultTextureWhite.get();
			const RE::NiSourceTexture* black = defaults.defaultTextureBlack.get();

			out.normal = pbr->normalTexture.get();
			out.rmaos = pbr->rmaosTexture.get();
			out.features0 = (pbr->featuresTexture0 && pbr->featuresTexture0.get() != white) ? pbr->featuresTexture0.get() : nullptr;
			out.features1 = (pbr->featuresTexture1 && pbr->featuresTexture1.get() != white) ? pbr->featuresTexture1.get() : nullptr;
			out.emissive = (pbr->emissiveTexture && pbr->emissiveTexture.get() != black) ? pbr->emissiveTexture.get() : nullptr;

			const auto constants = TruePBR::GetGrassPBRConstants(pbr);
			out.flags = constants.flags;
			std::copy_n(constants.params1, 3, out.params1);
			std::copy_n(constants.params2, 4, out.params2);
			std::copy_n(constants.params3, 4, out.params3);
			std::copy_n(constants.params4, 4, out.params4);
			out.fuzzRoughness = constants.params5[0];
		}

		/**
		 * @brief Reads one group's records and the shape's state now, under the engine's group lock, and hands it to the add sinks.
		 * A group it cannot read is logged and left out.
		 */
		void CaptureGroup(RE::BSMultiStreamInstanceTriShape* shape, uint32_t index, AddEvent::Source source)
		{
			bool wanted = false;
			ForEachSink([&](const Sink& sink) { wanted |= sink.add != nullptr; });
			if (!wanted)
				return;

			auto& geometry = shape->GetGeometryRuntimeData();
			auto* prop = static_cast<RE::BSGrassShaderProperty*>(geometry.shaderProperty.get());
			const uint64_t descVal = *reinterpret_cast<const uint64_t*>(&geometry.vertexDesc);

			EngineGroupLock engineLock;
			const auto& groups = shape->GetMultiStreamTrishapeRuntimeData().instanceGroups;
			const auto* group = index < groups.size() ? groups[index] : nullptr;
			if (!group || !group->instanceCount)
				return;
			const auto* vertexBuffer = group->vertexBuffer;
			const uint32_t count = group->instanceCount;
			// The engine writes the width's low 32 bits only (the field is 64): the rest can be anything.
			const uint32_t stride = vertexBuffer ? static_cast<uint32_t>(vertexBuffer->byteWidth) / count : 0;

			auto* tex = prop->GetBaseTexture();
			auto* material = prop->material;
			auto* rendererData = geometry.rendererData;
			if (!vertexBuffer || !vertexBuffer->m_data || stride != kGrassStride || !tex || !material ||
				material->GetType() != RE::BSShaderMaterial::Type::kLighting || !rendererData || !rendererData->vertexBuffer || !rendererData->indexBuffer) {
				// Once a shape: every cell adds a group.
				static std::unordered_set<const void*> logged;
				if (logged.insert(shape).second)
					logger::warn("[GRASS SHARED] '{}' is not drawn: group {} has {} records of {} bytes (expected {}), texture {}, material {}, mesh {}, vertex layout {:016X}",
						shape->name.c_str() ? shape->name.c_str() : "", index, count, stride, kGrassStride, tex != nullptr,
						material && material->GetType() == RE::BSShaderMaterial::Type::kLighting, rendererData && rendererData->vertexBuffer && rendererData->indexBuffer, descVal);
				return;
			}

			AddEvent e;
			e.seq = TakeSeq();
			e.shape = shape;
			e.group = index;
			e.records = static_cast<const uint8_t*>(vertexBuffer->m_data);
			e.count = count;
			e.vertexDesc = descVal;
			e.origin = shape->world.translate;
			RE::NiPoint3 windDirection{ shape->world.rotate.entry[1][0], shape->world.rotate.entry[1][1], shape->world.rotate.entry[1][2] };
			windDirection.Unitize();
			e.windDirection[0] = windDirection.x;
			e.windDirection[1] = windDirection.y;
			e.property = prop;
			e.material = material;
			e.diffuse = tex;
			e.meshKey = rendererData;
			e.vertexBuffer = reinterpret_cast<ID3D11Buffer*>(rendererData->vertexBuffer);
			e.indexBuffer = reinterpret_cast<ID3D11Buffer*>(rendererData->indexBuffer);
			e.triangleCount = (uint32_t)shape->GetTrishapeRuntimeData().triangleCount;
			e.vertexCount = (uint32_t)shape->GetTrishapeRuntimeData().vertexCount;
			e.modelBound = shape->GetModelData().modelBound;
			e.wavePeriod = prop->GetGrassRuntimeData().wavePeriod;
			e.clampMode = (uint32_t)static_cast<RE::BSLightingShaderMaterialBase*>(material)->textureClampMode;
			// A plugin can swap the material and leave TruePBR's flag set.
			e.pbr = prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen) && IsMaterialOfType<BSLightingShaderMaterialPBR>(material);
			e.sphereNormal = prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting);
			e.twoSided = prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided);
			e.uniformScale = prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale);
			if (const auto* alpha = geometry.alphaProperty.get())
				e.alphaRef = static_cast<float>(static_cast<int>(static_cast<float>(alpha->alphaThreshold) * prop->alpha)) / 255.0f;
			if (e.pbr)
				ReadPbr(e.pbrData, material);
			e.source = source;

			ForEachSink([&](const Sink& sink) {
				if (sink.add)
					sink.add(e);
			});
		}

		/** @brief Hands a group the engine added to every sink: by index, then read. */
		void AddedGroup(RE::BSMultiStreamInstanceTriShape* shape, uint32_t index, AddEvent::Source source)
		{
			if (!shape || index == UINT32_MAX || !IsGrassProperty(shape->GetGeometryRuntimeData().shaderProperty.get()))
				return;

			std::scoped_lock lock(lifecycleMutex);
			if (const auto it = namedShapes.find(shape); it != namedShapes.end())
				it->second.insert(index);
			ForEachSink([&](const Sink& sink) {
				if (sink.group)
					sink.group(shape, index);
			});
			CaptureGroup(shape, index, source);
		}

		/**
		 * @brief After the engine attached its queued groups: the index sinks scan for theirs; the add sinks get every named shape's
		 * group not handed on yet, read.
		 */
		void AttachedGroups()
		{
			std::scoped_lock lock(lifecycleMutex);
			ForEachSink([&](const Sink& sink) {
				if (sink.attached)
					sink.attached();
			});

			std::vector<std::pair<RE::BSMultiStreamInstanceTriShape*, uint32_t>> attached;
			{
				EngineGroupLock engineLock;
				for (auto& [shape, known] : namedShapes) {
					const auto& data = shape->GetMultiStreamTrishapeRuntimeData();
					if (known.size() == data.activeGroupCount)
						continue;
					for (uint32_t index = 0; index < data.instanceGroups.size(); ++index)
						if (data.instanceGroups[index] && known.insert(index).second)
							attached.emplace_back(shape, index);
				}
			}
			for (const auto& [shape, index] : attached)
				CaptureGroup(shape, index, AddEvent::Source::Queued);
		}

		struct Hooks
		{
			struct BSMultiStreamInstanceTriShape_dtor
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* This)
				{
					{
						std::scoped_lock lock(lifecycleMutex);
						const uint64_t seq = TakeSeq();
						ForEachSink([&](const Sink& sink) {
							if (sink.remove)
								sink.remove(This, seq);
						});
						// Forgotten here, before the address can be reused, so a later shape at it resolves its own mesh.
						ForgetMesh(This);
						namedShapes.erase(This);
					}
					func(This);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// BSShaderResourceManager's vertex buffer, as a group add makes one for the group's records. Grass and tree LOD groups are drawn
			// from DCLF's or Grass Optimizations' copy of them, so the group keeps the records only: the engine accepts a null GPU
			// buffer, and frees both CPU allocations.
			struct CreateGroupBuffer
			{
				static RE::BSGraphics::VertexBuffer* thunk(void* manager, std::uint32_t byteWidth, void* data, std::uint64_t vertexDesc)
				{
					if (!inGroupAdd || !data)
						return func(manager, byteWidth, data, vertexDesc);
					bool owned = RenderGraph::Engine::GraphMode();
					ForEachSink([&](const Sink& sink) { owned = owned || (sink.ownsRecords && sink.ownsRecords()); });
					if (!owned)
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

			// DoneAddingInstances adds each chunk of generated instances through this virtual, which returns the group index.
			struct AddGroup
			{
				static std::uint32_t thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t count, std::uint16_t* instanceData, std::uint32_t instanceShorts, float boundPadding)
				{
					const auto index = WithGroupAdd([&] { return func(shape, count, instanceData, instanceShorts, boundPadding); });
					AddedGroup(shape, index, AddEvent::Source::Runtime);
					return index;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// Generated grass: each chunk through AddGroup, or (while the engine queues, outside grass cache generation) onto the attach
			// queue, which AttachQueuedGroups drains.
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

			// Vanilla grass shapes are shared by every cell in a 12x12 block, so a cell unload removes its groups here.
			struct RemoveGroup
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* shape, std::uint32_t index)
				{
					std::scoped_lock lock(lifecycleMutex);
					func(shape, index);
					if (index == UINT32_MAX)
						return;
					if (const auto it = namedShapes.find(shape); it != namedShapes.end())
						it->second.erase(index);
					const uint64_t seq = TakeSeq();
					ForEachSink([&](const Sink& sink) {
						if (sink.removeGroup)
							sink.removeGroup(shape, index, seq);
					});
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			struct AddGroupGIDBuffer
			{
				static std::uint32_t thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSMultiStreamInstanceTriShape::GroupHeader* a2, std::uint16_t* a3)
				{
					const auto index = WithGroupAdd([&] { return func(a1, a2, a3); });
					AddedGroup(a1, index, AddEvent::Source::GidBuffer);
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

			// The engine's drain of its attach queue: each queued group into a free slot of its shape's groups, without AddGroup.
			struct AttachQueuedGroups
			{
				static void thunk()
				{
					const bool pending = pendingAttach.exchange(false, std::memory_order_acq_rel);
					func();
					// Work queued during the attach stays pending for the next one as well.
					if (pending || pendingAttach.load(std::memory_order_acquire))
						AttachedGroups();
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			struct AddGroupGIDFile
			{
				static void thunk(RE::BSMultiStreamInstanceTriShape* a1, RE::BSStream* a2)
				{
					// The file loader does not return a group index, so identify the first changed slot.
					static thread_local std::vector<void*> groupsBefore;
					const auto& groups = a1->GetMultiStreamTrishapeRuntimeData().instanceGroups;
					groupsBefore.assign(groups.begin(), groups.end());

					WithGroupAdd([&] { func(a1, a2); });

					uint32_t index = 0;
					while (index < groups.size() && (!groups[index] || (index < groupsBefore.size() && groups[index] == groupsBefore[index])))
						++index;

					if (index < groups.size())
						AddedGroup(a1, index, AddEvent::Source::GidFile);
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
						// The engine hands every cell of a 12x12 block the same shape: only its first naming is news.
						const bool named = RecordMesh(shape, &MeshLibrary().RegisterMesh(modelPath->c_str()));
						ForEachSink([&](const Sink& sink) {
							if (sink.model)
								sink.model(shape, modelPath->c_str());
						});
						// The groups it holds at its first naming, read again for the add sinks (as the store's RegisterModel does for
						// its own), in case one was added before the shape was a grass shape; from here on the attach scan knows it.
						if (named && IsGrassProperty(shape->GetGeometryRuntimeData().shaderProperty.get())) {
							std::vector<uint32_t> indices;
							{
								EngineGroupLock engineLock;
								const auto& groups = shape->GetMultiStreamTrishapeRuntimeData().instanceGroups;
								for (uint32_t i = 0; i < groups.size(); ++i)
									if (groups[i])
										indices.push_back(i);
							}
							namedShapes[shape].insert(indices.begin(), indices.end());
							for (const uint32_t index : indices)
								CaptureGroup(shape, index, AddEvent::Source::Runtime);
						}
					}

					return shape;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// An observer only: records the grass shader once, and leaves the passes as TruePBR's hook of the same slot set them.
			struct BSGrassShaderProperty_GetRenderPasses
			{
				static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry, std::uint32_t renderFlags, RE::BSShaderAccumulator* accumulator)
				{
					auto* renderPasses = func(property, geometry, renderFlags, accumulator);
					if (renderPasses && !grassShader.load(std::memory_order_relaxed)) {
						for (auto* pass = renderPasses->head; pass != nullptr; pass = pass->next) {
							if (pass->shader && pass->shader->shaderType == RE::BSShader::Type::Grass) {
								grassShader.store(pass->shader, std::memory_order_relaxed);
								break;
							}
						}
					}
					return renderPasses;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			static void Install()
			{
				// Every call site must still be a CALL rel32 (another plugin's hook there is chained onto); one patched inline would be
				// written over with a bogus original. A host that cannot run without them checked them first (CaptureCallSites).
				const auto sites = CaptureCallSites();
				for (const auto& site : sites)
					if (*reinterpret_cast<const std::uint8_t*>(site.address) != 0xE8) {
						logger::error("[GRASS SHARED] {} is not a call (another plugin patched it inline); the capture hooks are not installed", site.name);
						return;
					}

				stl::write_vfunc<0x0, BSMultiStreamInstanceTriShape_dtor>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);
				stl::write_vfunc<0x1E, CreateGroupBuffer>(RE::VTABLE_BSShaderResourceManager[0]);
				stl::write_vfunc<0x3A, DoneAddingInstances>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);
				stl::write_vfunc<0x3C, AddGroup>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);
				stl::write_vfunc<0x3D, RemoveGroup>(RE::VTABLE_BSMultiStreamInstanceTriShape[0]);
				stl::write_vfunc<0x2A, BSGrassShaderProperty_GetRenderPasses>(RE::VTABLE_BSGrassShaderProperty[0]);
				NativeHooks::NotNeeded<BSGrassShaderProperty_GetRenderPasses>("the grass draws read the engine's grass shader global first");

				// Queued groups (generated grass, queued cache groups) get their slots when the engine drains its attach queue.
				stl::write_thunk_call<AddQueuedGroupGIDBuffer>(sites[0].address);
				stl::write_thunk_call<AddQueuedGroupGIDFile>(sites[1].address);
				stl::detour_thunk<AttachQueuedGroups>(REL::RelocationID(74603, 76335));

				// Loaded cache groups.
				stl::write_thunk_call<AddGroupGIDBuffer>(sites[2].address);
				stl::write_thunk_call<AddGroupGIDFile>(sites[3].address);

				// Record each grass type's source .nif path alongside its shape.
				// NGIO can call the loader outside the engine's grass tasks.
				stl::detour_thunk<LoadGrassType>(REL::RelocationID(15214, 15383));

				logger::info("[GRASS SHARED] Installed capture hooks");
			}
		};
	}

	void AddSink(const Sink& sink)
	{
		const uint32_t n = sinkCount.load(std::memory_order_relaxed);
		if (n >= kMaxSinks) {
			logger::error("[GRASS SHARED] sink rejected: all {} slots are taken", kMaxSinks);
			return;
		}
		sinks[n] = sink;
		sinkCount.store(n + 1, std::memory_order_release);
	}

	void InstallCapture()
	{
		static std::once_flag once;
		std::call_once(once, [] { Hooks::Install(); });
	}

	std::array<CallSite, 4> CaptureCallSites()
	{
		return { {
			{ "the grass cache's queued GID buffer add", REL::RelocationID(15205, 15373).address() + Util::VersionedRelocation::Select(0x7FF, 0x756, 0x768) },
			{ "the grass cache's queued GID file add", REL::RelocationID(15206, 15374).address() + REL::Relocate(0x394, 0x384) },
			{ "the grass cache's GID buffer add", REL::RelocationID(15205, 15373).address() + Util::VersionedRelocation::Select(0x806, 0x75D, 0x76F) },
			{ "the grass cache's GID file add", REL::RelocationID(15206, 15374).address() + REL::Relocate(0x39B, 0x38B) },
		} };
	}

	bool CaptureDetourAttached() { return Hooks::AttachQueuedGroups::func.address() != 0; }

	RE::BSShader* GrassShader()
	{
		return grassShader.load(std::memory_order_relaxed);
	}
}
