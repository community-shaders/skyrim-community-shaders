// MaterialWrites: hooks on controller and material writes, which run on the engine's update thread, and their lock-free queues.
// Also defines the material-write sink in Api/MaterialWrites.h.

#include "Features/DrawcallLimitFix/Core/Shading/MaterialWrites.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedCheck.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneEvents.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"
#include "Features/DrawcallLimitFix/Core/Extensions/MaterialWrites.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "RenderGraph/Async/EventQueue.h"
#include "Features/DrawcallLimitFix/Core/Shading/MaterialPort.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "Simulation/Lane/Lane.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FaceTint.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace DCLF::MaterialWrites
{
	namespace
	{
		RenderGraph::Frame::EventQueue<const void*, 8192>& ShadingQueue()
		{
			// The scene pass drains this for the next frame's shading sample. It is per frame, so it wakes no pass.
			static RenderGraph::Frame::EventQueue<const void*, 8192> queue;
			return queue;
		}
		/**
		 * @brief In a write hook: a_property's shading inputs changed. Its scene record takes them before the sample is queued, and the
		 * material's alpha, which is among them, for the forward sort.
		 */
		void QueueShading(const RE::BSShaderProperty* a_property)
		{
			ScenePublish::PublishShading(a_property);
			ScenePublish::NoteMaterialAlpha(*a_property);
			ShadingQueue().Push(a_property);
		}
		// The transform moves, for the kept shadow build.
		RenderGraph::Frame::EventQueue<const RE::BSShaderMaterial*, 8192>& TransformMoves()
		{
			static RenderGraph::Frame::EventQueue<const RE::BSShaderMaterial*, 8192> queue;
			return queue;
		}
		// The kept shadow build only runs while DCLF draws shadows. Without a drain a full queue allocates on every push,
		// so pushes stop after kTransformConsumerIdle and the next drain is told moves were lost.
		constexpr auto kTransformConsumerIdle = std::chrono::seconds(2);
		std::atomic<std::int64_t> transformConsumerSeen{ 0 };  // steady_clock ticks of the last drain, 0 before the first
		std::atomic<bool> transformMovesLost{ false };
		std::atomic<std::uint64_t> transformMovesDropped{ 0 };
		void PushTransformMove(const RE::BSShaderMaterial* a_material)
		{
			const auto seen = transformConsumerSeen.load(std::memory_order_relaxed);
			const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
			if (seen && now - seen < std::chrono::duration_cast<std::chrono::steady_clock::duration>(kTransformConsumerIdle).count())
				TransformMoves().Push(a_material);
			else {
				transformMovesDropped.fetch_add(1, std::memory_order_relaxed);
				if (!transformMovesLost.load(std::memory_order_relaxed))
					transformMovesLost.store(true, std::memory_order_relaxed);
			}
		}

		// ---- Hooks.
		// A controller's type field at +0x50: which member of the property or material it writes.
		std::uint32_t ControllerType(const RE::NiTimeController* a_controller)
		{
			return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::byte*>(a_controller) + 0x50);
		}

		void NoteTarget(const RE::NiTimeController* a_controller)
		{
			// NiTimeController::target. These controllers only attach to a BSLightingShaderProperty and write through its material at +0x78.
			auto* property = static_cast<const RE::BSShaderProperty*>(a_controller->target);
			if (property && property->material)
				NoteWritten(property->material);
		}

		// Controller destination tables for AE 1.6.1170 and SE 1.5.97: float Update 0x14150DDE0 and colour Update 0x14150EA50,
		// SE 0x141321310 and 0x141321d90. Float tables hold indices, colour tables byte offsets. Other runtimes keep the conservative notification.
		const std::uint32_t* FloatDestinations()
		{
			return reinterpret_cast<const std::uint32_t*>(REL::Offset(Engine::Address::kFloatControllerTargets).address());
		}
		bool ControllerDestinationTablesKnown()
		{
			const auto version = REL::Module::get().version();
			static const bool known = (version == REL::Version{ 1, 6, 1170, 0 } || version == REL::Version{ 1, 5, 97, 0 }) &&
			                          Engine::Address::kFloatControllerTargets.Known() && Engine::Address::kColorControllerTargets.Known();
			return known;
		}
		const std::uint32_t* ColourDestinations()
		{
			return reinterpret_cast<const std::uint32_t*>(REL::Offset(Engine::Address::kColorControllerTargets).address());
		}

		// The writes are SceneWriterFramework call hooks. Each controller handler records its case on PRE, with scratch[0] the case,
		// [6] the type and [7] the property, and finishes that case on POST.
		enum ControllerCase : std::uintptr_t
		{
			kEmissive = 1,  // the property's emissive multiplier or colour (per-object shading)
			kTransforms,    // the texture transforms (float controller types above 0x13)
			kDestination,   // a material member the AE destination tables name
			kOther,         // anything else: the conservative notification
		};

		// BSLightingShaderPropertyFloatController::Update (AE 14150dde0, vtable slot 0x27). Type 0xb writes the emissive multiplier,
		// types above 0x13 the texture-transform buffers, every other type a material field.
		// While a feature patches the frame VS variable, a write that moved only the transforms captures nothing.
		// The kept shadow build still hears of it, because its rows read the transform themselves.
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
					auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(property->material);
					a_scratch[0] = kTransforms;
					a_scratch[1] = reinterpret_cast<std::uintptr_t>(material);
					static_assert(sizeof(material->texCoordOffset) + sizeof(material->texCoordScale) <= 4 * sizeof(std::uintptr_t));
					std::memcpy(&a_scratch[2], material->texCoordOffset, sizeof(material->texCoordOffset));
					std::memcpy(&a_scratch[4], material->texCoordScale, sizeof(material->texCoordScale));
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
				{
					auto* material = reinterpret_cast<RE::BSLightingShaderMaterialBase*>(a_scratch[1]);
					// A swap during the update belongs to the property, so capture its current material, which the property keeps alive.
					if (property->material != material && property->material)
						MaterialPort::PushCaptureOf(*property);
					const bool moved = property->material != material ||
					                   std::memcmp(&a_scratch[2], material->texCoordOffset, sizeof(material->texCoordOffset)) != 0 ||
					                   std::memcmp(&a_scratch[4], material->texCoordScale, sizeof(material->texCoordScale)) != 0;
					// Unless a feature patches the frame's variable, the transforms belong to the records, so capture.
					if (moved && property->material == material && !Extensions::FrameVSVariablePatched())
						NoteWritten(material);
					if (moved)
						PushTransformMove(material);
					break;
				}
			case kDestination:
				{
					auto* material = reinterpret_cast<RE::BSShaderMaterial*>(a_scratch[1]);
					const auto offset = std::size_t(FloatDestinations()[type]) * sizeof(float);
					// A swap during the update may have released the old material, so it is not read: the property's current one,
					// which the property keeps alive, is captured instead. A member's shading takes the material's alpha, so resample its
					// dependents too.
					if (property->material != material) {
						NoteWritten(property->material);
						QueueShading(property);
					} else if (std::memcmp(&a_scratch[2], reinterpret_cast<const std::byte*>(material) + offset, sizeof(std::uint32_t)) != 0) {
						NoteWritten(material);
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

		// BSLightingShaderPropertyColorController::Update (AE 14150ea50, slot 0x27). Type 1 writes the emissive colour, every other type a material colour.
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
					// As the float controller's: after a swap the current material is captured, never the old one.
					if (property->material != material)
						NoteWritten(property->material);
					else if (std::memcmp(&a_scratch[2], reinterpret_cast<const std::byte*>(material) + ColourDestinations()[type], kColour) != 0)
						NoteWritten(material);
					break;
				}
			default:
				if (type != 1)
					NoteTarget(controller);
				break;
			}
		}

		// The material's in-place rewrites on the 14 Lighting material classes: BSShaderMaterial 02 and BSLightingShaderMaterialBase 08-0A.
		void OnMaterialRewrite(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* material = SceneWriter::Arg<RE::BSShaderMaterial*>(a_event, 0);
			NoteWritten(material);
			NoteSetterWrite(nullptr, material);
		}

		/**
		 * @brief Captures again every material under a_root that names one of a_textures, whose renderer texture the engine replaced.
		 * The material's bytes did not change, but the view its texture field resolves to did. A null in a_textures stands for any
		 * texture named FaceTint::kPlayerFaceTint. Returns how many it found.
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

		bool installed = false;  // set by Install; NoteFaceTintsReplaced does nothing before it

		/** @brief Texture objects captured with no renderer view, by identity. Each is let go when its load hook runs. */
		struct LoadWatch
		{
			std::mutex lock;
			ankerl::unordered_dense::map<const void*, std::vector<TextureLoads*>> textures;  // with the queues their watchers drain
			std::atomic<std::uint32_t> count{ 0 };  // textures.size(), read without the lock
		};
		LoadWatch& Watched()
		{
			static LoadWatch watch;
			return watch;
		}

		/**
		 * @brief BSShaderResourceManager vfunc 0xd0 (SE 101532, AE 108531), LoadTexture(NiSourceTexture*): makes the renderer texture
		 * and stores it at the texture's +0x48, so it is the writer of the view a texture field resolves to. Engine Fixes replaces
		 * the slot with its own loader at plugin load; this wraps whichever is there. Extra register arguments pass through.
		 */
		struct LoadTexture
		{
			static std::uintptr_t thunk(void* a_manager, void* a_texture, std::uintptr_t a_r8, std::uintptr_t a_r9)
			{
				const auto result = func(a_manager, a_texture, a_r8, a_r9);
				if (LoadedCheck::On())
					LoadedCheck::NoteTexture(a_texture);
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
					// The writer's thread, right after the store: the texture is alive and its view is the one the engine binds from now on.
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

		/**
		 * @brief FaceGen::UpdatePending (SE 26455, AE 27041), guest only. It draws each queued face tint and gives the job's head a new
		 * renderer texture with it, releasing the empty one the head was made with. The face material keeps its NiSourceTexture, so
		 * no write hook sees the swap, and its captured view stays the empty texture. The heads are read before the call and handed
		 * to NoteFaceTintsReplaced. Native removes both calls and fills the head's own texture (Snapshot::FaceTint).
		 */
		struct FaceTintUpdate
		{
			static void thunk()
			{
				auto heads = Snapshot::FaceTint::QueuedHeads();
				func();
				NoteFaceTintsReplaced(std::move(heads));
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
		if (!RenderGraph::Engine::Native::Requested()) {
			stl::detour_thunk<FaceTintUpdate>(REL::RelocationID(26455, 27041));
			if (!FaceTintUpdate::func.address())
				::RenderGraph::Fatal("Drawcall Limit Fix", "FaceGen::UpdatePending could not be hooked, so face materials would keep their empty tint textures");
		}
		// After every plugin's load, so Engine Fixes' loader, if present, is the slot this wraps.
		stl::write_vfunc<0x1A, LoadTexture>(RE::VTABLE_BSShaderResourceManager[0]);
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
		// A task on the main thread walks the player's 3D: the callers may run on the loading loop's thread or under the tint queue's lock.
		tasks->AddTask([heads = std::move(a_heads)] {
			auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
			const std::uint32_t found = player ? NoteTexturesReplaced(player->Get3D1(false), heads) + NoteTexturesReplaced(player->Get3D1(true), heads) : 0;
			logger::info("[DCLF] face tint: {} heads got new textures; {} of the player's materials captured again", heads.size(), found);
		});
	}

	void NoteWritten(const RE::BSShaderMaterial* a_material)
	{
		if (!a_material)
			return;
		MaterialPort::PushCapture(a_material);
	}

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
		/** @brief A material or property a setter's hook named, held until ReadAfterSetters reads it again. */
		struct SetterWrite
		{
			RE::NiPointer<RE::BSShaderProperty> property;  // null for a material rewrite
			RE::BSShaderMaterial* material = nullptr;       // one count, from MaterialPort::TakeMaterial or TakeReference
			std::uint64_t materialHash = 0;                 // the material as the last hook that captured it saw it; 0 when none did
			std::uint64_t propertyHash = 0;                 // the property's per-object values as the last hook saw them
			std::uint64_t update = 0;                       // the read points passed before the newest note
			bool mainThread = true;                         // every note came from the main thread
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
			std::atomic<std::uint64_t> readPoints{ 0 };
			std::atomic<std::uint64_t> taken{ 0 }, unchanged{ 0 };
		};
		SetterWrites& Setters()
		{
			static SetterWrites writes;
			return writes;
		}

		std::uint64_t Mix(std::uint64_t a_hash, const void* a_data, std::size_t a_size)
		{
			// FNV-1a, 64-bit.
			const auto* bytes = static_cast<const std::uint8_t*>(a_data);
			for (std::size_t i = 0; i < a_size; ++i)
				a_hash = (a_hash ^ bytes[i]) * 0x100000001b3ull;
			return a_hash;
		}

		/** @brief The material's fields as a capture takes them, without its count and, for Lighting, the texture transforms a frame owns. */
		std::uint64_t MaterialHash(const RE::BSShaderMaterial& a_material)
		{
			thread_local auto snapshot = std::make_unique<MaterialPort::MaterialSnapshot>();
			if (!MaterialPort::Capture(a_material, *snapshot))
				return 1;
			const std::size_t from = snapshot->port == 0 ? 0x2c : 0xc;
			const std::size_t size = std::min<std::size_t>(snapshot->size, snapshot->bytes.size());
			std::uint64_t hash = Mix(0xcbf29ce484222325ull, &snapshot->vtable, sizeof(snapshot->vtable));
			return size > from ? Mix(hash, snapshot->bytes.data() + from, size - from) : hash;
		}

		/** @brief The property values a writer stores beside a setter: its flags, material and emissive colour and multiple. */
		std::uint64_t PropertyHash(const RE::BSShaderProperty& a_property)
		{
			const auto flags = a_property.flags.underlying();
			const void* material = a_property.material;
			std::uint64_t hash = Mix(0xcbf29ce484222325ull, &flags, sizeof(flags));
			hash = Mix(hash, &material, sizeof(material));
			if (const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property)) {
				hash = Mix(hash, &lighting->emissiveMult, sizeof(lighting->emissiveMult));
				if (const auto* emissive = lighting->emissiveColor)
					hash = Mix(hash, emissive, sizeof(*emissive));
			}
			return hash;
		}
	}

	void NoteSetterWrite(const RE::BSShaderProperty* a_property, const RE::BSShaderMaterial* a_material)
	{
		RE::BSShaderMaterial* referenced = nullptr;
		if (a_property) {
			// A property nothing holds yet is still being made (its constructor calls SetMaterial before it sets the emissive colour) and is
			// captured whole when its geometry is attached.
			if (a_property->GetRefCount() == 0)
				return;
			// Lighting's own materials, which the vanilla port reads field by field.
			if (!netimmerse_cast<const RE::BSLightingShaderProperty*>(a_property) || !MaterialPort::NamesMaterial(*a_property))
				return;
			const auto taken = MaterialPort::TakeMaterial(*a_property);
			if (!taken.referenced)
				return;
			referenced = taken.material;
		} else if (!(referenced = MaterialPort::TakeReference(a_material)))
			return;
		// SetFlags captures no material, so only SetMaterial and the rewrites say what the scene work holds.
		const bool captured = !a_property || a_material;
		const std::uint64_t materialHash = captured ? MaterialHash(*referenced) : 0;
		const bool mainThread = ::FrameAnchors::IsMainThread();
		const std::uint64_t propertyHash = a_property ? PropertyHash(*a_property) : 0;
		auto& writes = Setters();
		const auto update = writes.readPoints.load(std::memory_order_acquire);
		std::unique_lock guard(writes.lock);
		const auto [it, inserted] = writes.entries.try_emplace(SetterKey{ referenced, a_property });
		auto& entry = it->second;
		if (inserted) {
			entry = { RE::NiPointer<RE::BSShaderProperty>(const_cast<RE::BSShaderProperty*>(a_property)), referenced, materialHash, propertyHash, update, mainThread };
			return;
		}
		if (captured)
			entry.materialHash = materialHash;
		entry.propertyHash = propertyHash;
		entry.update = update;
		entry.mainThread = entry.mainThread && mainThread;
		guard.unlock();
		MaterialPort::ReleaseTaken(referenced);
	}

	void ReadAfterSetters()
	{
		if (!::FrameAnchors::IsMainThread())
			return;
		auto& writes = Setters();
		const auto now = writes.readPoints.fetch_add(1, std::memory_order_acq_rel) + 1;
		const bool tail = Simulation::Lane::TailOutstanding();
		std::vector<SetterWrite> ready;
		{
			std::lock_guard guard(writes.lock);
			if (writes.entries.empty())
				return;
			// A job thread's note waits for the update it ran in to end: the engine joins that update's frame jobs before the next one,
			// and a lane tail joins at a later lane pass.
			std::erase_if(writes.entries, [&](auto& a_pair) {
				auto& entry = a_pair.second;
				if (!entry.mainThread && (entry.update + 1 >= now || tail))
					return false;
				ready.push_back(std::move(entry));
				return true;
			});
		}
		if (ready.empty())
			return;
		// The writers that store beside a setter run on this thread or have finished, so these reads are a write point's.
		const Engine::LiveReads::HookScope hook;
		for (auto& entry : ready) {
			auto* property = entry.property.get();
			// A property that has another material since was named by its swap's hook.
			const bool current = !property || property->material == entry.material;
			if (current) {
				const bool material = !entry.materialHash || MaterialHash(*entry.material) != entry.materialHash;
				const bool values = property && PropertyHash(*property) != entry.propertyHash;
				if (material || values) {
					if (writes.taken.fetch_add(1, std::memory_order_relaxed) < 8)
						logger::info("[DCLF] material {:p} changed after a setter's hook, with no hook of its own: captured again", static_cast<const void*>(entry.material));
					NoteWritten(entry.material);
					if (property) {
						NoteShading(property);
						ScenePublish::PublishShading(property);
						Scene::PushPropertyChange(property, (1u << SceneCapture::PropertyRecord::kFieldCount) - 1);
					}
				} else
					writes.unchanged.fetch_add(1, std::memory_order_relaxed);
			}
			MaterialPort::ReleaseTaken(entry.material);
			if (entry.property)
				EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(entry.property)));
		}
	}
}

namespace DCLF::MaterialWrites
{
	namespace
	{
		// The face tint bakes (Snapshot/FaceTint.h) report what they replaced here.
		[[maybe_unused]] const bool faceTintHookSet = (Snapshot::FaceTint::tintsReplaced = &NoteFaceTintsReplaced, true);
	}
}

namespace DCLF::Extensions
{
	// The transform moves' consumer side.
	bool DrainTransformMoves(std::vector<const RE::BSShaderMaterial*>& a_out)
	{
		using namespace MaterialWrites;
		// Store seen first, then read the flag. A push that found the consumer idle has set the flag before this read, or pushes after it.
		transformConsumerSeen.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
		const bool lost = transformMovesLost.exchange(false, std::memory_order_acq_rel);
		TransformMoves().Drain([&](const RE::BSShaderMaterial* a_material) { a_out.push_back(a_material); });
		return lost;
	}

	TransformMoveCounts TransformMoveStats()
	{
		using namespace MaterialWrites;
		return { TransformMoves().Spilled(), transformMovesDropped.load(std::memory_order_relaxed) };
	}
}

namespace DCLF::Api
{
	// The material-write sink a feature's hooks reach the write queues through.
	void NoteMaterialWritten(const RE::BSShaderMaterial* a_material)
	{
		MaterialWrites::NoteWritten(a_material);
	}

	void NotePropertyShading(const RE::BSShaderProperty* a_property)
	{
		MaterialWrites::QueueShading(a_property);
	}
}
