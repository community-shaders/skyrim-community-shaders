// A change reaches the scene pass as a record and a key on two queues. However a pass falls between the writer's two pushes, and the
// pushes between the pass's two drains, the key must be used with the record it names.

#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/EngineAccess/Capture/NumberHolds.h"
#include "SceneRenderer/EngineAccess/Capture/PushStack.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <semaphore>
#include <thread>
#include <vector>

namespace
{
	constexpr int kOld = 1, kNew = 2, kPushes = 2;

	struct Scene
	{
		SceneRenderer::PushStack<int> records, keys;
		int value = kOld;       // the pass's record of the object
		int classified = kOld;  // what its last classification read

		// a_between runs between the pass's two drains.
		template <class Between>
		void Pass(Between&& a_between)
		{
			std::vector<int> batch;
			std::size_t named = 0;
			int drains = 0;
			const auto drained = [&] {
				if (++drains == 1)
					a_between();
			};
			SceneRenderer::ChangeOrder::Drain(
				[&] {
					named = keys.Drain([](int) {});
					drained();
				},
				[&] {
					records.Drain([&](int a_value) { batch.push_back(a_value); });
					drained();
				});
			for (const int record : batch)
				value = record;
			if (named)
				classified = value;
		}
	};

	// a_before of the writer's pushes are made before a pass, a_between between its drains, and the rest after it.
	bool Classified(int a_before, int a_between)
	{
		Scene scene;
		std::counting_semaphore<kPushes> allowed{ 0 }, made{ 0 };
		const auto step = [&](SceneRenderer::PushStack<int>& a_queue, int a_value) {
			allowed.acquire();
			a_queue.Push(a_value);
			made.release();
		};
		std::thread writer([&] { SceneRenderer::ChangeOrder::Push([&] { step(scene.records, kNew); }, [&] { step(scene.keys, 0); }); });
		const auto let = [&](int a_pushes) {
			for (int i = 0; i < a_pushes; ++i) {
				allowed.release();
				made.acquire();
			}
		};
		let(a_before);
		scene.Pass([&] { let(a_between); });
		let(kPushes - a_before - a_between);
		scene.Pass([] {});
		writer.join();
		return scene.classified == kNew;
	}

	// A texture's load is stored and reported after a capture read the texture without it. The capture may reach the pass first, with
	// the report, or one pass after it.
	bool LateValueReaches(int a_capturePass)
	{
		constexpr std::uint64_t kCapture = 5, kLoad = 6;
		SceneRenderer::ChangeOrder::LateValues<int> loads;
		int held = 0;
		for (int pass = 0; pass <= a_capturePass; ++pass) {
			if (pass == a_capturePass)
				held = kOld;
			if (pass == 0)
				loads.Add(kNew, kLoad);
			// The capture's number holds the floor down until it is pushed.
			loads.Apply(pass < a_capturePass ? kCapture : kLoad + 1, [&](int a_view) {
				if (held)
					held = a_view;
			});
		}
		bool kept = false;
		loads.Apply(kLoad + 1, [&](int) { kept = true; });
		return held == kNew && !kept;
	}

	// One writer has read a field when a second one writes it and pushes. The newer value has the higher number, and until the first
	// one's push its number is open.
	bool NewerValueHasHigherNumber()
	{
		struct Tag;
		using Numbers = SceneRenderer::NumberHolds<Tag>;
		struct Hold
		{
			Hold() { Numbers::Open(); }
			~Hold() { Numbers::Close(); }
		};
		int field = kOld;
		std::uint64_t number = 0, floorBetween = 0;
		int kept = 0;
		const auto write = [&](auto&& a_afterRead) {
			std::uint64_t mine = 0;
			SceneRenderer::ChangeOrder::PushNumbered<Hold>(&Numbers::Next, [&] {
					const int read = field;
					a_afterRead();
					return read; }, [&](int a_value, std::uint64_t a_number) {
					mine = a_number;
					if (a_number > number) {
						number = a_number;
						kept = a_value;
					} });
			return mine;
		};
		const auto first = write([&] {
			std::thread([&] {
				field = kNew;
				write([] {});
			}).join();
			floorBetween = Numbers::Floor();
		});
		return kept == kNew && floorBetween <= first && Numbers::Floor() > number;
	}
}

int main()
{
	int failed = 0;
	for (int before = 0; before <= kPushes; ++before)
		for (int between = 0; before + between <= kPushes; ++between)
			if (!Classified(before, between)) {
				++failed;
				std::fprintf(stderr, "ChangeOrderTests: %d pushes before a pass and %d between its drains: the object kept its old values\n", before, between);
			}
	for (int pass = 0; pass < 3; ++pass)
		if (!LateValueReaches(pass)) {
			++failed;
			std::fprintf(stderr, "ChangeOrderTests: a capture taken %d passes after its texture's load did not get the view, or the load was kept\n", pass);
		}
	if (!NewerValueHasHigherNumber()) {
		++failed;
		std::fprintf(stderr, "ChangeOrderTests: an older value got the higher number, or its number was not held until its push\n");
	}
	if (failed)
		return EXIT_FAILURE;
	std::printf("ChangeOrderTests: every order of two pushes and two drains, captures after their texture's load, and two writers of a field: passed\n");
}
