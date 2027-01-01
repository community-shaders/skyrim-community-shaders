// A plugin that goes on storing into the materials it gave: every store is seen after the run that made it, once, and a property is let go
// as soon as nothing else holds it.
#include "Check.h"
#include "SceneRenderer/Shading/FollowedWrites.h"

#include <memory>
#include <vector>

namespace
{
	using SceneRenderer::MaterialWrites::FollowedWrites;
	using SceneRenderer::MaterialWrites::ValuesSeen;

	/** @brief A property with its material's alpha and its own flags. */
	struct Property
	{
		std::uint64_t alpha = 100;
		std::uint64_t flags = 1;
	};
	using Held = std::shared_ptr<Property>;

	struct Run
	{
		std::vector<ValuesSeen> moved;
		std::size_t dropped = 0;
	};

	ValuesSeen Read(const Held& a_property)
	{
		return { a_property->alpha, a_property->flags };
	}

	Run Compare(FollowedWrites<Held>& a_followed)
	{
		Run run;
		a_followed.Compare([](const Held& a_property) { return a_property.use_count() == 1; }, &Read,
			[&](const Held&, const ValuesSeen& a_before, const ValuesSeen& a_now) {
				Require(a_before != a_now, "an unmoved property was reported");
				run.moved.push_back(a_now);
			},
			[&](Held a_property) {
				Require(a_property.use_count() == 1, "the list kept a dropped property");
				++run.dropped;
			});
		return run;
	}
}

int main()
{
	FollowedWrites<Held> followed;
	auto trail = std::make_shared<Property>();
	auto other = std::make_shared<Property>();

	// Given in the setter's hook, then stored into in the same run.
	followed.Follow(trail, Read(trail));
	followed.Follow(other, Read(other));
	trail->alpha = 80;
	auto run = Compare(followed);
	Require(run.moved.size() == 1 && run.moved[0].material == 80, "the store after the setter was missed");
	Require(Compare(followed).moved.empty(), "a run without a store reported one");

	// Later runs store with no setter.
	for (std::uint64_t alpha : { 60u, 40u, 20u, 0u }) {
		trail->alpha = alpha;
		run = Compare(followed);
		Require(run.moved.size() == 1 && run.moved[0].material == alpha, "a later run's store was missed");
	}
	other->flags = 3;
	run = Compare(followed);
	Require(run.moved.size() == 1 && run.moved[0].property == 3, "a property's own value was missed");

	// A second material for one property is not a second entry.
	followed.Follow(trail, Read(trail));
	Require(followed.Size() == 2, "a property was followed twice");

	// The game lets one go: it leaves, without a read, and the other stays.
	trail->alpha = 5;
	trail.reset();
	run = Compare(followed);
	Require(run.dropped == 1 && run.moved.empty() && followed.Size() == 1, "a property only the list held stayed");

	// Out of the world only the unused go: an object that stays loaded is followed on.
	const auto dropUnused = [&] {
		std::size_t dropped = 0;
		followed.DropUnused([](const Held& a_held) { return a_held.use_count() <= 1; }, [&](Held) { ++dropped; });
		return dropped;
	};
	Require(dropUnused() == 0 && followed.Size() == 1, "a property the game still holds was dropped");
	other.reset();
	Require(dropUnused() == 1 && followed.Size() == 0, "a property only the list held stayed out of the world");
}
