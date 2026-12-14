#include "LoadingActorMoveFix.h"

#include <atomic>

namespace
{
	/** @brief The reference whose 3D this thread's Load3D is building, or null. The slot is the same on SE and AE. */
	const RE::TESObjectREFR* LoadingReference()
	{
		constexpr std::size_t kLoadingReference = 0x5F8;
		const auto* tls = reinterpret_cast<const std::byte*>(RE::GetStaticTLSData());
		return *reinterpret_cast<const RE::TESObjectREFR* const*>(tls + kLoadingReference);
	}

	std::atomic<std::uint32_t> g_skipped{ 0 };
	constexpr std::uint32_t kLogged = 16;

	struct OnBodyMoved
	{
		static void thunk(RE::NiCollisionObject* a_body, std::uint32_t a_changed)
		{
			const auto* loading = LoadingReference();
			if (loading && loading->Is(RE::FormType::ActorCharacter) && a_body->sceneObject &&
				RE::TESObjectREFR::FindReferenceFor3D(a_body->sceneObject) == loading) {
				const auto count = g_skipped.fetch_add(1, std::memory_order_relaxed) + 1;
				if (count <= kLogged) {
					const auto& at = a_body->sceneObject->world.translate;
					logger::info("[Engine Fixes] Loading Actor Move: actor {:08X} kept in place while it loads; the body of '{}' is at ({:.0f}, {:.0f}, {:.0f}) ({} so far)",
						loading->GetFormID(), a_body->sceneObject->name.c_str(), at.x, at.y, at.z, count);
				}
				return;
			}
			func(a_body, a_changed);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void LoadingActorMoveFix::Install()
{
	if (REL::Module::IsVR()) {
		logger::info("[Engine Fixes] {} not applied: no verified VR addresses", GetName());
		return;
	}
	stl::detour_thunk<OnBodyMoved>(REL::RelocationID(19399, 19826));
}
