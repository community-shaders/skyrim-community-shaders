// Advanced Skin's material table: a frame row set whose row each actor-owned slot's shading row names. Captured in the game half.

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/AdvancedSkin.h"
#include "RenderGraph/ShaderBindings.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/NamedRows.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "Simulation/Publication.h"
#include "Snapshot/Holders.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <winrt/base.h>

#include "Features/Skin.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "Snapshot/Retire.h"

namespace DCLF::Integrations::AdvancedSkin
{
	namespace
	{
		static_assert(sizeof(MaterialRow::profile) == sizeof(Skin::SkinData));
		static_assert(sizeof(MaterialRow::materialFlags) == sizeof(float4));
		static_assert(SkinMaterials::TextureCount == kMaterialTextureRegisters.size());
		constexpr std::size_t kSkinDetailDescriptor = 2;       // t72's index in a row's descriptors
		constexpr std::size_t kSkinSamplerDescriptor = 3;      // s15's
		constexpr std::size_t kSkinDetailEnabled = 2 * 4 + 3;  // SkinData::skinDetailParams.w

		struct MaterialRowHash
		{
			std::size_t operator()(const MaterialRow& a_row) const
			{
				return std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char*>(&a_row), sizeof(a_row)));
			}
		};
		struct MaterialRowEqual
		{
			bool operator()(const MaterialRow& a_left, const MaterialRow& a_right) const { return std::memcmp(&a_left, &a_right, sizeof(a_left)) == 0; }
		};

		/** @brief A texture's descriptor. The view is held so its address, the cache's key, cannot be reused while cached. */
		struct MaterialViewBinding
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			GpuTextures::Binding binding;  // kInvalid until the first reply
			bool asked = false;
			bool failed = false;      // the import failed: the material draws without this texture and it is not asked again
			std::uint32_t users = 0;  // the slots whose material names it
		};

		struct MaterialTableEntry
		{
			MaterialRow row{};
			std::uint32_t users = 0;
			std::shared_ptr<const void> owners;  // the row's descriptors, handed out with every put of it
		};

		/** @brief A geometry's surface record, made with its actor's. */
		std::shared_ptr<const void> SampleSurface(RE::BSGeometry& a_geometry, const std::shared_ptr<const void>& a_previous)
		{
			return Skin::ReadSurface(a_geometry, a_geometry.GetGeometryRuntimeData().shaderProperty.get(), std::static_pointer_cast<const Skin::SurfaceInputs>(a_previous));
		}

		struct MaterialSlotState
		{
			bool member = false;
			bool force = false;     // put the row again even if its index did not change
			bool complete = false;  // every view the material names is bound, or failed for good
			bool waiting = false;   // a file the material needs is still being read
			std::uint32_t row = 0;
			std::uint32_t at = 0;  // position in MaterialState::members
			// Of the last resolve: the surface, null without one, Skin::MaterialRevision, and the textures it named, which stay loaded with it.
			Skin::Surface surface;
			std::uint64_t revision = 0;
			decltype(Skin::GeometryMaterial::textures) textures;
			std::array<ID3D11ShaderResourceView*, 3> views{};  // of those it draws, each counted in MaterialViewBinding::users
			// The slot's geometry, keyed under its actor so that the actor's records also hold what is no FrameValues mover, such as head parts.
			RE::NiPointer<RE::BSGeometry> keyed;  // holder: DCLF.AdvancedSkin.KeyedSlots
			const void* keyedActor = nullptr;
			std::uint64_t keyedGeneration = 0;  // WriterPublish::IndexGeneration at the key: a Clear since dropped it
		};

		// Game thread, in the game half, apart from the replies the import lane pushes.
		struct MaterialState
		{
			GpuTextures::Replies replies;
			std::uint64_t relocationCursor = 0;
			std::vector<ID3D11ShaderResourceView*> relocated;
			std::uint64_t rowZeroRevision = ~0ull;
			std::unordered_map<ID3D11ShaderResourceView*, MaterialViewBinding> views;
			org::OwnedDescriptorBinding sampler;
			// Row 0 is the disabled profile and is never freed.
			std::vector<MaterialTableEntry> table = std::vector<MaterialTableEntry>(1);
			Api::NamedRows named;
			std::unordered_map<MaterialRow, std::uint32_t, MaterialRowHash, MaterialRowEqual> rowIndex;
			std::vector<MaterialSlotState> slots;
			std::vector<std::uint32_t> members;
			std::vector<std::pair<std::uint32_t, MaterialRow>> unsent;  // rows no kick handed over yet
			// What makes the capture walk the slots again.
			std::uint64_t walkedStep = ~0ull;  // Simulation::Publication::Step::version, one more for every new record
			std::uint64_t walkedRevision = ~0ull;
			std::uint64_t walkedLoads = 0;  // Skin::FinishedLoads
			bool waiting = false;           // a slot waits for a file
			bool pending = true;            // a slot joined or waits for a view
			bool rebound = false;           // a view that was bound got another binding, so every slot resolves again
		};

		MaterialState& SkinMaterialState()
		{
			static MaterialState state;
			return state;
		}

		void AcquireRow(MaterialState& a_state, std::uint32_t a_row)
		{
			if (a_row)
				++a_state.table[a_row].users;
		}

		void ReleaseRow(MaterialState& a_state, std::uint32_t a_row)
		{
			if (!a_row)
				return;
			auto& entry = a_state.table[a_row];
			if (--entry.users)
				return;
			// The row keeps its bytes until no render can draw a slot that named it, and the puts made so far keep their owners.
			a_state.rowIndex.erase(entry.row);
			entry.owners.reset();
			a_state.named.Release(a_row);
		}

		/** @brief Drops a slot's uses. A view whose import was asked for stays until the reply. */
		void ReleaseViews(MaterialState& a_state, const std::array<ID3D11ShaderResourceView*, 3>& a_views)
		{
			for (auto* view : a_views)
				if (const auto it = view ? a_state.views.find(view) : a_state.views.end(); it != a_state.views.end() && !--it->second.users && !it->second.asked)
					a_state.views.erase(it);
		}

		void JoinSlot(MaterialState& a_state, std::uint32_t a_slot)
		{
			if (a_state.slots.size() <= a_slot)
				a_state.slots.resize(std::size_t(a_slot) + 1);
			auto& slot = a_state.slots[a_slot];
			slot.force = true;
			a_state.pending = true;
			if (slot.member)
				return;
			slot = { .member = true, .force = true, .at = static_cast<std::uint32_t>(a_state.members.size()) };
			a_state.members.push_back(a_slot);
		}

		/** @brief Keys a_geometry under its actor in the actor family's index, in place of the slot's last geometry. */
		void KeySlot(MaterialSlotState& a_slot, RE::BSGeometry* a_geometry)
		{
			const auto generation = WriterPublish::IndexGeneration();
			if (a_slot.keyed.get() == a_geometry && a_slot.keyedGeneration == generation)
				return;
			if (a_slot.keyedActor && a_slot.keyedGeneration == generation)
				WriterPublish::Unindex({ &a_slot.keyedActor, 1 }, a_slot.keyed.get(), false);
			a_slot.keyedGeneration = 0;
			Snapshot::Retire::Release(std::move(a_slot.keyed));
			a_slot.keyedActor = nullptr;
			if (!a_geometry)
				return;
			a_slot.keyed = RE::NiPointer(a_geometry);
			RE::FormID actorID = 0;
			// The owner is the nearest reference above. A detached node can outlive its reference, so ReferenceOf asks attached ones only.
			for (const RE::NiAVObject* at = a_geometry; at; at = at->parent)
				if (const auto* owner = SceneRenderer::Engine::Lifetime::ReferenceOf(*at)) {
					if (owner->GetFormType() == RE::FormType::ActorCharacter)
						a_slot.keyedActor = owner, actorID = owner->GetFormID();
					break;
				}
			if (a_slot.keyedActor)
				a_slot.keyedGeneration = WriterPublish::Index({ &a_slot.keyedActor, 1 }, { a_geometry, false, actorID });
		}

		// Core zeroes the field of a slot that leaves the class.
		void LeaveSlot(MaterialState& a_state, std::uint32_t a_slot)
		{
			if (a_slot >= a_state.slots.size() || !a_state.slots[a_slot].member)
				return;
			auto& slot = a_state.slots[a_slot];
			KeySlot(slot, nullptr);
			ReleaseRow(a_state, slot.row);
			ReleaseViews(a_state, slot.views);
			const std::uint32_t moved = a_state.members.back();
			a_state.members[slot.at] = moved;
			a_state.slots[moved].at = slot.at;
			a_state.members.pop_back();
			slot = {};
		}

		void MaterialMembership(const Api::ShadingFieldMembership& a_membership)
		{
			auto& state = SkinMaterialState();
			for (const auto& change : a_membership.changes) {
				if (change.clear) {
					while (!state.members.empty())
						LeaveSlot(state, state.members.back());
				} else if (change.owner) {
					JoinSlot(state, change.slot);
				} else {
					LeaveSlot(state, change.slot);
				}
			}
		}

		void DrainMaterialReplies(MaterialState& a_state)
		{
			a_state.replies.Drain([&](GpuTextures::Reply&& a_reply) {
				const auto it = a_state.views.find(a_reply.view);
				if (it == a_state.views.end())
					return;
				it->second.asked = false;
				if (!it->second.users) {
					a_state.views.erase(it);
					return;
				}
				// Skin validated the DDS when it loaded it, so a failed import is a bug. The skin still draws, without this texture.
				if (a_reply.answer == Util::Answer::Never) {
					it->second.failed = true;
					logger::error("[DCLF] Advanced Skin's texture {} could not be imported for DCLF's draws; its skin draws without it",
						static_cast<const void*>(a_reply.view));
					return;
				}
				// A slot that has the old binding counts as complete, so it resolves again only when told.
				a_state.rebound |= it->second.binding.index != GpuTextures::kInvalid;
				// Moved meanwhile: the resolve asks again, and the old binding stays in use until then.
				if (GpuTextures::Superseded(a_reply.binding.owner.get()))
					return;
				it->second.binding = std::move(a_reply.binding);
			});
		}

		/** @brief Counts a user. Returns the view's binding, or null while it is still being imported. */
		const GpuTextures::Binding* BindView(MaterialState& a_state, const winrt::com_ptr<ID3D11ShaderResourceView>& a_view)
		{
			auto [it, inserted] = a_state.views.try_emplace(a_view.get());
			auto& entry = it->second;
			if (inserted)
				entry.view = a_view;
			++entry.users;
			const bool bound = entry.binding.index != GpuTextures::kInvalid;
			if (!entry.asked && !entry.failed && (!bound || GpuTextures::Superseded(entry.binding.owner.get()))) {
				GpuTextures::Get().Request(a_view.get(), GpuTextures::Tag(GpuTextures::Source::Feature), a_state.replies, 0);
				entry.asked = true;
			}
			return bound ? &entry.binding : nullptr;
		}

		const org::OwnedDescriptorBinding& DetailSamplerBinding(MaterialState& a_state)
		{
			if (!a_state.sampler) {
				a_state.sampler = ShaderBindings::CreateSamplerFromD3D11(Skin::DetailSamplerDesc());
				if (!a_state.sampler)
					::RenderGraph::Fatal("Drawcall Limit Fix", "Advanced Skin's detail sampler could not be created for DCLF's draws");
			}
			return a_state.sampler;
		}

		MaterialRow RowOfMaterial(const Skin::GeometryMaterial& a_material)
		{
			MaterialRow row{};
			std::memcpy(row.materialFlags, &a_material.materialFlags, sizeof(row.materialFlags));
			std::memcpy(row.profile, &a_material.profile, sizeof(row.profile));
			if (a_material.previewWetness) {
				row.wetnessOverride[0] = *a_material.previewWetness;
				row.wetnessOverride[3] = 1.0f;
			}
			return row;
		}

		// The table index of a_row, added if new. a_owners only counts for a new row. Nullopt when a new row has to wait.
		std::optional<std::uint32_t> InternRow(MaterialState& a_state, const MaterialRow& a_row, std::vector<std::shared_ptr<const void>>&& a_owners)
		{
			if (MaterialRowEqual{}(a_row, a_state.table[0].row))
				return 0;
			if (const auto it = a_state.rowIndex.find(a_row); it != a_state.rowIndex.end())
				return it->second;
			const auto index = a_state.named.Take(MaterialRowHash{}(a_row));
			if (!index)
				return std::nullopt;
			if (*index >= a_state.table.size())
				a_state.table.resize(std::size_t(*index) + 1);
			auto& entry = a_state.table[*index];
			entry.row = a_row;
			entry.users = 0;
			entry.owners = GpuTextures::Get().Seal(std::move(a_owners));
			a_state.rowIndex.emplace(a_row, *index);
			a_state.unsent.emplace_back(*index, a_row);
			return index;
		}

		// The row of a_slot's surface now. Views still being imported are left out, so their flags and the detail switch are off until they
		// arrive. Nullopt when the row has to wait.
		std::optional<std::uint32_t> ResolveMaterialSlot(MaterialState& a_state, Skin& a_skin, MaterialSlotState& a_slot)
		{
			// Most actor-owned slots are armour, which Skin leaves at the disabled profile.
			if (!a_slot.surface || !a_slot.surface->compatible)
				return 0;
			auto material = a_skin.ResolveMaterial(*a_slot.surface);
			a_slot.waiting = material.waiting;
			MaterialRow row = RowOfMaterial(material);
			std::vector<std::shared_ptr<const void>> owners;
			for (std::size_t i = 0; i < material.textures.size(); ++i) {
				auto* view = a_slot.views[i] = material.View(i);
				if (!view)
					continue;
				if (const auto* binding = BindView(a_state, material.textures[i]->view)) {
					row.descriptors[i] = binding->index + 1;
					owners.push_back(binding->owner);
				} else {
					a_slot.complete &= a_state.views.at(view).failed;
					if (i < 2)
						row.materialFlags[i] = 0.0f;
				}
			}
			if (row.descriptors[kSkinDetailDescriptor]) {
				const auto& sampler = DetailSamplerBinding(a_state);
				row.descriptors[kSkinSamplerDescriptor] = sampler.Index() + 1;
				owners.push_back(sampler.Owner());
			} else {
				row.profile[kSkinDetailEnabled] = 0.0f;
			}
			a_slot.textures = std::move(material.textures);
			return InternRow(a_state, row, std::move(owners));
		}

		void CaptureMaterials(Api::ShadingFieldCapture& a_capture)
		{
			DCLF_ZONE("CS.DCLF.Capture.SkinMaterials");
			auto& state = SkinMaterialState();
			auto& skin = globals::features::skin;
			state.named.Begin(a_capture.sample, a_capture.settledSample, a_capture.rowRoom);
			DrainMaterialReplies(state);
			const bool active = skin.loaded;
			const std::uint64_t revision = skin.MaterialRevision();
			// Row 0 follows the common settings.
			if (std::exchange(state.rowZeroRevision, revision) != revision) {
				if (const auto disabled = RowOfMaterial(skin.ResolveMaterial({})); !MaterialRowEqual{}(disabled, state.table[0].row)) {
					state.table[0].row = disabled;
					state.unsent.emplace_back(0, disabled);
				}
			}
			// A moved texture's binding is superseded, so every slot resolves again and asks for the new one.
			state.relocated.clear();
			bool resolveAll = !GpuTextures::Get().RelocatedViews(state.relocationCursor, state.relocated);
			resolveAll |= std::exchange(state.rebound, false);
			for (auto* view : state.relocated)
				resolveAll |= state.views.contains(view);
			// An actor's slot is keyed and resolved from its surface record. A slot keyed now has none until its actor's next publish.
			const auto step = Simulation::Publication::Newest();
			const std::uint64_t version = step ? step->version : 0;
			const std::uint64_t loads = skin.FinishedLoads();
			const bool loaded = state.waiting && state.walkedLoads != loads;
			if (state.walkedStep == version && !state.pending && !resolveAll && !loaded && state.walkedRevision == revision)
				return;
			state.walkedStep = version;
			state.walkedRevision = revision;
			state.walkedLoads = loads;
			state.waiting = false;
			state.pending = false;
			const auto geometry = a_capture.objectGeometry;
			const auto* records = WriterPublish::ReadActors(step.get());
			for (const auto o : state.members) {
				auto& slot = state.slots[o];
				auto* mesh = o < geometry.size() ? geometry[o] : nullptr;
				const bool sameMesh = slot.keyed.get() == mesh;
				KeySlot(slot, mesh);
				Skin::Surface surface;
				if (mesh && active) {
					const auto* published = records ? records->Find(mesh) : nullptr;
					surface = published && published->surface ? std::static_pointer_cast<const Skin::SurfaceInputs>(published->surface) :
					                                            Skin::ReadSurface(*mesh, mesh->GetGeometryRuntimeData().shaderProperty.get(), slot.surface);
				}
				if (slot.complete && !slot.force && !resolveAll && !(slot.waiting && loaded) && slot.revision == revision && slot.surface == surface) {
					state.waiting |= slot.waiting;
					continue;
				}
				slot.surface = std::move(surface);
				slot.revision = revision;
				slot.complete = true;
				slot.waiting = false;
				// Released after the new ones are counted, so a view both use stays bound.
				const auto views = std::exchange(slot.views, {});
				slot.textures = {};
				const auto resolved = ResolveMaterialSlot(state, skin, slot);
				ReleaseViews(state, views);
				state.waiting |= slot.waiting;
				state.pending |= !slot.complete || !resolved;
				// A slot that waits for a row draws the one it has, unless that is another object's.
				const std::uint32_t row = resolved ? *resolved : sameMesh ? slot.row :
				                                                            0u;
				if (!resolved)
					slot.complete = false;
				if (row == slot.row && !slot.force)
					continue;
				AcquireRow(state, row);
				ReleaseRow(state, slot.row);
				slot.row = row;
				slot.force = false;
				float value[1];
				std::memcpy(value, &row, sizeof(row));
				a_capture.Put(o, value, row ? state.table[row].owners : nullptr);
			}
		}

		Api::FrameRowSetId materialPool;  // install

		struct MaterialTableInput
		{
			std::vector<std::pair<std::uint32_t, MaterialRow>> rows;
			std::uint32_t count = 0;
		};
		std::shared_ptr<const MaterialTableInput> idleTable;

		// The producers run one at a time in frame order.
		KeptWholeArray<MaterialRow> producedRows;

		// The rows wanted, from the game half to postRows on the render thread.
		std::atomic<std::uint32_t> rowDemand{ Api::NamedRows::kFirstDemand };

		// After this frame's capture: every row made since the last kick.
		Api::FrameValueInput KickMaterials(const Api::FrameRowSetKick&)
		{
			DCLF_ZONE("CS.DCLF.FV.Kick.SkinMaterials");
			auto& state = SkinMaterialState();
			const auto count = static_cast<std::uint32_t>(state.table.size());
			rowDemand.store(state.named.Demand(), std::memory_order_release);
			if (!state.unsent.empty())
				return { std::make_shared<const MaterialTableInput>(MaterialTableInput{ std::exchange(state.unsent, {}), count }) };
			if (!idleTable || idleTable->count != count)
				idleTable = std::make_shared<const MaterialTableInput>(MaterialTableInput{ {}, count });
			return { idleTable };
		}

		void SampleMaterials(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.BeginBuild(producedRows);
			auto& rows = producedRows.Mutable();
			const auto* input = a_producer.Input<MaterialTableInput>();
			if (!input)
				return;
			if (const std::size_t first = rows.size(); first < input->count) {
				rows.resize(input->count, MaterialRow{});
				producedRows.MarkRange(first, input->count - first);
			}
			for (const auto& [at, row] : input->rows) {
				rows[at] = row;
				producedRows.Mark(at);
			}
		}

		void SendMaterials(Api::FrameRowSetProducer& a_producer) { a_producer.Send(producedRows); }
	}

	std::uint32_t DetailSamplerIndex(std::shared_ptr<const void>& a_owner)
	{
		const auto& sampler = DetailSamplerBinding(SkinMaterialState());
		a_owner = sampler.Owner();
		return sampler.Index();
	}

	void InstallMaterials(Api::InstallContext& a_context)
	{
		materialPool = a_context.RegisterFrameRowSet(
			{ .name = "skin-materials", .stride = sizeof(MaterialRow), .kick = &KickMaterials, .sample = &SampleMaterials, .send = &SendMaterials, .require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.posted; }, .postRows = [] { return rowDemand.load(std::memory_order_acquire); }, .textureRegister = 38 });
		// Actor-owned surfaces only. A skin surface no actor owns keeps row 0 (skin off).
		a_context.RegisterShadingField({ .name = "skin material", .field = Api::ShadingRowField::SkinMaterial, .members = Api::EntryClass::ActorOwned, .membership = &MaterialMembership, .capture = &CaptureMaterials, .rowsOf = materialPool });
		// DCLF's draws take SkinPerGeometry from the shading row and the material table instead.
		a_context.DeclarePerDrawBuffer({ .name = "SkinPerGeometry", .stage = Api::ShaderStage::Pixel, .constantRegister = kSkinPerGeometryRegister });
		WriterPublish::SetSurfaceSampler(&SampleSurface);
	}

	namespace
	{
		[[maybe_unused]] const bool g_skinMaterialHolders = Snapshot::Holders::Register({ .name = "DCLF.AdvancedSkin.KeyedSlots",
			.bound = Snapshot::Holders::Bound::Record,
			.side = Snapshot::Holders::Side::Game,
			.count = [] {
				const auto keyed = std::ranges::count_if(SkinMaterialState().slots, [](const MaterialSlotState& a_slot) { return a_slot.keyed != nullptr; });
				return Snapshot::Holders::Count{ .items = static_cast<std::size_t>(keyed) };
			},
			.holds = "an actor-owned surface's material slot keyed under its actor: it holds the slot's geometry" });
	}
}
