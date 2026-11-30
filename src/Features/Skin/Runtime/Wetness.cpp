#include "Features/Skin.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Simulation/Lane.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/ThreadSide.h"

#include <algorithm>
#include <cmath>

// By PO3
// https://github.com/powerof3/Splashes-of-Skyrim/blob/master/src/Manager.cpp
float Skin::GetWaterHeight(const RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_pos)
{
	float waterHeight = -RE::NI_INFINITY;

	if (const auto waterManager = CS_ENGINE_READ(Water, CapturePoint, RE::TESWaterSystem::GetSingleton())) {
		waterHeight = a_ref->GetWaterHeight();

		if (waterHeight != -RE::NI_INFINITY) {
			return waterHeight;
		}

		const auto get_nearest_water_object_height = [&]() {
			for (const auto& waterObject : waterManager->waterObjects) {
				if (waterObject) {
					for (const auto& bound : waterObject->multiBounds) {
						if (bound) {
							if (auto size{ bound->size }; size.z <= 10.0f) {  //avoid sloped water
								auto center{ bound->center };
								const auto boundMin = center - size;
								const auto boundMax = center + size;
								if (!(a_pos.x < boundMin.x || a_pos.x > boundMax.x || a_pos.y < boundMin.y || a_pos.y > boundMax.y)) {
									return center.z;
								}
							}
						}
					}
				}
			}

			return -RE::NI_INFINITY;
		};

		waterHeight = get_nearest_water_object_height();
	}

	return waterHeight;
}

float4 Skin::GetWetness(RE::BSGeometry* geometry)
{
	// The capture took every loaded actor's wetness for the snapshot (CaptureWetness). The owner is only a key here. DCLF asks
	// from its game half in native (the frame values' inputs), which reads the snapshot it is building; the render side reads
	// the adopted one.
	const auto& snapshot = ThreadSide::GameSideOfRunningSplit() ? Snapshot::Building() : Snapshot::Current();
	const auto* block = snapshot ? snapshot->Block<WetnessBlock>() : nullptr;
	const auto* owner = geometry ? geometry->GetUserData() : nullptr;
	if (!block || !owner)
		return float4(0.0f, 0.0f, 0.0f, 0.0f);
	const auto& actors = block->actors;
	const auto it = std::ranges::lower_bound(actors, owner, std::less{}, &WetnessBlock::Entry::actor);
	return it != actors.end() && it->actor == owner ? it->wetness : float4(0.0f, 0.0f, 0.0f, 0.0f);
}

void Skin::CaptureWetness(Snapshot::Builder& a_builder)
{
	ThreadSide::ExpectGame("Advanced Skin's wetness fades");
	const std::uint32_t capture = ++wetnessCaptures;
	// The fade is game time: once per update, by the update's game delta (0 while paused). NPCs are read once a lane step, so their
	// fade is the time since their last read.
	const float fadeTime = std::max(settings.WetFadeTime, 0.001f);
	float fadeStep = a_builder.Built().gameDelta / fadeTime;
	wetnessNpcFadeSeconds += a_builder.Built().gameDelta;
	const auto npcGeneration = Simulation::Lane::NpcGeneration();
	const bool readNpcs = std::exchange(wetnessNpcGeneration, npcGeneration) != npcGeneration;
	// The two sliders are independent, so order them before building the ramp.
	const float sweatStart = std::max(settings.StartSweat, settings.FullSweat);
	const float sweatFull = std::min(settings.StartSweat, settings.FullSweat);
	const float sweatRange = sweatStart - sweatFull;

	// Drop actors not seen since the last NPC read; clearing everything would reset the wetness fade of actors still loaded.
	if (readNpcs && actorWetnessMap.size() > 1024)
		std::erase_if(actorWetnessMap, [last = wetnessNpcCapture](const auto& entry) { return entry.second.capture < last; });
	if (readNpcs)
		wetnessNpcCapture = capture;

	WetnessBlock block;
	const auto add = [&](RE::Actor* actor) {
		if (!actor || !actor->Is3DLoaded())
			return;
		auto [it, inserted] = actorWetnessMap.try_emplace(actor->GetFormID());
		auto& cached = it->second;
		// A form ID can name another actor object after a reload, so its entry starts again.
		if (!inserted && cached.actor != actor) {
			cached = {};
			inserted = true;
		}
		cached.actor = actor;
		if (!inserted && cached.capture == capture)
			return;
		cached.capture = capture;

		float4 wetness = float4(0.0f, 0.0f, 0.0f, 0.0f);
		const float positionZ = actor->GetPositionZ();
		wetness.z = positionZ;
		const float stamina = actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kStamina);
		const float permanentStamina = actor->AsActorValueOwner()->GetPermanentActorValue(RE::ActorValue::kStamina);
		const float temporaryStamina = actor->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, RE::ActorValue::kStamina);
		const float maxStamina = std::max(permanentStamina + temporaryStamina, 1.0f);
		const float staminaPercentage = actor->IsDead() ? 1.0f : (stamina / maxStamina);
		wetness.x = (sweatRange < 1e-5f)              ? 0.0f :
		            (staminaPercentage >= sweatStart) ? 0.0f :
		            (staminaPercentage <= sweatFull)  ? 1.0f :
		                                                (sweatStart - staminaPercentage) / sweatRange;
		if (actor->IsInWater()) {
			wetness.y = 2.0f;
			const float waterHeight = GetWaterHeight(actor, actor->GetPosition());
			wetness.w = std::max(0.0f, waterHeight - positionZ);
		}

		if (inserted) {
			cached.wetness = wetness;
		} else {
			if (cached.wetness.x < wetness.x) {
				cached.wetness.x = wetness.x;
			} else if (cached.wetness.x > wetness.x) {
				cached.wetness.x -= fadeStep;
				cached.wetness.x = std::max(cached.wetness.x, 0.0f);
			}
			wetness.x = cached.wetness.x;

			if (cached.wetness.y < wetness.y) {
				cached.wetness.y = wetness.y;
				if (cached.wetness.w < wetness.w) {
					cached.wetness.w = wetness.w;
				} else {
					wetness.w = cached.wetness.w;
				}
			} else if (cached.wetness.y > wetness.y) {
				cached.wetness.y -= fadeStep;
				cached.wetness.y = std::max(cached.wetness.y, 0.0f);
				wetness.y = cached.wetness.y;
				if (wetness.y == 0.0f) {
					wetness.w = 0.0f;
					cached.wetness.w = 0.0f;
				} else if (cached.wetness.w < wetness.w) {
					cached.wetness.w = wetness.w;
				} else {
					wetness.w = cached.wetness.w;
				}
			} else if (cached.wetness.w < wetness.w) {
				cached.wetness.w = wetness.w;
			} else {
				wetness.w = cached.wetness.w;
			}
			cached.wetness = wetness;
		}
		block.actors.push_back({ actor, cached.wetness });
	};
	if (auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))
		add(player);
	if (readNpcs) {
		const std::size_t first = block.actors.size();
		fadeStep = wetnessNpcFadeSeconds / fadeTime;
		wetnessNpcFadeSeconds = 0.0f;
		if (auto* lists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton()))
			lists->ForAllActors([&](RE::Actor* a_actor) {
				add(a_actor);
				return RE::BSContainer::ForEachResult::kContinue;
			});
		wetnessNpcEntries.assign(block.actors.begin() + static_cast<std::ptrdiff_t>(first), block.actors.end());
	} else {
		block.actors.insert(block.actors.end(), wetnessNpcEntries.begin(), wetnessNpcEntries.end());
	}
	std::ranges::sort(block.actors, std::less{}, &WetnessBlock::Entry::actor);
	a_builder.Set(std::move(block));
}
