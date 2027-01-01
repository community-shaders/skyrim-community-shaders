#include "LoadingActorMoveFix.h"

#include <atomic>

namespace
{
	/** @brief In the thread's static TLS. Install checks it against the engine. */
	constexpr std::size_t kLoadingReference = 0x5F8;

	/** @brief The reference whose 3D this thread's TESObjectREFR::Load3D is building, or null. */
	const RE::TESObjectREFR* LoadingReference()
	{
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

EngineFix::Result LoadingActorMoveFix::Install()
{
	// In a function that asks for a reference's 3D while it loads: mov eax, 5F8h; cmp rdi, [rax+rcx], with the TLS block in rcx.
	constexpr auto slotRead = REL::make_pattern<"B8 F8 05 00 00 48 3B 3C 08">();
	static_assert(kLoadingReference == 0x5F8);
	if (!REL::verify_code(REL::RelocationID(19328, 19755).address() + 0x24, slotRead))
		return Refuse("the engine does not keep the loading reference where the fix reads it");
	stl::detour_thunk<OnBodyMoved>(REL::RelocationID(19399, 19826));
	return Detoured<OnBodyMoved>() ? Result::Applied : Refuse("the moved-body callback could not be hooked");
}
