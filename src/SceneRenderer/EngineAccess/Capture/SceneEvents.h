#pragma once

// Pushed by the hooked engine writers on any thread, drained by the coordinator's scene passes and the mirror.

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Scene/SceneWake.h"

namespace SceneRenderer::Scene
{
	/** @brief Main thread, PostPostLoad. */
	void InstallSceneEvents();
	/** @brief Detours the hair visibility function (SE 24220, AE 24724) after every plugin's kDataLoaded hooks. Main thread, at kDataLoaded. */
	void InstallHairVisibility();

	// What a push does:
	// - Push...Update: a record's new values. What reads the changed fields follows it.
	// - Push...Change: a value that no record field holds. The entries that name the object are classified again.
	// - PushNodeStructure: the subtree must be walked again.
	// - PushMove: carries no record.

	/**
	 * @brief Captured after the write on the writer's thread, and applied in order with the attaches and detaches. A writer only names its
	 * fields: the entries that read one that differs from the mirror are classified again (Coordinator::FollowRecordChanges).
	 */
	inline void PushNodeUpdate(const RE::NiAVObject* a_node, std::uint32_t a_fields)
	{
		if (a_node)
			SceneTracker::Get().PushWritten(a_node, [&] { return SceneCapture::Update{ a_fields, SceneCapture::CaptureNodeFields(*a_node, a_fields) }; });
	}

	inline void PushPropertyUpdate(const RE::BSShaderProperty* a_property, std::uint32_t a_fields)
	{
		if (a_property)
			SceneTracker::Get().PushWritten(a_property, [&] { return SceneCapture::CapturePropertyFields(*a_property, a_fields); });
	}

	inline void PushAlphaUpdate(const RE::NiAlphaProperty* a_alpha, std::uint32_t a_fields)
	{
		if (a_alpha)
			SceneTracker::Get().PushWritten(a_alpha, [&] { return SceneCapture::Update{ a_fields, SceneCapture::CaptureAlpha(*a_alpha) }; });
	}

	inline void PushGeometryUpdate(const RE::BSGeometry* a_geometry, std::uint32_t a_fields)
	{
		if (a_geometry)
			SceneTracker::Get().PushWritten(a_geometry,
				[&] { return SceneCapture::Update{ a_fields, SceneCapture::CaptureGeometry(*a_geometry, (a_fields & SceneCapture::GeometryRecord::kRenderer) != 0) }; });
	}

	/**
	 * @brief For a swapped property or alpha, applied as a capture. Only in the world: outside it the pins could hold an object no owner
	 * references yet, such as the projectile pool's master clone at refcount 0, and releasing it would free it.
	 */
	inline void PushLeafUpdate(const RE::BSGeometry& a_geometry)
	{
		// Out of the world too: a geometry that waits for its attach has a capture from its load.
		LoadedCapture::NoteWrite(&a_geometry);
		LoadedCapture::NoteWrite(a_geometry.GetGeometryRuntimeData().shaderProperty.get());
		if (!SceneCapture::InWorld(&a_geometry))
			return;
		using G = SceneCapture::GeometryRecord;
		SceneCapture::HoldSequence("a geometry's capture", &a_geometry, [&] {
			const auto sequence = SceneCapture::NextSequence();
			SceneCapture::Update update{ G::kProperty | G::kAlpha | G::kLayer, SceneCapture::CaptureGeometry(a_geometry, false) };
			auto leaf = std::make_shared<SceneCapture::Records>();
			std::vector<RE::NiPointer<RE::NiRefObject>> pins;
			SceneCapture::CaptureLeaf(a_geometry, *leaf, &pins);
			leaf->sequence = sequence;
			update.leaf = std::move(leaf);
			update.sequence = sequence;
			SceneTracker::Get().PushUpdate(std::move(update), std::move(pins));
		});
	}

	constexpr std::uint32_t kFadeStatics = SceneCapture::NodeRecord::kFadeNear | SceneCapture::NodeRecord::kFadeFar |
	                                       SceneCapture::NodeRecord::kFade109 | SceneCapture::NodeRecord::kFadeType;
	constexpr std::uint32_t kFadeState = SceneCapture::NodeRecord::kFadeCurrent | SceneCapture::NodeRecord::kFadeLevel | SceneCapture::NodeRecord::kFadeDoor;

	inline float CurrentFade(RE::BSFadeNode* a_node)
	{
		return a_node->GetRuntimeData().currentFade;
	}

	/** @brief Property events are only keys. Node events hold a reference, because the drain walks the node's subtree and ancestors. */
	inline RenderGraph::Frame::EventQueue<const void*> propertyEvents{ &WakeScenePropertyEvent };
	// No wake: Havok writes movers' transforms every frame.
	inline RenderGraph::Frame::EventQueue<RE::NiPointer<RE::NiAVObject>> nodeEvents;

	/** @brief Has the entries that name it classified again even when no record field shows the change. */
	inline void PushPropertyChange(const RE::BSShaderProperty* a_property, std::uint32_t a_fields)
	{
		if (a_property)
			ChangeOrder::Push([&] { PushPropertyUpdate(a_property, a_fields); }, [&] { propertyEvents.Push(a_property); });
	}

	inline void PushAlphaChange(const RE::NiAlphaProperty* a_alpha, std::uint32_t a_fields)
	{
		if (a_alpha)
			ChangeOrder::Push([&] { PushAlphaUpdate(a_alpha, a_fields); }, [&] { propertyEvents.Push(a_alpha); });
	}

	inline void PushNodeStructure(RE::NiAVObject* a_node)
	{
		if (a_node)
			nodeEvents.Push(RE::NiPointer<RE::NiAVObject>(a_node));
	}

	// Lighting properties whose LOD fades (+0x100, +0x104) changed. GetRenderPasses writes them whenever a view registers the object, possibly
	// after the patch was sampled. Per frame, so no wake.
	inline RenderGraph::Frame::EventQueue<const void*> lodFadeEvents;

	inline void DrainLodFadeEvents(std::vector<const void*>& a_out)
	{
		lodFadeEvents.Drain([&](const void* a_key) { a_out.push_back(a_key); });
	}

	// Shared colours that external emittance points at, from the cell's emittance update and Sky::SetColor (AE 26238). Per frame, so no wake.
	inline RenderGraph::Frame::EventQueue<const void*> emittanceEvents;

	inline void DrainEmittanceEvents(std::vector<const void*>& a_out)
	{
		emittanceEvents.Drain([&](const void* a_key) { a_out.push_back(a_key); });
	}

	inline void DrainPropertyEvents(std::vector<const void*>& a_out)
	{
		propertyEvents.Drain([&](const void* a_key) { a_out.push_back(a_key); });
	}

	inline void DrainNodeEvents(std::vector<RE::NiPointer<RE::NiAVObject>>& a_out)
	{
		nodeEvents.Drain([&](RE::NiPointer<RE::NiAVObject>&& a_node) { a_out.push_back(std::move(a_node)); });
	}

	// A reference whose 3D an update pass moved, or a category node with such a subtree. Movers are placed every frame regardless: the keys
	// name the still roots the plan lists. The writers are the animation
	// paths, Update3DPosition, the cells' update passes, Projectile::Update3D and features' reserved ones. Thousands a frame, so no wake.
	inline RenderGraph::Frame::EventQueue<const void*> moveEvents;
	/** @brief On the storing thread after the store. One update carries the mirror's bit and the event, so both land in the same batch. */
	void PushHiddenUpdate(const void* a_object);

	inline void PushMove(const void* a_key)
	{
		if (a_key)
			moveEvents.Push(a_key);
	}

	/**
	 * @brief Any thread. NiSwitchNode::index (+0x12C) has no setter. Outside construction its only stores (AE 1.6.1170) are BSTreeManager's
	 * LOD selection, the local map's, and harvesting, which go through SWF_EVENT_SWITCH_INDEX. AttachChild, DetachChild and SetAt leave the
	 * selected child stale without a store and raise SWF_EVENT_SWITCH_STRUCTURAL. SceneMirror::TakeSwitchesSelected tells which of them
	 * changed the selection.
	 */
	inline void PushSwitch(const RE::NiAVObject* a_switch)
	{
		if (a_switch)
			PushNodeUpdate(a_switch, SceneCapture::NodeRecord::kSwitch);
	}
}
