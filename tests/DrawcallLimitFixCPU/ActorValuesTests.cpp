#include "Check.h"
#include "Features/DrawcallLimitFix/Integrations/AdvancedSkin/ActorValues.h"

#include <map>

namespace
{
	using DCLF::Integrations::AdvancedSkin::ActorValues;
	using Value = ActorValues::Value;
}

int main()
{
	ActorValues values;
	const int first = 0, second = 0;
	std::map<ActorValues::Actor, Value> now{ { &first, { 1, 2, 3, 4 } }, { &second, {} } };
	std::map<std::uint32_t, Value> put;
	const auto update = [&] {
		put.clear();
		values.Update([&](ActorValues::Actor a_actor) { return now.at(a_actor); }, [&](std::uint32_t a_slot, const Value& a_value) { put[a_slot] = a_value; });
	};

	values.Set(0, &first);
	values.Set(1, &first);
	values.Set(5, &second);
	update();
	CHECK(put.size() == 3 && put[0] == now[&first] && put[1] == now[&first] && put[5] == now[&second]);
	update();
	CHECK(put.empty());

	// Only the slot that joined, then every slot of the actor that changed.
	values.Set(2, &first);
	values.Set(1, &first);
	update();
	CHECK(put.size() == 1 && put[2] == now[&first]);
	now[&first][0] = 0.5f;
	update();
	CHECK(put.size() == 3 && !put.contains(5));

	// A slot that leaves and comes back before an update needs the value again. One that moves takes the other actor's.
	values.Set(0, nullptr);
	values.Set(0, &first);
	values.Set(5, &first);
	now.erase(&second);
	update();
	CHECK(put.size() == 2 && put[0] == now[&first] && put[5] == now[&first]);

	values.Clear();
	now.clear();
	update();
	CHECK(put.empty());
	return 0;
}
