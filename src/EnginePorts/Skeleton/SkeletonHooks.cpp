#include "EnginePorts/Skeleton/Skeleton.h"
#include "EnginePorts/Skeleton/SkeletonSites.h"
#include "RenderGraph/Fatal.h"
#include "Snapshot/EngineReads.h"

#include "Globals.h"

#include <array>
#include <cstring>

namespace RenderGraph::Engine::Skeleton
{
	namespace
	{
		void ClearTargetSite(ID3D11DeviceContext* a_context, ID3D11RenderTargetView* a_view, const FLOAT a_colour[4])
		{
			if (!Sites::TakeColourClear(a_view, a_colour))
				a_context->ClearRenderTargetView(a_view, a_colour);
		}

		void ClearDepthSite(ID3D11DeviceContext* a_context, ID3D11DepthStencilView* a_view, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
		{
			if (!Sites::TakeDepthClear(a_view, a_flags, a_depth, a_stencil))
				a_context->ClearDepthStencilView(a_view, a_flags, a_depth, a_stencil);
		}

		/** @brief Renderer::ClearColor (75465 / 77251). Its vtable call is a tail jump, so the whole function is detoured. */
		struct Renderer_ClearColor
		{
			static void thunk(RE::BSGraphics::Renderer* a_renderer)
			{
				if (a_renderer && CS_ENGINE_READ(ShadowState, globals::game::shadowState)) {
					// As the original reads it (AE 77450). kNONE is left to it.
					const auto index = static_cast<std::uint32_t>(CS_ENGINE_READ(ShadowState, globals::game::shadowState)->GetRuntimeData().renderTargets[0]);
					if (index < RE::RENDER_TARGET::kTOTAL) {
						auto* view = REX::W32::AsReal(a_renderer->GetRuntimeData().renderTargets[index].RTV);
						if (view && Sites::TakeColourClear(view, a_renderer->GetRendererData().clearColor))
							return;
					}
				}
				func(a_renderer);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Site
		{
			const char* name;
			REL::RelocationID function;
			std::size_t seOffset, aeOffset;
			std::array<std::uint8_t, 7> bytes;
			std::size_t length;  // 7 has a REX prefix, and the seventh byte becomes a NOP
			void* thunk;
		};

		constexpr std::array<std::uint8_t, 7> kClearTarget{ 0xFF, 0x90, 0x90, 0x01, 0x00, 0x00 };         // call [rax+0x190] ClearRenderTargetView
		constexpr std::array<std::uint8_t, 7> kClearDepth{ 0xFF, 0x90, 0xA8, 0x01, 0x00, 0x00 };          // call [rax+0x1a8] ClearDepthStencilView
		constexpr std::array<std::uint8_t, 7> kClearDepthR9{ 0x41, 0xFF, 0x91, 0xA8, 0x01, 0x00, 0x00 };  // call [r9+0x1a8] ClearDepthStencilView

		const std::array<Site, 7>& PatchSites()
		{
			static const std::array<Site, 7> sites{ {
				// Renderer::ApplyState (SE 75462, AE 77247).
				{ "ApplyState cube clear", REL::RelocationID(75462, 77247), 0x85, 0x85, kClearTarget, 6, reinterpret_cast<void*>(&ClearTargetSite) },
				{ "ApplyState target clear", REL::RelocationID(75462, 77247), 0xE1, 0xE1, kClearTarget, 6, reinterpret_cast<void*>(&ClearTargetSite) },
				{ "ApplyState depth clear", REL::RelocationID(75462, 77247), 0x184, 0x184, kClearDepth, 6, reinterpret_cast<void*>(&ClearDepthSite) },
				// BSGraphics::SetDirtyStates (SE 75580, AE 77386).
				{ "SetDirtyStates cube clear", REL::RelocationID(75580, 77386), 0x8F, 0x8F, kClearTarget, 6, reinterpret_cast<void*>(&ClearTargetSite) },
				{ "SetDirtyStates target clear", REL::RelocationID(75580, 77386), 0xF1, 0xF1, kClearTarget, 6, reinterpret_cast<void*>(&ClearTargetSite) },
				{ "SetDirtyStates depth clear", REL::RelocationID(75580, 77386), 0x1B5, 0x1BC, kClearDepth, 6, reinterpret_cast<void*>(&ClearDepthSite) },
				// Renderer::ClearDepthStencil (SE 75466, AE 77252).
				{ "ClearDepthStencil", REL::RelocationID(75466, 77252), 0x48, 0x48, kClearDepthR9, 7, reinterpret_cast<void*>(&ClearDepthSite) },
			} };
			return sites;
		}

		std::uintptr_t AddressOf(const Site& a_site) { return a_site.function.address() + (REL::Module::IsAE() ? a_site.aeOffset : a_site.seOffset); }

		/** @brief False if another plugin patched the site. */
		bool Matches(const Site& a_site)
		{
			return std::memcmp(reinterpret_cast<const void*>(AddressOf(a_site)), a_site.bytes.data(), a_site.length) == 0;
		}

		void Patch(const Site& a_site)
		{
			const auto address = AddressOf(a_site);
			// write_call writes six bytes and would refuse a seven-byte call at the boundary check. The bytes were already checked, so skip it and NOP the seventh.
			SKSE::GetTrampoline().write_call<6>(address, reinterpret_cast<std::uintptr_t>(a_site.thunk), a_site.length != 6);
			if (a_site.length == 7) {
				constexpr std::uint8_t nop = 0x90;
				REL::safe_write(address + 6, &nop, 1);
			}
		}
	}

	void Install()
	{
		// All are checked before the first patch. A site another plugin patched is fatal, since the engine has no path for its clears.
		const auto& sites = PatchSites();
		for (const auto& site : sites) {
			if (!Matches(site))
				RenderGraph::Fatal("engine skeleton", fmt::format("{} at 0x{:X} is not the expected call (another plugin may patch it)", site.name, AddressOf(site)));
		}
		for (const auto& site : sites)
			Patch(site);
		stl::detour_thunk<Renderer_ClearColor>(REL::RelocationID(75465, 77251));
		MarkInstalled();
		logger::info("[ORG] engine skeleton: {} engine call sites patched, Renderer::ClearColor {}", sites.size(),
			Renderer_ClearColor::func.address() ? "detoured" : "not detoured");
	}
}
