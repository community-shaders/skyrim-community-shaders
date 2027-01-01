// Also defines the material-write sink in Api/MaterialWrites.h.

#include "SceneRenderer/Shading/MaterialWrites.h"

#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"

#include "EnginePorts/MainTick.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"
#include "SceneRenderer/Shading/FollowedWrites.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FaceTint.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"
#include "Utils/Hash.h"

#include <ankerl/unordered_dense.h>

namespace SceneRenderer::MaterialWrites
{
	namespace
	{
		RenderGraph::Frame::EventQueue<const void*, 8192>& ShadingQueue()
		{
			// Drained by the scene pass for the next frame's shading sample. It is per frame, so it wakes no pass.
			static RenderGraph::Frame::EventQueue<const void*, 8192> queue;
			return queue;
		}
		/** @brief In a write hook. The scene record takes the inputs before the sample is queued, and the material's alpha for the forward sort. */
		void QueueShading(const RE::BSShaderProperty* a_property)
		{
			ScenePublish::ValueLane::PublishShading(a_property);
			ScenePublish::ValueLane::PublishMaterialAlpha(*a_property);
			ShadingQueue().Push(a_property);
		}

		// ---- Hooks.
		// Which member of the property or material the controller writes, at +0x50.
		std::uint32_t ControllerType(const RE::NiTimeController* a_controller)
		{
			return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::byte*>(a_controller) + 0x50);
		}

		void NoteTarget(const RE::NiTimeController* a_controller)
		{
			// These controllers only attach to a BSLightingShaderProperty and write through its material at +0x78.
			auto* property = static_cast<const RE::BSShaderProperty*>(a_controller->target);
			if (property && property->material)
				NoteWritten(property->material);
		}

		// Controller destination tables for AE 1.6.1170 and SE 1.5.97: float Update AE 108364 / SE 101371, whose tables hold indices, and colour
		// Update AE 108398 / SE 101405, with byte offsets. The GOG build's hold 1.6.1170's values. Other runtimes keep the conservative
		// notification.
		const std::uint32_t* FloatDestinations()
		{
			return reinterpret_cast<const std::uint32_t*>(REL::Offset(Engine::Address::kFloatControllerTargets).address());
		}
		bool ControllerDestinationTablesKnown()
		{
			static const bool known = Util::Runtime::Running() != Util::Runtime::Game::Ae17104 &&
			                          Engine::Address::kFloatControllerTargets.Known() && Engine::Address::kColorControllerTargets.Known();
			return known;
		}
		const std::uint32_t* ColourDestinations()
		{
			return reinterpret_cast<const std::uint32_t*>(REL::Offset(Engine::Address::kColorControllerTargets).address());
		}

		// Each controller handler records its case on PRE, with scratch[0] the case, [6] the type and [7] the property, and finishes it on POST.
		enum ControllerCase : std::uintptr_t
		{
			kEmissive = 1,  // the property's emissive multiplier or colour
			kTransforms,    // float controller types above 0x13
			kDestination,   // a material member the AE destination tables name
			kOther,         // the conservative notification
		};

		// BSLightingShaderPropertyFloatController::Update (AE 108364, vtable slot 0x27). Type 0xb writes the emissive multiplier, types above 0x13
		// the texture-transform buffers, every other type a material field. A write that moved only the transforms captures nothing, since they are patched
		// into every row each frame from the texcoord records.
		void OnFloatController(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* controller = SceneWriter::Arg<RE::NiTimeController*>(a_event, 0);
			if (SceneWriter::IsPre(a_event)) {
				const auto type = ControllerType(controller);
				auto* property = static_cast<RE::BSLightingShaderProperty*>(controller->target);
				a_scratch[6] = type;
				a_scratch[7] = reinterpret_cast<std::uintptr_t>(property);
				if (type == 0xb && property) {
					a_scratch[0] = kEmissive;
					std::memcpy(&a_scratch[1], &property->emissiveMult, sizeof(property->emissiveMult));
				} else if (type > 0x13 && property && property->material) {
					a_scratch[0] = kTransforms;
					a_scratch[1] = reinterpret_cast<std::uintptr_t>(property->material);
				} else if (type <= 0x13 && type != 0xb && property && property->material && ControllerDestinationTablesKnown()) {
					auto* material = property->material;
					const auto offset = std::size_t(FloatDestinations()[type]) * sizeof(float);
					a_scratch[0] = kDestination;
					a_scratch[1] = reinterpret_cast<std::uintptr_t>(material);
					std::memcpy(&a_scratch[2], reinterpret_cast<const std::byte*>(material) + offset, sizeof(std::uint32_t));
				} else
					a_scratch[0] = kOther;
				return;
			}
			const auto type = static_cast<std::uint32_t>(a_scratch[6]);
			auto* property = reinterpret_cast<RE::BSLightingShaderProperty*>(a_scratch[7]);
			switch (a_scratch[0]) {
			case kEmissive:
				if (std::memcmp(&a_scratch[1], &property->emissiveMult, sizeof(property->emissiveMult)) != 0)
					QueueShading(property);
				break;
			case kTransforms:
				// After a swap during the update, the current material is captured, which the property keeps alive.
				if (property->material && reinterpret_cast<std::uintptr_t>(property->material) != a_scratch[1])
					MaterialPort::PushCaptureOf(*property);
				break;
			case kDestination:
				{
					auto* material = reinterpret_cast<RE::BSShaderMaterial*>(a_scratch[1]);
					const auto offset = std::size_t(FloatDestinations()[type]) * sizeof(float);
					// After a swap the old material may be gone, so the current one is captured instead. A member's shading takes the material's alpha, so its
					// dependents are resampled too.
					if (property->material != material ||
						std::memcmp(&a_scratch[2], reinterpret_cast<const std::byte*>(material) + offset, sizeof(std::uint32_t)) != 0) {
						NoteWritten(property->material);
						QueueShading(property);
					}
					break;
				}
			default:
				if (type != 0xb && type <= 0x13) {
					NoteTarget(controller);
					if (property)
						QueueShading(property);
				}
				break;
			}
		}

		// BSLightingShaderPropertyColorController::Update (AE 108398, slot 0x27). Type 1 writes the emissive colour, every other type a material's.
		void OnColorController(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			constexpr std::size_t kColour = 12;
			auto* controller = SceneWriter::Arg<RE::NiTimeController*>(a_event, 0);
			if (SceneWriter::IsPre(a_event)) {
				const auto type = ControllerType(controller);
				auto* property = static_cast<RE::BSLightingShaderProperty*>(controller->target);
				a_scratch[6] = type;
				a_scratch[7] = reinterpret_cast<std::uintptr_t>(property);
				if (type == 1 && property && property->emissiveColor) {
					a_scratch[0] = kEmissive;
					std::memcpy(&a_scratch[1], property->emissiveColor, kColour);
				} else if (type != 1 && property && property->material && ControllerDestinationTablesKnown()) {
					auto* material = property->material;
					a_scratch[0] = kDestination;
					a_scratch[1] = reinterpret_cast<std::uintptr_t>(material);
					std::memcpy(&a_scratch[2], reinterpret_cast<const std::byte*>(material) + ColourDestinations()[type], kColour);
				} else
					a_scratch[0] = kOther;
				return;
			}
			const auto type = static_cast<std::uint32_t>(a_scratch[6]);
			auto* property = reinterpret_cast<RE::BSLightingShaderProperty*>(a_scratch[7]);
			switch (a_scratch[0]) {
			case kEmissive:
				if (!property->emissiveColor || std::memcmp(&a_scratch[1], property->emissiveColor, kColour) != 0)
					QueueShading(property);
				break;
			case kDestination:
				{
					auto* material = reinterpret_cast<RE::BSShaderMaterial*>(a_scratch[1]);
					// As the float controller's.
					if (property->material != material ||
						std::memcmp(&a_scratch[2], reinterpret_cast<const std::byte*>(material) + ColourDestinations()[type], kColour) != 0)
						NoteWritten(property->material);
					break;
				}
			default:
				if (type != 1)
					NoteTarget(controller);
				break;
			}
		}

		// The in-place rewrites of the 14 Lighting material classes: BSShaderMaterial 02 and BSLightingShaderMaterialBase 08-0A.
		void OnMaterialRewrite(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* material = SceneWriter::Arg<RE::BSShaderMaterial*>(a_event, 0);
			NoteWritten(material);
			NoteSetterWrite(nullptr, material);
		}

		/**
		 * @brief Captures again every material under a_root that names one of a_textures, whose renderer texture the engine replaced. A null stands
		 * for any texture named FaceTint::kPlayerFaceTint. Returns how many it found.
		 */
		std::uint32_t NoteTexturesReplaced(RE::NiAVObject* a_root, std::span<const RE::NiPointer<RE::NiSourceTexture>> a_textures)
		{
			if (!a_root)
				return 0;
			std::uint32_t found = 0;
			auto snapshot = std::make_unique<MaterialPort::MaterialSnapshot>();
			RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_geometry) {
				const auto* property = a_geometry->GetGeometryRuntimeData().shaderProperty.get();
				const auto* material = property ? property->material : nullptr;
				if (!material || !MaterialPort::Capture(*material, *snapshot))
					return RE::BSVisit::BSVisitControl::kContinue;
				for (std::uint32_t i = 0; i < snapshot->textureCount; ++i) {
					const auto* texture = snapshot->At<const RE::NiSourceTexture*>(snapshot->textures[i].offset);
					if (texture && std::ranges::any_of(a_textures, [&](const auto& a_texture) {
							return a_texture ? a_texture.get() == texture : texture->name == Snapshot::FaceTint::kPlayerFaceTint;
						})) {
						NoteWritten(material);
						++found;
						break;
					}
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
			return found;
		}

		bool installed = false;

		/** @brief Texture objects captured with no renderer view, by identity, until their load hook runs. */
		struct LoadWatch
		{
			std::mutex lock;
			ankerl::unordered_dense::map<const void*, std::vector<TextureLoads*>> textures;  // with the queues their watchers drain
			std::atomic<std::uint32_t> count{ 0 };                                           // textures.size(), read without the lock
		};
		LoadWatch& Watched()
		{
			static LoadWatch watch;
			return watch;
		}

		/**
		 * @brief BSShaderResourceManager vfunc 0xd0 (SE 101532, AE 108531), LoadTexture(NiSourceTexture*): stores the renderer texture at +0x48, which a
		 * texture field's view comes from. Engine Fixes replaces the slot with its own loader at plugin load; this wraps whichever is there.
		 */
		struct LoadTexture
		{
			static std::uintptr_t thunk(void* a_manager, void* a_texture, std::uintptr_t a_r8, std::uintptr_t a_r9)
			{
				const auto result = func(a_manager, a_texture, a_r8, a_r9);
				auto& watch = Watched();
				if (!a_texture || !watch.count.load(std::memory_order_acquire))
					return result;
				std::vector<TextureLoads*> watchers;
				{
					std::scoped_lock lock(watch.lock);
					if (const auto it = watch.textures.find(a_texture); it != watch.textures.end()) {
						watchers = std::move(it->second);
						watch.textures.erase(it);
					}
					watch.count.store(static_cast<std::uint32_t>(watch.textures.size()), std::memory_order_release);
				}
				for (auto* loads : watchers) {
					TextureLoaded loaded;
					loaded.texture = a_texture;
					loaded.view.copy_from(MaterialPort::ViewOf(a_texture));
					loaded.sequence = SceneCapture::NextSequence();
					loads->Push(std::move(loaded));
				}
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		SceneWriter::FollowCall(SWF_HOOK_FLOAT_CONTROLLER_UPDATE, &OnFloatController);
		SceneWriter::FollowCall(SWF_HOOK_COLOR_CONTROLLER_UPDATE, &OnColorController);
		for (const std::uint32_t hook : { SWF_HOOK_MATERIAL_COPY_MEMBERS, SWF_HOOK_MATERIAL_LOAD_TEXTURE_SET, SWF_HOOK_MATERIAL_CLEAR_TEXTURES,
				 SWF_HOOK_MATERIAL_RECEIVE_VALUES })
			SceneWriter::FollowCall(hook, &OnMaterialRewrite, SWF_PHASE_POST);
		logger::info("[DCLF] material write hooks subscribed: float and colour controllers, 14 material classes");
		// After every plugin's load, so Engine Fixes' loader, if present, is the slot this wraps.
		stl::write_vfunc<0x1A, LoadTexture>(RE::VTABLE_BSShaderResourceManager[0]);
		// A writer on a frame job may store beside its setter until the jobs are joined, and may be back in each update, so these writes are read at
		// each join.
		if (!::RenderGraph::Engine::MainTick::AddIdle("DCLF's material reads after the frame jobs", &ReadAfterJobs))
			::RenderGraph::Fatal("Drawcall Limit Fix", "the frame-job wait is not hooked, so what plugins store into materials on frame jobs would not be read.");
		installed = true;
	}

	void WatchTextureLoad(const void* a_texture, TextureLoads& a_loads)
	{
		if (!a_texture)
			return;
		auto& watch = Watched();
		std::scoped_lock lock(watch.lock);
		if (auto& watchers = watch.textures[a_texture]; std::ranges::find(watchers, &a_loads) == watchers.end())
			watchers.push_back(&a_loads);
		watch.count.store(static_cast<std::uint32_t>(watch.textures.size()), std::memory_order_release);
	}

	void NoteFaceTintsReplaced(std::vector<RE::NiPointer<RE::NiSourceTexture>> a_heads)
	{
		if (!installed || a_heads.empty())
			return;
		// A head whose 3D is not attached yet is not under the player for the task below, but its material may be captured already.
		for (const auto& head : a_heads) {
			if (!head)
				continue;
			TextureLoaded loaded;
			loaded.texture = head.get();
			loaded.view.copy_from(MaterialPort::ViewOf(head.get()));
			loaded.sequence = SceneCapture::NextSequence();
			loaded.replaced = true;
			textureLoads.Push(std::move(loaded));
		}
		auto* tasks = SKSE::GetTaskInterface();
		if (!tasks)
			return;
		// The callers may run on the loading loop's thread or under the tint queue's lock.
		tasks->AddTask([heads = std::move(a_heads)] {
			auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
			const std::uint32_t found = player ? NoteTexturesReplaced(player->Get3D1(false), heads) + NoteTexturesReplaced(player->Get3D1(true), heads) : 0;
			logger::info("[DCLF] face tint: {} heads got new textures; {} of the player's materials captured again", heads.size(), found);
		});
	}

	void NoteWritten(const RE::BSShaderMaterial* a_material) { MaterialPort::PushCapture(a_material); }

	void NoteShading(const RE::BSShaderProperty* a_property)
	{
		if (a_property)
			QueueShading(a_property);
	}

	void DrainShadingChanges(std::vector<const void*>& a_out)
	{
		ShadingQueue().Drain([&](const void* a_property) { a_out.push_back(a_property); });
	}

	namespace
	{
		/** @brief Held until it is read again (ReadAfterSetters, ReadAfterJobs). */
		struct SetterWrite
		{
			RE::NiPointer<RE::BSShaderProperty> property;  // null for a material rewrite
			RE::BSShaderMaterial* material = nullptr;      // one count (MaterialPort::TakeMaterial, TakeReference)
			std::uint64_t materialHash = 0;                // as the last hook that captured it saw it, 0 when none did
			std::uint64_t propertyHash = 0;                // the per-object values as the last hook saw them
			bool mainThread = true;                        // every note came from the main thread
		};
		struct SetterKey
		{
			const void* material;
			const void* property;
			bool operator==(const SetterKey&) const = default;
		};
		struct SetterKeyHash
		{
			using is_avalanching = void;
			std::uint64_t operator()(const SetterKey& a_key) const noexcept
			{
				return ankerl::unordered_dense::detail::wyhash::hash(reinterpret_cast<std::uintptr_t>(a_key.material) * 31 ^
																	 reinterpret_cast<std::uintptr_t>(a_key.property));
			}
		};
		struct SetterWrites
		{
			std::mutex lock;
			ankerl::unordered_dense::map<SetterKey, SetterWrite, SetterKeyHash> entries;
			std::atomic<std::uint64_t> taken{ 0 };
		};
		SetterWrites& Setters()
		{
			static SetterWrites writes;
			return writes;
		}

		/** @brief Without the count and the texture transforms, which a frame reads itself. */
		std::uint64_t MaterialHash(const RE::BSShaderMaterial& a_material)
		{
			thread_local auto snapshot = std::make_unique<MaterialPort::MaterialSnapshot>();
			if (!MaterialPort::Capture(a_material, *snapshot))
				return 1;
			constexpr std::size_t from = 0x2c;
			const std::size_t size = std::min<std::size_t>(snapshot->size, snapshot->bytes.size());
			Util::Fnv1a hash;
			hash.Bytes(&snapshot->vtable, sizeof(snapshot->vtable));
			if (size > from)
				hash.Bytes(snapshot->bytes.data() + from, size - from);
			return hash.Value();
		}

		/** @brief What a writer stores beside a setter: flags, material, and emissive multiple and colour. */
		std::uint64_t PropertyHash(const RE::BSShaderProperty& a_property)
		{
			const auto flags = a_property.flags.underlying();
			const void* material = a_property.material;
			Util::Fnv1a hash;
			hash.Bytes(&flags, sizeof(flags)).Bytes(&material, sizeof(material));
			if (const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property)) {
				hash.Bytes(&lighting->emissiveMult, sizeof(lighting->emissiveMult));
				const auto* emissive = lighting->emissiveColor;
				hash.Bytes(&emissive, sizeof(emissive));
				// Only its own colour lives as long as the property. An external emittance's changes have hooks of their own.
				if (emissive && a_property.flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kOwnEmit))
					hash.Bytes(emissive, sizeof(*emissive));
			}
			return hash.Value();
		}

		using EffectProperty = RE::NiPointer<RE::BSShaderProperty>;
		/** @brief The effect properties a plugin's update gave a material, into which its later runs may still store. Main thread. */
		struct RepeatedWriter
		{
			bool running = false;                                          // between BeginRepeatedWriter and EndRepeatedWriter
			FollowedWrites<RE::NiPointer<RE::BSShaderProperty>> followed;  // holder: MaterialWrites.FollowedEffects
		};
		RepeatedWriter& Repeated()
		{
			// Never destroyed: nothing may release engine objects while the process is torn down.
			static auto* writer = new RepeatedWriter;
			return *writer;
		}

		bool OnlyFollowed(const EffectProperty& a_property) { return a_property->GetRefCount() <= 1; }

		void ReleaseEffect(EffectProperty a_property)
		{
			Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(a_property)));
		}

		[[maybe_unused]] const bool g_followedHolder = Snapshot::Holders::Register({ .name = "MaterialWrites.FollowedEffects",
			.bound = Snapshot::Holders::Bound::Record,
			.side = Snapshot::Holders::Side::Game,
			.count = [] { return Snapshot::Holders::Count{ .items = Repeated().followed.Size() }; },
			.holds = "an effect property a plugin's update gave a material, until nothing else holds it" });
		// The writer does not run out of the world, and an effect of an object that stays loaded is followed on after it.
		[[maybe_unused]] const bool g_followedDrain = Snapshot::Holders::AddOutOfWorldDrain(Snapshot::Holders::Side::Game, [] { Repeated().followed.DropUnused(&OnlyFollowed, &ReleaseEffect); });

		/** @brief Whether an effect port captures a_property's material. */
		bool EffectWithMaterial(const RE::BSShaderProperty& a_property)
		{
			auto& property = const_cast<RE::BSShaderProperty&>(a_property);
			return netimmerse_cast<RE::BSEffectShaderProperty*>(&property) && Extensions::PortOfRtti(property.GetRTTI()) != 0;
		}

		ValuesSeen Seen(const RE::BSShaderProperty& a_property)
		{
			const MaterialPort::ScopedMaterial material(a_property);
			return { material.Get() ? MaterialHash(*material.Get()) : 0, PropertyHash(a_property) };
		}

		// The face tint bakes report what they replaced here.
		[[maybe_unused]] const bool faceTintHookSet = (Snapshot::FaceTint::tintsReplaced = &NoteFaceTintsReplaced, true);
	}

	void NoteSetterWrite(const RE::BSShaderProperty* a_property, const RE::BSShaderMaterial* a_material)
	{
		RE::BSShaderMaterial* referenced = nullptr;
		if (a_property) {
			// A property nothing holds yet is still being made: its constructor calls SetMaterial before it sets the emissive colour. Its attach captures
			// it whole.
			if (a_property->GetRefCount() == 0)
				return;
			const bool effect = EffectWithMaterial(*a_property);
			if ((!effect && !netimmerse_cast<const RE::BSLightingShaderProperty*>(a_property)) || !MaterialPort::NamesMaterial(*a_property))
				return;
			// Compared itself, after this run and each later one.
			if (effect && a_material && ::FrameAnchors::IsMainThread() && Repeated().running) {
				Repeated().followed.Follow(EffectProperty(const_cast<RE::BSShaderProperty*>(a_property)), Seen(*a_property));
				return;
			}
			const auto taken = MaterialPort::TakeMaterial(*a_property);
			if (!taken.referenced)
				return;
			referenced = taken.material;
		} else if (!(referenced = MaterialPort::TakeReference(a_material)))
			return;
		// SetFlags captures no material.
		const bool captured = !a_property || a_material;
		const std::uint64_t materialHash = captured ? MaterialHash(*referenced) : 0;
		const bool mainThread = ::FrameAnchors::IsMainThread();
		const std::uint64_t propertyHash = a_property ? PropertyHash(*a_property) : 0;
		auto& writes = Setters();
		std::unique_lock guard(writes.lock);
		const auto [it, inserted] = writes.entries.try_emplace(SetterKey{ referenced, a_property });
		auto& entry = it->second;
		if (inserted) {
			entry = { RE::NiPointer<RE::BSShaderProperty>(const_cast<RE::BSShaderProperty*>(a_property)), referenced, materialHash, propertyHash, mainThread };
			return;
		}
		if (captured)
			entry.materialHash = materialHash;
		entry.propertyHash = propertyHash;
		entry.mainThread = entry.mainThread && mainThread;
		guard.unlock();
		MaterialPort::ReleaseTaken(referenced);
	}

	namespace
	{
		/** @brief Main thread. a_joined: no frame job runs, so the writes that jobs noted are read too. */
		void ReadSetterWrites(bool a_joined)
		{
			auto& writes = Setters();
			std::vector<SetterWrite> ready;
			{
				std::lock_guard guard(writes.lock);
				if (writes.entries.empty())
					return;
				std::erase_if(writes.entries, [&](auto& a_pair) {
					auto& entry = a_pair.second;
					if (!entry.mainThread && !a_joined)
						return false;
					ready.push_back(std::move(entry));
					return true;
				});
			}
			if (ready.empty())
				return;
			// The writers that store beside a setter run on this thread or are joined, so these reads are a write point's.
			for (auto& entry : ready) {
				auto* property = entry.property.get();
				// A property that has another material since was named by its swap's hook.
				const bool current = !property || property->material == entry.material;
				if (current) {
					const bool material = !entry.materialHash || MaterialHash(*entry.material) != entry.materialHash;
					const bool values = property && PropertyHash(*property) != entry.propertyHash;
					if (material || values) {
						// Without a hash from the hook the capture is only a refresh.
						if ((values || entry.materialHash) && writes.taken.fetch_add(1, std::memory_order_relaxed) < 8)
							logger::info("[DCLF] material {:p} changed after a setter's hook, with no hook of its own: captured again", static_cast<const void*>(entry.material));
						NoteWritten(entry.material);
						if (property) {
							NoteShading(property);
							Scene::PushPropertyChange(property, (1u << SceneCapture::PropertyRecord::kFieldCount) - 1);
						}
					}
				}
				MaterialPort::ReleaseTaken(entry.material);
				if (entry.property)
					Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(entry.property)));
			}
		}
	}

	void ReadAfterSetters()
	{
		if (::FrameAnchors::IsMainThread())
			ReadSetterWrites(false);
	}

	void ReadAfterJobs() { ReadSetterWrites(true); }
}

namespace SceneRenderer::Api
{
	void NoteMaterialWritten(const RE::BSShaderMaterial* a_material)
	{
		MaterialWrites::NoteWritten(a_material);
	}

	void BeginRepeatedWriter()
	{
		if (::FrameAnchors::IsMainThread())
			MaterialWrites::Repeated().running = true;
	}

	void EndRepeatedWriter()
	{
		using namespace MaterialWrites;
		if (!::FrameAnchors::IsMainThread())
			return;
		auto& writer = Repeated();
		writer.running = false;
		if (!writer.followed.Size())
			return;
		// The writer returned on this thread, so these reads are its write point's.
		writer.followed.Compare(
			&OnlyFollowed,
			[](const EffectProperty& a_property) { return Seen(*a_property); },
			[](const EffectProperty& a_property, const ValuesSeen& a_before, const ValuesSeen& a_now) {
				if (a_now.material != a_before.material)
					if (const MaterialPort::ScopedMaterial material(*a_property); material.Get())
						NoteWritten(material.Get());
				NoteShading(a_property.get());
				if (a_now.property != a_before.property)
					Scene::PushPropertyChange(a_property.get(), (1u << SceneCapture::PropertyRecord::kFieldCount) - 1);
			},
			&ReleaseEffect);
	}

	void NotePropertyShading(const RE::BSShaderProperty* a_property)
	{
		MaterialWrites::QueueShading(a_property);
	}
}
