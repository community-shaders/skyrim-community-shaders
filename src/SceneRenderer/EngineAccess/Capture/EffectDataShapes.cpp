#include "SceneRenderer/EngineAccess/Capture/EffectDataShapes.h"

#include "SceneRenderer/EngineAccess/Capture/PushStack.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"

#include <ORGModuleServices/Async/PublishedValue.h>

#include <algorithm>
#include <atomic>
#include <utility>

namespace SceneRenderer::EffectDataShapes
{
	namespace
	{
		struct Asked
		{
			RE::NiPointer<RE::BSShaderProperty> property;  // holder: DCLF.EffectDataShapes.Asked
		};

		PushStack<Asked>& AskedStack()
		{
			static PushStack<Asked> stack;
			return stack;
		}
		std::atomic<std::uint32_t> askedCount{ 0 };

		org::async::PublishedValue<const List>& Newest()
		{
			// Lives as long as the process: at its end nothing may release engine objects.
			static auto* newest = new org::async::PublishedValue<const List>();
			return *newest;
		}

		/** @brief Main thread. A property that has data by now goes to the scene's records. */
		void DrainAsked()
		{
			AskedStack().Drain([&](Asked&& a_asked) {
				askedCount.fetch_sub(1, std::memory_order_relaxed);
				const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_asked.property.get());
				if (lighting && lighting->effectData)
					Scene::PushPropertyUpdate(lighting, SceneCapture::PropertyRecord::kEffectData);
				Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(a_asked.property)));
			});
		}
	}

	List::~List()
	{
		std::vector<RE::NiPointer<RE::NiRefObject>> references;
		references.reserve(shapes.size());
		for (auto& shape : shapes)
			references.emplace_back(std::move(shape));
		Snapshot::Retire::ReleaseAll(std::move(references));
	}

	void NoteAsked(RE::BSShaderProperty& a_property)
	{
		// One nothing holds yet is still being made: a reference let go again would free it.
		if (!a_property.GetRefCount())
			return;
		askedCount.fetch_add(1, std::memory_order_relaxed);
		AskedStack().Push({ RE::NiPointer<RE::BSShaderProperty>(&a_property) });
	}

	void Publish(std::shared_ptr<List> a_list)
	{
		static std::uint64_t version = 0;
		if (a_list)
			a_list->version = ++version;
		Newest().Publish(std::move(a_list));
	}

	std::shared_ptr<const List> Take()
	{
		if (!AskedStack().Empty())
			DrainAsked();
		return Newest().Load();
	}

	void NoteCleared(const List& a_list, const RE::BSGeometry& a_shape)
	{
		// The list without the shape comes some updates later, and never when the shape's property was swapped with no report.
		static std::uint64_t version = 0;
		static std::vector<const void*> noted;
		if (std::exchange(version, a_list.version) != a_list.version)
			noted.clear();
		if (std::ranges::find(noted, &a_shape) != noted.end())
			return;
		noted.push_back(&a_shape);
		Scene::PushPropertyUpdate(a_shape.GetGeometryRuntimeData().shaderProperty.get(), SceneCapture::PropertyRecord::kEffectData);
	}

	namespace
	{
		namespace H = ::Snapshot::Holders;
		[[maybe_unused]] const bool g_askedRow = H::Register({ .name = "DCLF.EffectDataShapes.Asked", .bound = H::Bound::World, .side = H::Side::Game, .count = [] { return H::Count{ .items = askedCount.load(std::memory_order_relaxed) }; }, .holds = "a property whose caller may be storing effect data", .end = &DrainAsked, .endSide = H::Side::Game });
		[[maybe_unused]] const bool g_outOfWorldDrain = H::AddOutOfWorldDrain(H::Side::Game, [] {
			DrainAsked();
			Newest().Collect();
		});
		[[maybe_unused]] const bool g_listRow = H::Register({ .name = "DCLF.EffectDataShapes.List", .bound = H::Bound::World, .side = H::Side::Any, .count = [] {
				const auto list = Newest().Read();
				return H::Count{ .items = list ? list->shapes.size() : 0 }; }, .holds = "a shape whose property has effect data", .end = [] { Publish(nullptr); }, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
	}
}
