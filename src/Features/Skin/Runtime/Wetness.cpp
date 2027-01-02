#include "Features/Skin.h"
#include "Globals.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "Simulation/Publication.h"
#include "Simulation/Step.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/ThreadSide.h"

#include <algorithm>
#include <functional>
#include <utility>

// By PO3
// https://github.com/powerof3/Splashes-of-Skyrim/blob/master/src/Manager.cpp
float Skin::GetWaterHeight(float a_own, const RE::NiPoint3& a_pos)
{
	float waterHeight = -RE::NI_INFINITY;

	if (const auto waterManager = CS_ENGINE_READ(Water, RE::TESWaterSystem::GetSingleton())) {
		waterHeight = a_own;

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

float4 Skin::WetnessBlock::Of(const void* a_actor) const
{
	const auto it = std::ranges::lower_bound(actors, a_actor, std::less<const void*>{}, &Entry::actor);
	return it != actors.end() && it->actor == a_actor ? it->wetness : float4(0.0f, 0.0f, 0.0f, 0.0f);
}

std::shared_ptr<const Skin::WetnessBlock> Skin::HeldWetness()
{
	// DCLF's game half asks while it builds a snapshot; the render side reads the adopted one.
	const auto& snapshot = ThreadSide::GameSideOfRunningSplit() ? Snapshot::Building() : Snapshot::Current();
	return { snapshot, snapshot ? snapshot->Block<WetnessBlock>() : nullptr };
}

float4 Skin::GetWetness(RE::BSGeometry* geometry)
{
	const auto* owner = geometry ? geometry->GetUserData() : nullptr;
	const auto block = HeldWetness();
	return owner && block ? block->Of(owner) : float4(0.0f, 0.0f, 0.0f, 0.0f);
}

namespace
{
	/** @brief Wetness rises at once and dries by a_step. The depth holds while the body is wet. */
	float4 Dried(const float4& a_from, const float4& a_now, float a_step)
	{
		float4 out = a_now;
		out.x = a_from.x > a_now.x ? std::max(a_from.x - a_step, 0.0f) : a_now.x;
		out.y = a_from.y > a_now.y ? std::max(a_from.y - a_step, 0.0f) : a_now.y;
		out.w = out.y > 0.0f ? std::max(a_from.w, a_now.w) : 0.0f;
		return out;
	}
}

void Skin::CaptureWetness(Snapshot::Builder& a_builder)
{
	ThreadSide::ExpectGame("Advanced Skin's wetness fades");
	// The fade is game time: once per update, by the update's game delta (0 while paused). NPCs are read once a lane step, so their
	// fade is the time since their last read.
	const float fadeTime = std::max(inputs->settings.WetFadeTime, 0.001f);
	const float playerStep = a_builder.Built().gameDelta / fadeTime;
	wetnessNpcFadeSeconds += a_builder.Built().gameDelta;
	// The two sliders are independent, so order them before building the ramp.
	const float sweatStart = std::max(inputs->settings.StartSweat, inputs->settings.FullSweat);
	const float sweatFull = std::min(inputs->settings.StartSweat, inputs->settings.FullSweat);
	const float sweatRange = sweatStart - sweatFull;

	const auto wetnessOf = [&](const SceneRenderer::WriterPublish::ActorVitals& a_vitals) {
		float4 wetness{ 0.0f, 0.0f, a_vitals.position.z, 0.0f };
		const float maxStamina = std::max(a_vitals.staminaPermanent + a_vitals.staminaTemporary, 1.0f);
		const float staminaPercentage = a_vitals.dead ? 1.0f : (a_vitals.stamina / maxStamina);
		wetness.x = (sweatRange < 1e-5f)              ? 0.0f :
		            (staminaPercentage >= sweatStart) ? 0.0f :
		            (staminaPercentage <= sweatFull)  ? 1.0f :
		                                                (sweatStart - staminaPercentage) / sweatRange;
		if (a_vitals.inWater) {
			wetness.y = 2.0f;
			wetness.w = std::max(0.0f, GetWaterHeight(a_vitals.waterHeight, a_vitals.position) - a_vitals.position.z);
		}
		return wetness;
	};
	const auto find = [](std::vector<WetnessBlock::Entry>& a_actors, const RE::TESObjectREFR* a_actor) {
		return std::ranges::lower_bound(a_actors, a_actor, std::less{}, &WetnessBlock::Entry::actor);
	};
	// A form ID can name another actor object after a reload, and an address another actor. Either starts again.
	const auto next = [&](const RE::TESObjectREFR* a_actor, RE::FormID a_formID, const SceneRenderer::WriterPublish::ActorVitals& a_vitals, float a_step) {
		const auto now = wetnessOf(a_vitals);
		const auto held = find(actorWetness, a_actor);
		const bool same = held != actorWetness.end() && held->actor == a_actor && held->formID == a_formID;
		return WetnessBlock::Entry{ a_actor, a_formID, same ? Dried(held->wetness, now, a_step) : now };
	};

	if (const auto* records = SceneRenderer::WriterPublish::ReadActors(a_builder.Built().sim.get())) {
		const RE::TESObjectREFR* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
		std::optional<WetnessBlock::Entry> playerEntry;
		if (const auto* record = records->Record(player)) {
			auto vitals = record->vitals;
			// The player's position is the main thread's own state (its movement runs after its 3D update).
			vitals.position = player->GetPosition();
			playerEntry = next(player, record->formID, vitals, playerStep);
		}
		if (const auto step = Simulation::NpcGeneration(); std::exchange(wetnessNpcGeneration, step) != step) {
			const float npcStep = std::exchange(wetnessNpcFadeSeconds, 0.0f) / fadeTime;
			std::vector<WetnessBlock::Entry> actors;
			actors.reserve(actorWetness.size());
			records->ForEach([&](const void* a_actor, const SceneRenderer::WriterPublish::ActorRecord& a_record) {
				if (a_actor != player)
					actors.push_back(next(static_cast<const RE::TESObjectREFR*>(a_actor), a_record.formID, a_record.vitals, npcStep));
			});
			std::ranges::sort(actors, std::less{}, &WetnessBlock::Entry::actor);
			actorWetness = std::move(actors);
		}
		if (playerEntry) {
			const auto held = find(actorWetness, player);
			if (held != actorWetness.end() && held->actor == player)
				*held = *playerEntry;
			else
				actorWetness.insert(held, *playerEntry);
		}
	}
	a_builder.Set(WetnessBlock{ actorWetness });
}
