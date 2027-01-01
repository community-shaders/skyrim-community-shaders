#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer::EffectDataShapes
{
	/**
	 * The shapes whose Lighting property has effect data (+0x68), which the engine draws again as a membrane. An engine effect stores
	 * the data on its target's properties, and so do plugins that tint an object, with no engine effect behind it.
	 *
	 * Whether a property has data is a field of its record (PropertyRecord::kEffectData), so an attach brings it and a writer's event
	 * changes it. A plugin's own store is inlined and no hook sees it, but the plugin asks the property first whether it accepts the data
	 * (AcceptsEffectData, as CommonLib's NiAVObject::TintScenegraph does). The property is noted there, and read again on the main thread,
	 * which has made the store by then.
	 *
	 * The scene lane publishes the shapes. The main thread reads the data itself from the live property, so a cleared tint is gone at once.
	 */

	struct List
	{
		std::vector<RE::NiPointer<RE::BSGeometry>> shapes;  // holder: DCLF.EffectDataShapes.List
		std::uint64_t version = 0;                          // tells this list from the ones before it

		List() = default;
		List(const List&) = delete;
		List& operator=(const List&) = delete;
		/** @brief Any thread: the references go to the engine lane. */
		~List();
	};

	/**
	 * @brief Any thread, inside AcceptsEffectData: a_property has no data and its caller may be about to store some. Lock-free. A caller
	 * on another thread than the main one can store after the main thread has looked: it has to report its store.
	 */
	void NoteAsked(RE::BSShaderProperty& a_property);

	/** @brief Scene lane. Null for none. */
	void Publish(std::shared_ptr<List> a_list);

	/** @brief Main thread, once a game update: reads the asked properties again. A shape of the list may have lost its data or left the scene. */
	std::shared_ptr<const List> Take();

	/** @brief Main thread: a shape of a_list has no data any more, though no writer said so. Its record is taken again, once a list. */
	void NoteCleared(const List& a_list, const RE::BSGeometry& a_shape);
}
