#include "Features/Skin.h"
#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Simulation/Lane.h"
#include "Simulation/Publication.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/ThreadSide.h"

#include <algorithm>
#include <cmath>

// By PO3
// https://github.com/powerof3/Splashes-of-Skyrim/blob/master/src/Manager.cpp
float Skin::GetWaterHeight(const RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_pos)
{
	return WaterHeightAt(a_ref->GetWaterHeight(), a_pos);
}

float Skin::WaterHeightAt(float a_own, const RE::NiPoint3& a_pos)
{
	float waterHeight = -RE::NI_INFINITY;

	if (const auto waterManager = CS_ENGINE_READ(Water, CapturePoint, RE::TESWaterSystem::GetSingleton())) {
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

namespace
{
	/** @brief What the wetness of one actor is made from: its stamina, death, water and height. */
	struct WetnessInputs
	{
		RE::NiPoint3 position{};
		float stamina = 0.0f;
		float staminaPermanent = 0.0f;
		float staminaTemporary = 0.0f;
		float ownWaterHeight = 0.0f;  // the reference's own water height, read only in water
		bool dead = false;
		bool inWater = false;
	};

	WetnessInputs LiveInputs(RE::Actor& a_actor)
	{
		WetnessInputs in;
		in.position = a_actor.GetPosition();
		in.stamina = a_actor.AsActorValueOwner()->GetActorValue(RE::ActorValue::kStamina);
		in.staminaPermanent = a_actor.AsActorValueOwner()->GetPermanentActorValue(RE::ActorValue::kStamina);
		in.staminaTemporary = a_actor.GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, RE::ActorValue::kStamina);
		in.dead = a_actor.IsDead();
		in.inWater = a_actor.IsInWater();
		if (in.inWater)
			in.ownWaterHeight = a_actor.GetWaterHeight();
		return in;
	}

	WetnessInputs RecordInputs(const DCLF::WriterPublish::ActorVitals& a_vitals)
	{
		return { a_vitals.position, a_vitals.stamina, a_vitals.staminaPermanent, a_vitals.staminaTemporary, a_vitals.waterHeight, a_vitals.dead, a_vitals.inWater };
	}

	/** @brief Observe mode: a live read against the actor's newest record. */
	void ObserveInputs(const RE::Actor& a_actor, const WetnessInputs& a_live)
	{
		using DCLF::WriterPublish::ActorReader;
		using DCLF::WriterPublish::ReaderCheck;
		const auto record = DCLF::WriterPublish::NewestActorRecord(&a_actor);
		if (!record || record->formID != a_actor.GetFormID()) {
			const char* name = a_actor.GetName();
			DCLF::WriterPublish::NoteReaderMiss(ActorReader::Wetness, fmt::format("{} {:08X}", name ? name : "", a_actor.GetFormID()));
			return;
		}
		const auto published = RecordInputs(record->vitals);
		const auto same = [](const auto& a_a, const auto& a_b) { return std::memcmp(&a_a, &a_b, sizeof(a_a)) == 0; };
		// What the wetness reads: the height, and the ground position only in water (the water objects' bounds). The player's position is
		// the main thread's (its movement runs after its 3D update): read mode reads it live.
		const bool position = !a_actor.IsPlayerRef() &&
		                      (!same(a_live.position.z, published.position.z) ||
								  (a_live.inWater && (!same(a_live.position.x, published.position.x) || !same(a_live.position.y, published.position.y))));
		const bool stamina = !same(a_live.stamina, published.stamina) || !same(a_live.staminaPermanent, published.staminaPermanent) ||
		                     !same(a_live.staminaTemporary, published.staminaTemporary);
		const bool state = a_live.dead != published.dead || a_live.inWater != published.inWater ||
		                   (a_live.inWater && !same(a_live.ownWaterHeight, published.ownWaterHeight));
		if (!position && !stamina && !state) {
			DCLF::WriterPublish::NoteReader(ActorReader::Wetness, ReaderCheck::Match);
			return;
		}
		DCLF::WriterPublish::NoteReaderMismatch(ActorReader::Wetness, a_actor.GetFormID(),
			fmt::format("position {} ({} {} {} published {} {} {}), stamina {} ({} / {} + {}, published {} / {} + {}), dead {} / {}, in water {} / {}; record from {}",
				position, a_live.position.x, a_live.position.y, a_live.position.z, published.position.x, published.position.y, published.position.z, stamina,
				a_live.stamina, a_live.staminaPermanent, a_live.staminaTemporary, published.stamina, published.staminaPermanent, published.staminaTemporary,
				a_live.dead, published.dead, a_live.inWater, published.inWater, DCLF::WriterPublish::SourceName(record->source)));
	}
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

	// The simulation publication (snapact2.md): read mode takes the inputs from the actors' records, observe compares the live reads
	// with the newest records.
	using DCLF::WriterPublish::ActorReader;
	using DCLF::WriterPublish::ReaderCheck;
	const auto* records = DCLF::WriterPublish::ReadActors(a_builder.Built().sim.get());
	const bool observe = !records && Simulation::Publication::Observes(Simulation::Publication::Family::Actors);

	WetnessBlock block;
	// a_actor is a key only when a_inputs came from a record.
	const auto apply = [&](const RE::TESObjectREFR* a_actor, RE::FormID a_formID, const WetnessInputs& a_inputs) {
		auto [it, inserted] = actorWetnessMap.try_emplace(a_formID);
		auto& cached = it->second;
		// A form ID can name another actor object after a reload, so its entry starts again.
		if (!inserted && cached.actor != a_actor) {
			cached = {};
			inserted = true;
		}
		cached.actor = a_actor;
		if (!inserted && cached.capture == capture)
			return;
		cached.capture = capture;

		float4 wetness = float4(0.0f, 0.0f, 0.0f, 0.0f);
		const float positionZ = a_inputs.position.z;
		wetness.z = positionZ;
		const float maxStamina = std::max(a_inputs.staminaPermanent + a_inputs.staminaTemporary, 1.0f);
		const float staminaPercentage = a_inputs.dead ? 1.0f : (a_inputs.stamina / maxStamina);
		wetness.x = (sweatRange < 1e-5f)              ? 0.0f :
		            (staminaPercentage >= sweatStart) ? 0.0f :
		            (staminaPercentage <= sweatFull)  ? 1.0f :
		                                                (sweatStart - staminaPercentage) / sweatRange;
		if (a_inputs.inWater) {
			wetness.y = 2.0f;
			const float waterHeight = WaterHeightAt(a_inputs.ownWaterHeight, a_inputs.position);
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
		block.actors.push_back({ a_actor, cached.wetness });
	};
	const auto add = [&](RE::Actor* actor) {
		if (!actor || !actor->Is3DLoaded())
			return;
		const auto inputs = LiveInputs(*actor);
		if (observe)
			ObserveInputs(*actor, inputs);
		apply(actor, actor->GetFormID(), inputs);
	};
	constexpr RE::FormID kPlayer = 0x14;
	if (records) {
		if (const auto* player = records->Record(CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))) {
			DCLF::WriterPublish::NoteReader(ActorReader::Wetness, ReaderCheck::FromRecord);
			auto inputs = RecordInputs(player->vitals);
			// The player's position is the main thread's own state (its movement runs after its 3D update).
			inputs.position = static_cast<const RE::TESObjectREFR*>(CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))->GetPosition();
			apply(static_cast<const RE::TESObjectREFR*>(player->actor), player->formID, inputs);
		}
	} else if (auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton()))
		add(player);
	if (readNpcs) {
		const std::size_t first = block.actors.size();
		fadeStep = wetnessNpcFadeSeconds / fadeTime;
		wetnessNpcFadeSeconds = 0.0f;
		if (records)
			records->ForEach([&](const void* a_actor, const DCLF::WriterPublish::ActorRecord& a_record) {
				if (a_record.formID == kPlayer)
					return;
				DCLF::WriterPublish::NoteReader(ActorReader::Wetness, ReaderCheck::FromRecord);
				apply(static_cast<const RE::TESObjectREFR*>(a_actor), a_record.formID, RecordInputs(a_record.vitals));
			});
		else if (auto* lists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton()))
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
