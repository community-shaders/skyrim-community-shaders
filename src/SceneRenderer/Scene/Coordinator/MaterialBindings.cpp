#include "HeldBindingRules.h"
#include "Internal.h"
#include "Utils/Zones.h"

namespace SceneRenderer::Scene
{
	namespace
	{
		// A character-light pass's t11 comes from the frame, so its record holds the modes but no view.
		constexpr std::uint32_t kCharacterLightTexture = 11;
		constexpr std::uint32_t kFeatureSourceTag = DCLF::GpuTextures::Tag(DCLF::GpuTextures::Source::Feature);
		constexpr std::size_t kMaterialLogEntries = std::size_t(1) << 15;
	}

	void Coordinator::UpdateMaterialBindings()
	{
		DCLF_ZONE("CS.DCLF.Scene.MaterialBindings");
		auto& mb = materialBindings;
		if (lookups.materials.size() < tables.materials.size())
			lookups.materials.resize(tables.materials.size());
		if (mb.held.size() < tables.materials.size())
			mb.held.resize(tables.materials.size(), 0);
		const auto relocated = TakeRelocated(mb.relocationCursor);
		// A texture that is given up is written too: its binding is the empty texture. An owner's last release runs on the cleanup queue, never on
		// this thread.
		std::vector<std::uint32_t> waiting;
		mb.replies.Drain([&](DCLF::GpuTextures::Reply&& a_reply) {
			if (a_reply.cookie != mb.cookie)
				return;
			if (const auto it = mb.inFlight.find(a_reply.view); it != mb.inFlight.end()) {
				for (const std::uint32_t slot : it->second)
					mb.waiting.erase(std::pair{ a_reply.view, slot });
				waiting.insert(waiting.end(), it->second.begin(), it->second.end());
				mb.inFlight.erase(it);
			}
			// A move superseded the import meanwhile, so the waiting slots ask again.
			if (a_reply.view && DCLF::GpuTextures::Superseded(a_reply.binding.owner.get()))
				return;
			if (a_reply.binding.owner) {
				auto& cached = mb.cache[a_reply.view];
				cached.owner = a_reply.binding.owner;
				cached.index = a_reply.binding.index;
				SweepExpired(mb.cache, mb.cacheSweep, [](const auto& a_cached) { return a_cached.owner.expired(); });
			}
			mb.arrived[a_reply.view] = std::move(a_reply.binding);
		});
		// The null bindings are published with the import context that any answer needs, so every answer drained above finds them. Bind needs them
		// to tell a cube slot from a flat one.
		TakeFixedBindings();
		for (const std::uint32_t slot : waiting)
			ResolveMaterialBinding(slot);
		mb.arrived.clear();
		FollowRelocatedTextures(relocated);
		UpdateHeightBounds();
		// A cursor behind the log resolves every used slot.
		const auto& log = tables.materialLog;
		if (!mb.cursor.Continues(log, 0)) {
			Tables::ForEachBit(tables.usedMaterialBits, [&](std::uint32_t a_slot) { ResolveMaterialBinding(a_slot); });
			mb.cursor.Restart(0);
		} else {
			for (const std::uint32_t slot : mb.cursor.Unread(log))
				ResolveMaterialBinding(slot);
		}
		mb.cursor.Advance(log);
		ForEachAddedBit(mb.usedSeen, tables.usedMaterialBits, [&](std::uint32_t a_slot) { ResolveMaterialBinding(a_slot); });
	}

	struct Coordinator::MaterialTextureBinder
	{
		struct Change
		{
			ID3D11ShaderResourceView* view = nullptr;
			DCLF::GpuTextures::Binding binding;
			bool feature = false, clear = false, cube = false;
			std::uint32_t at = 0;
		};

		Coordinator& self;
		std::uint32_t slot;
		Lookups::Material& entry;
		bool wasResolved = entry.resolved;
		const Lookups::MaterialOwners* owners = entry.bindingBlock.get();  // immutable
		// Gathered first and taken together, so a material never draws a mix of its previous and new textures.
		std::array<Change, kPixelTextureSlots + Extensions::kFeatureTextureSlots> changes{};
		std::uint32_t count = 0;
		bool pending = false;

		const void* OwnerOf(bool a_feature, std::uint32_t a_at) const
		{
			return owners ? (a_feature ? owners->features[a_at] : owners->textures[a_at]).get() : nullptr;
		}

		std::uint32_t& IndexOf(bool a_feature, std::uint32_t a_at) { return a_feature ? entry.featureIndex[a_at] : entry.textureIndex[a_at]; }
		ID3D11ShaderResourceView*& SeenOf(bool a_feature, std::uint32_t a_at) { return a_feature ? entry.featureViews[a_at] : entry.views[a_at]; }

		void Bind(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, bool a_feature, std::uint32_t a_at, bool a_cube = false)
		{
			const void* owner = OwnerOf(a_feature, a_at);
			const bool bound = owner && IndexOf(a_feature, a_at) != Lookups::kNone;
			// Asked anew if a move superseded its import, holding the old one meanwhile.
			if (bound && SeenOf(a_feature, a_at) == a_view && !(a_view && DCLF::GpuTextures::Superseded(owner)))
				return;
			// A null view asked for is a Texture2D's, which a cube slot must not read.
			const auto& fixed = self.sharedBindings.fixed;
			auto binding = !a_view && a_cube && fixed ? fixed->nullCube : self.MaterialViewBinding(a_view, a_sourceTag, slot);
			if (binding.pending) {
				pending = true;
			} else if (a_view && !a_feature && fixed && binding.owner) {
				// Some meshes name a file of another kind than the slot's: the Ebony Mail has a flat picture as its environment map. Such a read is
				// undefined, so the slot reads zero, as in D3D11. It remembers no view, since the owner of a null binding is not a view's import.
				using enum DCLF::GpuTextures::ViewKind;
				if (DCLF::GpuTextures::KindOf(binding.owner.get()) != (a_cube ? Cube : Texture2D)) {
					binding = a_cube ? fixed->nullCube : fixed->null;
					a_view = nullptr;
				}
			}
			changes[count++] = { a_view, std::move(binding), a_feature, false, a_cube, a_at };
		}

		void Clear(bool a_feature, std::uint32_t a_at)
		{
			if (IndexOf(a_feature, a_at) != Lookups::kNone || OwnerOf(a_feature, a_at) || SeenOf(a_feature, a_at))
				changes[count++] = { nullptr, {}, a_feature, true, false, a_at };
		}

		/** @brief Its members draw it with what it has until every view is answered. */
		bool Hold() const { return pending && wasResolved; }

		/** @brief The owners that change go to a_next, marked in the moved masks. */
		void Apply(bool& a_changed, bool& a_ownersChanged, Lookups::MaterialOwners& a_next, std::uint32_t& a_texturesMoved, std::uint32_t& a_featuresMoved)
		{
			for (std::uint32_t i = 0; i < count; ++i) {
				auto& c = changes[i];
				const auto step = HeldSlotStep(wasResolved, pending, c.clear || IndexOf(c.feature, c.at) != Lookups::kNone);
				if (step == SlotStep::Keep)
					continue;
				if (step == SlotStep::Empty) {
					// It remembers no view, so the slot asks again.
					if (const auto& fixed = self.sharedBindings.fixed)
						c = { nullptr, c.cube ? fixed->nullCube : fixed->null, c.feature, false, c.cube, c.at };
					else
						continue;
				}
				const void* owner = OwnerOf(c.feature, c.at);
				auto& moved = c.feature ? a_featuresMoved : a_texturesMoved;
				auto& nextOwner = c.feature ? a_next.features[c.at] : a_next.textures[c.at];
				auto& held = IndexOf(c.feature, c.at);
				const std::uint32_t index = c.clear ? Lookups::kNone : c.binding.index;
				const bool ownerChanged = owner != c.binding.owner.get();
				a_changed |= ownerChanged || held != index;
				if (ownerChanged) {
					a_ownersChanged = true;
					moved |= 1u << c.at;
					nextOwner = std::move(c.binding.owner);
				}
				held = index;
				SeenOf(c.feature, c.at) = c.view;
			}
		}
	};

	Coordinator::RelocatedTextures Coordinator::TakeRelocated(std::uint64_t& a_cursor)
	{
		RelocatedTextures relocated;
		relocated.complete = DCLF::GpuTextures::Get().RelocatedViews(a_cursor, relocated.views);
		return relocated;
	}

	void Coordinator::FollowRelocatedTextures(const RelocatedTextures& a_relocated)
	{
		const auto& [moved, complete] = a_relocated;
		if (complete && moved.empty())
			return;
		// The log overran, so every slot checks its bindings.
		const ankerl::unordered_dense::set<ID3D11ShaderResourceView*> views(moved.begin(), moved.end());
		for (std::uint32_t slot = 0; slot < lookups.materials.size(); ++slot) {
			const auto& entry = lookups.materials[slot];
			if (!entry.key.first)
				continue;
			auto moves = [&](auto* a_view) { return a_view && views.contains(a_view); };
			bool names = std::ranges::any_of(entry.views, moves) || std::ranges::any_of(entry.featureViews, moves);
			// A null view's owner is the null descriptor, not an import. A view with no owner is still asked for.
			if (!complete) {
				const Lookups::MaterialOwners none;
				const auto& block = entry.bindingBlock ? *entry.bindingBlock : none;
				auto movedAny = [](const auto& a_views, const auto& a_owners) {
					for (std::size_t i = 0; i < std::min(a_owners.size(), a_views.size()); ++i)
						if (a_views[i] && (!a_owners[i] || DCLF::GpuTextures::Superseded(a_owners[i].get())))
							return true;
					return false;
				};
				names = names || movedAny(entry.views, block.textures) || movedAny(entry.featureViews, block.features);
			}
			if (!names)
				continue;
			// An unused slot draws nothing, so it lets its bindings and the old storage go until used again.
			if (slot < tables.materials.size() && tables.materialSlots.Alive(slot) && tables.MaterialUsed(slot))
				ResolveMaterialBinding(slot, true);
			else
				RetireMaterialBinding(slot);
		}
	}

	void Coordinator::ResolveMaterialBinding(std::uint32_t a_slot, bool a_force)
	{
		auto& mb = materialBindings;
		// Only a used slot, since the used set certifies the views a record holds. A freed slot keeps its entry until its retirement comes back.
		if (a_slot >= tables.materials.size() || a_slot >= tables.materialSlotKey.size() || a_slot >= tables.materialVersion.size() ||
			!tables.materialSlots.Alive(a_slot) || !tables.MaterialUsed(a_slot))
			return;
		const auto& key = tables.materialSlotKey[a_slot];
		if (!key.first)
			return;
		const auto& material = tables.materials[a_slot];
		// Read before the entry is written, since a write copies its chunk when a publication shares it.
		if (const auto& current = lookups.materials[a_slot]; !a_force && current.key == key && current.resolved && !mb.held[a_slot] &&
															 current.recordVersion == tables.materialVersion[a_slot] && current.written == material.textureWritten)
			return;
		auto& entry = lookups.materials.Mutable(a_slot);
		bool changed = false;
		if (entry.key != key) {
			entry = {};
			entry.key = key;
			entry.textureIndex.fill(Lookups::kNone);
			entry.featureIndex.fill(Lookups::kNone);
			mb.held[a_slot] = 0;
			changed = true;
		}
		// A member keeps its previous views until the new ones are answered, since nothing else draws it.
		MaterialTextureBinder binder{ *this, a_slot, entry };
		const std::uint32_t textureWritten = material.textureWritten & ~(MaterialSources::FrameCharacterLight(key.second) ? 1u << kCharacterLightTexture : 0u);
		const std::uint32_t cubes = MaterialSources::CubeSlots(material.kind, key.second);
		for (std::uint32_t t = 0; t < kPixelTextureSlots; ++t) {
			if ((textureWritten >> t) & 1)
				binder.Bind(material.textures[t], t, false, t, ((cubes >> t) & 1) != 0);  // a null view: the null descriptor
			else
				binder.Clear(false, t);
		}
		for (std::uint32_t f = 0; f < Extensions::kFeatureTextureSlots; ++f) {
			if (material.featureTextures[f])
				binder.Bind(material.featureTextures[f], kFeatureSourceTag + f, true, f);
			else
				binder.Clear(true, f);
		}
		const bool hold = binder.Hold();
		if (hold) {
			// The answers so far are kept, or the cache would let them go.
			auto& kept = mb.heldAnswers[a_slot];
			kept.clear();
			for (std::uint32_t i = 0; i < binder.count; ++i)
				if (binder.changes[i].binding.owner)
					kept.push_back(binder.changes[i].binding.owner);
		} else {
			mb.heldAnswers.erase(a_slot);
		}
		mb.held[a_slot] = hold;
		bool ownersChanged = false;
		Lookups::MaterialOwners next;  // the owners that change
		std::uint32_t texturesMoved = 0, featuresMoved = 0;
		binder.Apply(changed, ownersChanged, next, texturesMoved, featuresMoved);
		if (hold) {
			next.height = binder.owners ? binder.owners->height : nullptr;
		} else {
			const bool pending = binder.pending;
			if (entry.resolved == pending)
				changed = true;
			entry.resolved = !pending;
			entry.written = material.textureWritten;  // the record's, so a character-light pass's is not resolved again every pass
			entry.recordVersion = tables.materialVersion[a_slot];
			next.height = MaterialHeightBounds(a_slot, material, entry, binder.owners, next, texturesMoved);
			if (next.height != (binder.owners ? binder.owners->height : nullptr))
				changed = ownersChanged = true;
			entry.heightBounds = next.height ? next.height->Ref() : RenderGraph::BufferRef{};
		}
		if (ownersChanged)
			entry.bindingBlock = SealMaterialOwners(key.first, binder.owners, next, texturesMoved, featuresMoved);
		if (changed)
			mb.MarkChanged(a_slot);
	}

	std::shared_ptr<const DCLF::HeightBounds::Pyramid> Coordinator::MaterialHeightBounds(std::uint32_t a_slot, const MaterialRecord& a_material,
		const Lookups::Material& a_entry, const Lookups::MaterialOwners* a_held, const Lookups::MaterialOwners& a_next, std::uint32_t a_texturesMoved)
	{
		if (!a_material.heightSlot)
			return nullptr;
		const std::uint32_t t = a_material.heightSlot - 1u;
		auto* view = a_entry.views[t];
		// A null view's owner is the null descriptor, not an import. The empty texture in place of one that is given up has no bounds.
		if (!view || a_entry.textureIndex[t] == Lookups::kNone || a_entry.textureIndex[t] == lookups.nullTexture)
			return nullptr;
		static const std::shared_ptr<const void> kNoOwner;
		const auto& owner = ((a_texturesMoved >> t) & 1) ? a_next.textures[t] : (a_held ? a_held->textures[t] : kNoOwner);
		auto& mb = materialBindings;
		auto pyramid = DCLF::HeightBounds::Get().Request(view, owner, a_entry.textureIndex[t], a_material.heightChannel, mb.heightReplies);
		if (!pyramid || pyramid->Built())
			return pyramid;
		auto& waiter = mb.heightWaiters[pyramid.get()];
		waiter.pyramid = std::move(pyramid);
		waiter.slots.insert(a_slot);
		// The texture has another window than the bounds were built from. They are close enough to draw with until the new ones are.
		if (a_held && a_held->height && a_held->height->Of(view, a_material.heightChannel))
			return a_held->height;
		return nullptr;
	}

	void Coordinator::UpdateHeightBounds()
	{
		auto& mb = materialBindings;
		std::vector<std::uint32_t> slots;
		mb.heightReplies.Drain([&](const DCLF::HeightBounds::Pyramid* a_pyramid) {
			// The answer of a waiter dropped by a reset names nothing.
			if (const auto it = mb.heightWaiters.find(a_pyramid); it != mb.heightWaiters.end()) {
				slots.insert(slots.end(), it->second.slots.begin(), it->second.slots.end());
				mb.heightWaiters.erase(it);
			}
		});
		const auto resolve = [&](std::uint32_t a_slot) {
			if (a_slot < tables.materials.size() && tables.materialSlots.Alive(a_slot) && tables.MaterialUsed(a_slot))
				ResolveMaterialBinding(a_slot, true);
			else if (a_slot < lookups.materials.size() && lookups.materials[a_slot].key.first)
				lookups.materials.Mutable(a_slot).recordVersion = ~0ull;  // no record's, so it is resolved once it is used again
		};
		for (const std::uint32_t slot : slots)
			resolve(slot);
		if (const auto serial = DCLF::HeightBounds::Get().WantedSerial(); serial != mb.heightSerial) {
			mb.heightSerial = serial;
			for (std::uint32_t slot = 0; slot < lookups.materials.size(); ++slot)
				resolve(slot);
		}
	}

	std::shared_ptr<const Lookups::MaterialOwners> Coordinator::SealMaterialOwners(const RE::BSShaderMaterial* a_material, const Lookups::MaterialOwners* a_held,
		Lookups::MaterialOwners& a_next, std::uint32_t a_texturesMoved, std::uint32_t a_featuresMoved)
	{
		auto& mb = materialBindings;
		auto keepUnmoved = [a_held](auto& a_owners, auto a_member, std::uint32_t a_moved) {
			for (std::uint32_t i = 0; a_held && i < a_owners.size(); ++i)
				if (!((a_moved >> i) & 1))
					a_owners[i] = (a_held->*a_member)[i];
			return std::ranges::any_of(a_owners, [](const auto& a_owner) { return a_owner != nullptr; });
		};
		const bool textures = keepUnmoved(a_next.textures, &Lookups::MaterialOwners::textures, a_texturesMoved);
		const bool features = keepUnmoved(a_next.features, &Lookups::MaterialOwners::features, a_featuresMoved);
		if (!textures && !features)
			return nullptr;
		auto& shared = mb.sealed[a_material];
		if (auto block = shared.lock(); block && block->textures == a_next.textures && block->features == a_next.features && block->height == a_next.height)
			return block;
		std::vector<std::shared_ptr<const void>> list;
		list.reserve(a_next.textures.size() + a_next.features.size() + 1);
		list.insert(list.end(), a_next.textures.begin(), a_next.textures.end());
		list.insert(list.end(), a_next.features.begin(), a_next.features.end());
		if (a_next.height)
			list.push_back(a_next.height);
		a_next.lease = DCLF::GpuTextures::Get().Seal(std::move(list));
		auto block = std::make_shared<const Lookups::MaterialOwners>(std::move(a_next));
		shared = block;
		SweepExpired(mb.sealed, mb.sealedSweep, [](const auto& a_block) { return a_block.expired(); });
		return block;
	}

	DCLF::GpuTextures::Binding Coordinator::MaterialViewBinding(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, std::uint32_t a_slot)
	{
		auto& mb = materialBindings;
		if (const auto it = mb.arrived.find(a_view); it != mb.arrived.end())
			return it->second;
		if (const auto it = mb.cache.find(a_view); it != mb.cache.end()) {
			if (auto owner = it->second.owner.lock(); owner && !(a_view && DCLF::GpuTextures::Superseded(owner.get())))
				return { it->second.index, std::move(owner) };
			mb.cache.erase(it);
		}
		// The material does not keep its textures' views alive, so the slot pins each view.
		auto [waiters, asked] = mb.inFlight.try_emplace(a_view);
		if (asked)
			DCLF::GpuTextures::Get().Request(a_view, a_sourceTag, mb.replies, mb.cookie);
		if (mb.waiting.emplace(a_view, a_slot).second)
			waiters->second.push_back(a_slot);
		return { Lookups::kNone, {}, true };
	}

	void Coordinator::RetireMaterialBinding(std::uint32_t a_slot)
	{
		auto& mb = materialBindings;
		if (a_slot >= lookups.materials.size())
			return;
		// The owners' last release runs on the cleanup queue, whichever publication holder lets go last.
		lookups.materials.Mutable(a_slot) = {};
		if (a_slot < mb.held.size())
			mb.held[a_slot] = 0;
		mb.heldAnswers.erase(a_slot);
		mb.MarkChanged(a_slot);
	}

	void Coordinator::ResetMaterialBindings()
	{
		auto& mb = materialBindings;
		mb.held.clear();
		mb.heldAnswers.clear();
		mb.changed.clear();
		mb.changedMark.clear();
		mb.inFlight.clear();
		mb.waiting.clear();
		mb.heightWaiters.clear();
		mb.sealed.clear();
		mb.sealedSweep = 0;
		mb.cache.clear();
		mb.arrived.clear();
		mb.usedSeen.clear();
		mb.cursor = {};
		++mb.cookie;
	}

	void Coordinator::VersionMaterialBindings()
	{
		DCLF_ZONE("CS.DCLF.Scene.VersionMaterialBindings");
		auto& mb = materialBindings;
		if (lookups.materialVersions.size() < lookups.materials.size())
			lookups.materialVersions.resize(lookups.materials.size(), 0);
		if (mb.changed.empty())
			return;
		for (const std::uint32_t slot : mb.changed) {
			mb.changedMark[slot] = 0;
			if (slot >= lookups.materials.size())
				continue;
			const std::uint32_t version = lookups.materials[slot].key.first ? lookups.NextVersion() : 0u;
			lookups.materials.Mutable(slot).version = version;
			lookups.materialVersions[slot] = version;
			lookups.materialLog.Push(slot);
		}
		mb.changed.clear();
		// A reader behind the trim reads every pair again.
		lookups.materialLog.Trim(kMaterialLogEntries);
		// A build against the old entries may have deferred draws they now resolve, or read an index they let go of.
		++lookups.generation;
	}
}
