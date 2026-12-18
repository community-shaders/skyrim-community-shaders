// Storage for an engine draw family's runs (DrawStorage.h).

#include "Features/DrawcallLimitFix/Core/Engine/Family/DrawStorage.h"

#include "Utils/Logging.h"

#include <atomic>
#include <bit>
#include <format>

namespace DCLF::Family
{
	std::shared_ptr<const DrawStorage> MakeDrawStorage(std::string_view a_client, std::size_t a_draws, std::size_t a_bytes, const DrawStorage* a_previous)
	{
		// Powers of two, so a scene whose draws increase little by little makes few of them.
		constexpr std::size_t kFewestDraws = 16, kFewestBytes = 4096;
		static std::atomic<std::uint64_t> serials{ 0 };
		auto storage = std::make_shared<DrawStorage>();
		storage->serial = serials.fetch_add(1, std::memory_order_relaxed) + 1;
		storage->draws = static_cast<std::uint32_t>(std::bit_ceil((std::max)({ a_draws, kFewestDraws, a_previous ? std::size_t{ a_previous->draws } : 0 })));
		storage->bytes = static_cast<std::uint32_t>(std::bit_ceil((std::max)({ a_bytes, kFewestBytes, a_previous ? std::size_t{ a_previous->bytes } : 0 })));
		storage->latch = std::make_shared<org::LatchBlock>(std::format("{}.latch", a_client), storage->bytes);
		storage->gate = ::RenderGraph::RunGate::Create(std::format("{}.gate", a_client), storage->draws);
		if (a_previous)
			logger::info("[DCLF] {}: a run has {} draws with {} bytes of constants; its storage grows from {} draws and {} bytes to {} and {}", a_client, a_draws, a_bytes,
				a_previous->draws, a_previous->bytes, storage->draws, storage->bytes);
		return storage;
	}
}
