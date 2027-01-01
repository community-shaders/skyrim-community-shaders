// Coordinator::UpdateSharedBindings and its helpers. Scene lane.

#include "Internal.h"
#include "Utils/Zones.h"

#include <DirectXTex.h>

namespace SceneRenderer::Scene
{
	namespace
	{
		constexpr std::uint32_t kProjectedSourceTag = DCLF::GpuTextures::Tag(DCLF::GpuTextures::Source::Projected);
		constexpr std::uint32_t kMaskSourceTag = DCLF::GpuTextures::Tag(DCLF::GpuTextures::Source::Mask);
		constexpr std::uint32_t kShadowSourceTag = DCLF::GpuTextures::Tag(DCLF::GpuTextures::Source::ShadowDiffuse);
	}

	void Coordinator::UpdateSharedBindings()
	{
		DCLF_ZONE("CS.DCLF.Scene.SharedBindings");
		auto& sb = sharedBindings;
		const std::uint32_t answeredKinds = DrainSharedReplies();
		// An answer for a texture the index let go of meanwhile is dropped.
		if (answeredKinds & (1u << SharedBindings::kShadow))
			for (const auto& answer : sb.arrived)
				ResolveShadowTextureBinding(answer.first);
		TakeFixedBindings();
		FollowRelocatedSharedTextures();
		if (auto capture = channels.projectedPosted.Load(); capture != sb.projectedSeen) {
			sb.projectedSeen = std::move(capture);
			ResolveProjectedBindings(0xf);
		} else if (sb.projectedPending && (answeredKinds & (1u << SharedBindings::kProjected))) {
			ResolveProjectedBindings(sb.projectedPending);
		}
		ResolveShadowMask();
		std::vector<std::pair<ID3D11ShaderResourceView*, bool>> changes;
		tables.TakeShadowTextureChanges(changes);
		ApplyShadowTextureChanges(changes);
		sb.arrived.clear();
		SealSharedBindingBlock();
		TracyPlot("CS.DCLF.ShadowTextureChanges", static_cast<std::int64_t>(changes.size()));
		TracyPlot("CS.DCLF.ShadowTexturePending", static_cast<std::int64_t>(sb.shadowPending));
		TracyPlot("CS.DCLF.ShadowTextureOwners", static_cast<std::int64_t>(sb.shadowTextures.size() - sb.shadowPending));
	}

	void Coordinator::FollowRelocatedSharedTextures()
	{
		auto& sb = sharedBindings;
		// A superseded import holds its old storage while held here. Each asks for the new import and draws with the old one until answered. The owner
		// of a texture that was given up is superseded once the texture loads after all.
		std::vector<ID3D11ShaderResourceView*> moved;
		for (const auto& [view, owner] : lookups.shadowTextureOwners)
			if (DCLF::GpuTextures::Superseded(owner.get()))
				moved.push_back(view);
		for (auto* view : moved) {
			const auto it = sb.shadowTextures.find(view);
			if (it == sb.shadowTextures.end() || it->second.pending)
				continue;
			it->second.pending = true;
			++sb.shadowPending;
			ResolveShadowTextureBinding(view);
		}
		std::uint32_t projected = 0;
		for (std::uint32_t i = 0; i < lookups.projectedTextures.size(); ++i) {
			if (DCLF::GpuTextures::Superseded(lookups.projectedOwners[i].get()))
				projected |= 1u << i;
		}
		if (projected)
			ResolveProjectedBindings(projected);
	}

	std::uint32_t Coordinator::DrainSharedReplies()
	{
		auto& sb = sharedBindings;
		// An owner's last release runs on the cleanup queue, never on this thread.
		std::uint32_t answeredKinds = 0;
		sb.replies.Drain([&](DCLF::GpuTextures::Reply&& a_reply) {
			if (a_reply.cookie != sb.cookie)
				return;
			std::uint32_t kinds = 0;
			if (const auto it = sb.inFlight.find(a_reply.view); it != sb.inFlight.end()) {
				kinds = it->second;
				sb.inFlight.erase(it);
			}
			answeredKinds |= kinds;
			if (a_reply.binding.owner) {
				auto& cached = sb.cache[a_reply.view];
				cached.owner = a_reply.binding.owner;
				cached.index = a_reply.binding.index;
				SweepExpired(sb.cache, sb.cacheSweep, [](const auto& a_cached) { return a_cached.owner.expired(); });
			}
			sb.arrived[a_reply.view] = std::move(a_reply.binding);
		});
		return answeredKinds;
	}

	void Coordinator::TakeFixedBindings()
	{
		auto& sb = sharedBindings;
		// The null texture and the samplers are the shadow builds' too, so a change moves both generations.
		if (auto fixed = DCLF::GpuTextures::Get().Fixed(); fixed != sb.fixed) {
			sb.fixed = std::move(fixed);
			const std::uint32_t nullTexture = sb.fixed ? sb.fixed->null.index : Lookups::kNone;
			std::array<std::uint32_t, DCLF::GpuTextures::kSamplerCount> samplers;
			static_assert(std::tuple_size_v<decltype(lookups.samplers)> == DCLF::GpuTextures::kSamplerCount);
			for (std::uint32_t i = 0; i < DCLF::GpuTextures::kSamplerCount; ++i)
				samplers[i] = sb.fixed ? sb.fixed->samplers[i].index : Lookups::kNone;
			const bool samplersResolved = sb.fixed != nullptr;
			const auto noteWritten = [&] {
				lookups.sharedVersion = lookups.NextVersion();
				++lookups.generation;
				++lookups.shadowGeneration;
			};
			if (lookups.nullTexture != nullTexture) {
				lookups.nullTexture = nullTexture;
				noteWritten();
			}
			if (lookups.samplersResolved != samplersResolved || !std::equal(samplers.begin(), samplers.end(), lookups.samplers.begin())) {
				std::copy(samplers.begin(), samplers.end(), lookups.samplers.begin());
				lookups.samplersResolved = samplersResolved;
				noteWritten();
			}
			sb.sharedChanged = true;
		}
	}

	void Coordinator::ResolveShadowMask()
	{
		auto& sb = sharedBindings;
		// Every technique that reads the mask reads this one. The technique rows are made from the same capture.
		auto* view = FrameGlobals::Current().shadowMaskHeld.get();
		// A resize gives the view a new image, and the old one may be freed, so the null texture is read until the new import arrives. The null
		// texture's own owner is no import and cannot be asked.
		const bool superseded = lookups.shadowMask != Lookups::kNone && lookups.shadowMask != lookups.nullTexture &&
		                        DCLF::GpuTextures::Superseded(lookups.shadowMaskOwner.get());
		if (sb.maskSettled && sb.maskView == view && !superseded)
			return;
		DCLF::GpuTextures::Binding binding{ Lookups::kNone, {}, true };
		if (view)
			binding = SharedViewBinding(view, kMaskSourceTag, SharedBindings::kMask);
		else if (sb.fixed)
			binding = sb.fixed->null;
		sb.maskSettled = !binding.pending;
		sb.maskView = view;
		if (binding.pending) {
			// Set members draw with the mask held now.
			if (!superseded || !sb.fixed)
				return;
			binding = sb.fixed->null;
		}
		if (lookups.shadowMask == binding.index && lookups.shadowMaskOwner == binding.owner)
			return;
		lookups.shadowMask = binding.index;
		lookups.shadowMaskOwner = std::move(binding.owner);
		lookups.sharedVersion = lookups.NextVersion();
		++lookups.generation;
		sb.sharedChanged = true;
	}

	void Coordinator::ApplyShadowTextureChanges(const std::vector<std::pair<ID3D11ShaderResourceView*, bool>>& a_changes)
	{
		auto& sb = sharedBindings;
		for (const auto& [view, present] : a_changes) {
			if (present) {
				if (!sb.shadowTextures.try_emplace(view).second)
					continue;
				++sb.shadowPending;
				ResolveShadowTextureBinding(view);
			} else if (const auto it = sb.shadowTextures.find(view); it != sb.shadowTextures.end()) {
				// Its casters have gone. The owner's last release runs on the cleanup queue.
				if (it->second.pending)
					--sb.shadowPending;
				sb.shadowTextures.erase(it);
				if (lookups.shadowTextures.erase(view))
					++lookups.shadowGeneration;
				lookups.shadowTextureOwners.erase(view);
			}
		}
	}

	void Coordinator::SealSharedBindingBlock()
	{
		auto& sb = sharedBindings;
		if (sb.sharedChanged) {
			std::vector<std::shared_ptr<const void>> owners;
			owners.reserve(2 + DCLF::GpuTextures::kSamplerCount + lookups.projectedOwners.size());
			if (sb.fixed) {
				owners.push_back(sb.fixed->null.owner);
				for (const auto& sampler : sb.fixed->samplers)
					owners.push_back(sampler.owner);
			}
			owners.insert(owners.end(), lookups.projectedOwners.begin(), lookups.projectedOwners.end());
			owners.push_back(lookups.shadowMaskOwner);
			lookups.sharedBindingBlock = DCLF::GpuTextures::Get().Seal(std::move(owners));
			++lookups.changes;
			sb.sharedChanged = false;
		}
	}

	DCLF::GpuTextures::Binding Coordinator::SharedViewBinding(ID3D11ShaderResourceView* a_view, std::uint32_t a_sourceTag, SharedBindings::Kind a_kind)
	{
		auto& sb = sharedBindings;
		// Every slot this answers is a Texture2D.
		const auto flat = [](DCLF::GpuTextures::Binding a_binding) { return DCLF::GpuTextures::Get().OfKind(std::move(a_binding), DCLF::GpuTextures::ViewKind::Texture2D); };
		if (const auto it = sb.arrived.find(a_view); it != sb.arrived.end() && !DCLF::GpuTextures::Superseded(it->second.owner.get()))
			return flat(it->second);
		// A caster's diffuse is its material's t0. A live owner holds the view, so its address still names the same view.
		auto known = [&](auto& a_cache, DCLF::GpuTextures::Binding& a_out) {
			const auto it = a_cache.find(a_view);
			if (it == a_cache.end())
				return false;
			if (auto owner = it->second.owner.lock(); owner && !DCLF::GpuTextures::Superseded(owner.get())) {
				a_out = { it->second.index, std::move(owner) };
				return true;
			}
			a_cache.erase(it);
			return false;
		};
		if (DCLF::GpuTextures::Binding binding; known(sb.cache, binding) || known(materialBindings.cache, binding))
			return flat(std::move(binding));
		// The request takes its own reference on the view at once.
		auto [waiting, asked] = sb.inFlight.try_emplace(a_view, 0u);
		if (asked)
			DCLF::GpuTextures::Get().Request(a_view, a_sourceTag, sb.replies, sb.cookie);
		waiting->second |= 1u << a_kind;
		return { Lookups::kNone, {}, true };
	}

	void Coordinator::ResolveProjectedBindings(std::uint32_t a_textures)
	{
		auto& sb = sharedBindings;
		for (std::uint32_t i = 0; i < lookups.projectedTextures.size(); ++i) {
			if (!((a_textures >> i) & 1))
				continue;
			// Unresolvable until captured, which defers the ProjectedUV pipelines' draws.
			auto* view = sb.projectedSeen ? sb.projectedSeen->views[i].get() : nullptr;
			auto binding = view ? SharedViewBinding(view, kProjectedSourceTag + i, SharedBindings::kProjected) : DCLF::GpuTextures::Binding{ Lookups::kNone, {} };
			if (binding.pending)
				sb.projectedPending |= 1u << i;
			else
				sb.projectedPending &= ~(1u << i);
			// The set's ProjectedUV members draw with the texture held now until another is there.
			if ((binding.pending || !view) && lookups.projectedOwners[i] && lookups.projectedTextures[i] != Lookups::kNone)
				continue;
			if (i == 0 && view && !binding.pending) {
				// As LinearLighting's SetupGeometry hook decides it for the engine's own draws: from the bound view's format.
				D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
				view->GetDesc(&desc);
				const bool srgb = DirectX::IsSRGB(desc.Format);
				if (lookups.projectedDiffuseSRGB != srgb) {
					lookups.projectedDiffuseSRGB = srgb;
					lookups.sharedVersion = lookups.NextVersion();
					sb.sharedChanged = true;
				}
			}
			const bool ownerChanged = lookups.projectedOwners[i].get() != binding.owner.get();
			const bool indexChanged = lookups.projectedTextures[i] != binding.index;
			if (!ownerChanged && !indexChanged)
				continue;
			++lookups.generation;
			lookups.sharedVersion = lookups.NextVersion();
			lookups.projectedTextures[i] = binding.index;
			lookups.projectedOwners[i] = std::move(binding.owner);
			sb.sharedChanged = true;
		}
	}

	void Coordinator::ResolveShadowTextureBinding(ID3D11ShaderResourceView* a_view)
	{
		auto& sb = sharedBindings;
		const auto it = sb.shadowTextures.find(a_view);
		if (it == sb.shadowTextures.end() || !it->second.pending)
			return;
		// The view is alive because a member's record names it.
		auto binding = SharedViewBinding(a_view, kShadowSourceTag, SharedBindings::kShadow);
		if (binding.pending)
			return;  // not in the lookups' table until answered, so its casters wait
		// A texture that is given up is an answer too: FollowRelocatedSharedTextures asks again if it loads after all.
		it->second.pending = false;
		--sb.shadowPending;
		auto [slot, inserted] = lookups.shadowTextures.try_emplace(a_view, binding.index);
		const auto owner = lookups.shadowTextureOwners.find(a_view);
		const void* heldOwner = owner == lookups.shadowTextureOwners.end() ? nullptr : owner->second.get();
		if (inserted || slot->second != binding.index || heldOwner != binding.owner.get())
			++lookups.shadowGeneration;
		slot->second = binding.index;
		if (binding.owner)
			lookups.shadowTextureOwners[a_view] = std::move(binding.owner);
		else if (owner != lookups.shadowTextureOwners.end())
			lookups.shadowTextureOwners.erase(owner);
	}

	void Coordinator::ResetSharedBindings()
	{
		// The posted projected capture is the game half's and stays for the next pass.
		auto& sb = sharedBindings;
		sb.projectedSeen.reset();
		sb.projectedPending = 0;
		sb.fixed.reset();
		sb.sharedChanged = false;
		sb.maskView = nullptr;
		sb.maskSettled = false;
		sb.shadowTextures.clear();
		sb.shadowPending = 0;
		sb.inFlight.clear();
		sb.cache.clear();
		sb.arrived.clear();
		++sb.cookie;
	}
}
