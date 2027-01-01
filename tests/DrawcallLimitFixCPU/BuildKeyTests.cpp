// When a stage's key asks for a build: for passes a frame wants and no build has, at the first key and at a load. Never only to leave
// passes out in play.
#include "Check.h"
#include "RenderGraph/BuildKey.h"

using namespace FrameAnchors::detail;

namespace
{
	struct Desc
	{
		std::array<std::uint64_t, 4> passRows{};
	};
	using Key = BuildKeyOf<Desc>;
	using DescPtr = std::shared_ptr<const Desc>;

	DescPtr Client(std::uint64_t a_rows)
	{
		return std::make_shared<const Desc>(Desc{ { a_rows, 0, 0, 0 } });
	}

	Key Of(std::vector<std::pair<DescPtr, std::uint64_t>> a_clients)
	{
		Key key;
		key.all = false;
		for (auto& [desc, rows] : a_clients)
			key.clients.push_back({ desc, rows != 0, { rows, 0, 0, 0 } });
		return key;
	}
}

int main()
{
	const auto world = Client(0b0011), shot = Client(0b1100);
	const std::vector<DescPtr> clients{ world, shot };
	const auto has = [](const DescPtr&) { return true; };
	const auto lacksShot = [&](const DescPtr& a_client) { return a_client != shot; };

	// A client registered after the key was made. Its build has it whole, and no frame wants its passes.
	const Key before = Of({ { world, 0b0011 } });
	const Key unused = Of({ { world, 0b0011 }, { shot, 0 } });
	Require(AskForKey(&before, &before, unused, clients, has, false, false) == KeyAsk::None, "a build in play only leaves passes out");
	Require(AskForKey(&before, &unused, unused, clients, has, false, false) == KeyAsk::None, "a build in play only leaves passes out, later");
	Require(AskForKey(&before, &unused, unused, clients, has, false, true) == KeyAsk::Load, "a load does not drop the unused passes");

	// The build has the passes, so wanting them again asks for nothing, whatever the next key leaves out.
	const Key all = Of({ { world, 0b0011 }, { shot, 0b1100 } });
	Require(AskForKey(&before, &unused, all, clients, has, false, false) == KeyAsk::None, "a build for passes the graph has");

	// The newest build lacks the client. Its own build is on its way and may have taken a key that leaves the passes out.
	Require(AskForKey(&before, &before, all, clients, lacksShot, false, false) == KeyAsk::None, "a second build beside the client's own");
	Require(AskForKey(&before, &unused, all, clients, lacksShot, false, false) == KeyAsk::Wanted, "wanted passes wait for a later build");
	Require(AskForKey(&before, &all, all, clients, lacksShot, false, false) == KeyAsk::None, "the same passes are asked for twice");

	// A pass that the build left out is asked for at once, and once.
	Require(AskForKey(&unused, &unused, all, clients, has, false, false) == KeyAsk::Wanted, "a wanted pass gets no build");
	Require(AskForKey(&unused, &all, all, clients, has, true, false) == KeyAsk::None, "a pass in flight is asked for again");
	Require(AskForKey(&unused, &unused, all, clients, has, true, false) == KeyAsk::Wanted, "a build in flight without the pass is enough");

	// The first key leaves passes out in play too, once.
	const Key whole;
	Require(AskForKey<Desc>(nullptr, nullptr, unused, clients, has, false, false) == KeyAsk::FirstKey, "no first key");
	Require(AskForKey(&whole, &whole, unused, clients, has, false, false) == KeyAsk::FirstKey, "no first key after a whole build");
	Require(AskForKey(&whole, &unused, unused, clients, has, true, false) == KeyAsk::None, "the first key is asked for twice");
	Require(AskForKey(&whole, &whole, all, clients, has, false, false) == KeyAsk::None, "a first key that leaves nothing out");
}
