#include "LegacyGraphicsCompatibility.h"

#include "Utils/VersionedRelocation.h"

namespace LegacyGraphicsCompatibility
{
	namespace
	{
		struct ShadowSceneNode_ctor
		{
			static RE::ShadowSceneNode* thunk(
				RE::ShadowSceneNode* a_this,
				std::uint32_t a_arg2,
				std::uint32_t a_arg3,
				std::uint32_t a_arg4,
				std::uint32_t a_arg5,
				std::uint32_t a_arg6,
				std::uint32_t a_arg7)
			{
				auto* result = func(a_this, a_arg2, a_arg3, a_arg4, a_arg5, a_arg6, a_arg7);
				if (result) {
					std::memset(reinterpret_cast<std::byte*>(result) + 0x2CC, 0, 0x18);
				}
				return result;
			}

			static inline REL::Relocation<decltype(thunk)> func;
		};

		void InstallShadowSceneNodeInitialization()
		{
			const auto constructor = REL::RelocationID(99686, 106320).address();
			const bool verified = REL::Module::IsSE() ?
			                          REL::verify_code(
										  constructor,
										  REL::make_pattern<"48 8B C4 48 89 48 08 57 41 54 41 55 41 56 41 57 48 83 EC 50">()) :
			                          REL::verify_code(
										  constructor,
										  REL::make_pattern<"48 8B C4 48 89 48 08 57 41 54 41 55 41 56 41 57 48 83 EC 60">());
			if (!verified) {
				logger::error("Legacy ShadowSceneNode constructor does not match the verified 1.5.97/1.6.1170 binary; initialization fix not installed");
				return;
			}

			ShadowSceneNode_ctor::func = constructor;
			stl::detour_thunk<ShadowSceneNode_ctor>(constructor);
			logger::info("Installed legacy ShadowSceneNode 1.7 tail initialization");
		}
	}

	bool IsLegacyVersion() noexcept
	{
		return !Util::VersionedRelocation::IsAtLeastAE1799();
	}

	void Install()
	{
		if (IsLegacyVersion())
			InstallShadowSceneNodeInitialization();
	}
}
