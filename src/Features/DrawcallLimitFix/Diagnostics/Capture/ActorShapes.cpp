#include "ActorShapes.h"

#include "EnginePorts/Textures/EngineTextures.h"
#include "EnginePorts/Textures/SideTextures.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Snapshot/EngineReads.h"
#include "TextureStreaming/Streamer.h"

#include <algorithm>
#include <string_view>

namespace ActorShapes
{
	namespace
	{
		namespace Engine = RenderGraph::Engine;

		std::string Clean(const char* a_text)
		{
			std::string text = a_text ? a_text : "";
			std::ranges::replace(text, '\t', ' ');
			return text;
		}

		/** @brief A material texture: its file, and what CS has of it. */
		std::string TextureText(const RE::NiSourceTexture* a_texture)
		{
			if (!a_texture)
				return "none";
			auto text = fmt::format("'{}'", Clean(a_texture->name.c_str()));
			auto* const renderer = a_texture->rendererTexture;
			auto* const view = renderer ? REX::W32::AsReal(renderer->resourceView) : nullptr;
			if (!view)
				return text + " not loaded";
			if (TextureStreaming::IdOf(view))
				return text + (TextureStreaming::BaseReady(view) ? " streamed" : " streamed, not loaded yet");
			if (Engine::Textures::Find(view))
				return text;
			if (Engine::Tripwire::IsHandle(view))
				return text + " another engine view";
			return text + (Engine::SideTextures::Current(view) ? " another plugin's, copied" : " another plugin's, NOT COPIED");
		}

		/** @brief The nodes of a_shape's chain that hide it, up to a_root, or "-". */
		std::string HiddenBy(const RE::NiAVObject& a_shape, const RE::NiAVObject& a_root)
		{
			std::string hidden;
			for (const auto* at = &a_shape; at; at = at->parent) {  // lifetime-ok: the game thread, below a root its actor holds
				if (at->GetAppCulled())
					hidden += fmt::format("{}'{}'", hidden.empty() ? "" : ", ", Clean(at->name.c_str()));
				if (at == &a_root)
					break;
			}
			return hidden.empty() ? "-" : hidden;
		}

		void AddActor(std::string& a_out, RE::Actor& a_actor, RE::NiAVObject* a_root, const char* a_which)
		{
			if (!a_root)
				return;
			RE::BSVisit::TraverseScenegraphGeometries(a_root, [&](RE::BSGeometry* a_shape) {
				const auto& data = a_shape->GetGeometryRuntimeData();
				auto* const property = data.shaderProperty.get();
				auto* const lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(property);
				const auto* const material = lighting ? static_cast<const RE::BSLightingShaderMaterialBase*>(lighting->material) : nullptr;  // lifetime-ok: the live property holds it, on the game thread
				const auto* const alpha = data.alphaProperty.get();
				a_out += fmt::format("{:08X}\t{}\t{:#x}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", a_actor.GetFormID(), a_which, reinterpret_cast<std::uintptr_t>(a_shape),
					Clean(a_shape->name.c_str()), a_shape->parent ? Clean(a_shape->parent->name.c_str()) : "", static_cast<std::uint32_t>(a_shape->GetType().underlying()),  // lifetime-ok: as above
					HiddenBy(*a_shape, *a_root), property && property->GetRTTI() ? property->GetRTTI()->GetName() : "none", material ? static_cast<int>(material->GetFeature()) : -1,
					lighting ? lighting->alpha : -1.0f, alpha ? fmt::format("{:#x}/{}", alpha->alphaFlags, alpha->alphaThreshold) : std::string("-"),
					material ? TextureText(material->diffuseTexture.get()) : "-", material ? TextureText(material->normalTexture.get()) : "-");
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}
	}

	std::string Text()
	{
		std::string text = "actor\t3D\tshape\tname\tparent\ttype\thidden by\tshader\tfeature\talpha\talpha flags/threshold\tdiffuse\tnormal\n";
		if (auto* const player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton())) {
			auto* const third = player->Get3D(false);
			auto* const first = player->Get3D(true);
			AddActor(text, *player, third, "third person");
			if (first != third)
				AddActor(text, *player, first, "first person");
		}
		if (auto* const lists = CS_ENGINE_READ(Data, RE::ProcessLists::GetSingleton()))
			for (auto& handle : lists->highActorHandles)
				if (const auto actor = handle.get(); actor && !actor->IsPlayerRef())
					AddActor(text, *actor, actor->Get3D(), "loaded");
		return text;
	}
}
