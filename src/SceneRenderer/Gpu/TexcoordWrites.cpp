#include "SceneRenderer/Gpu/TexcoordWrites.h"

#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "Simulation/Step.h"

#include <swf/swf.h>

namespace SceneRenderer::TexcoordWrites
{
	namespace
	{
		TexcoordRecords records;

		auto TexcoordsOf(const RE::BSShaderMaterial& a_material)
		{
			return [&a_material] {
				TexcoordRecords::Record record;
				record.flips = Simulation::TextureFlips();
				for (std::size_t b = 0; b < 2; ++b)
					record.values[b] = { a_material.texCoordOffset[b].x, a_material.texCoordOffset[b].y, a_material.texCoordScale[b].x, a_material.texCoordScale[b].y };
				return record;
			};
		}

		constexpr std::size_t kControllerTarget = 0x38, kControllerType = 0x50;

		/** @brief NiTimeController slot 0x27, at POST. Types from FirstTransform on write one TexcoordOffset buffer of the target's material. */
		template <std::uint32_t FirstTransform>
		void OnTransformController(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* controller = SceneWriter::Arg<const std::byte*>(a_event, 0);
			if (!controller || *reinterpret_cast<const std::uint32_t*>(controller + kControllerType) < FirstTransform)
				return;
			const auto* target = *reinterpret_cast<const RE::BSShaderProperty* const*>(controller + kControllerTarget);
			if (const auto* material = target ? target->material : nullptr)
				Note(material);
		}
	}

	TexcoordRecords& Records() { return records; }

	void Hold(const RE::BSShaderMaterial* a_material) { Records().Hold(a_material, TexcoordsOf(*a_material)); }

	void Note(const RE::BSShaderMaterial* a_material) { Records().Publish(a_material, TexcoordsOf(*a_material)); }

	void SubscribeWriters()
	{
		SceneWriter::FollowCall(SWF_HOOK_FLOAT_CONTROLLER_UPDATE, &OnTransformController<0x14>, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_EFFECT_FLOAT_CONTROLLER_UPDATE, &OnTransformController<6>, SWF_PHASE_POST);
	}

	std::string Stats()
	{
		return fmt::format("texcoord reads behind both records {}, of a material not held {}", Records().TooNew(), Records().Missing());
	}
}
