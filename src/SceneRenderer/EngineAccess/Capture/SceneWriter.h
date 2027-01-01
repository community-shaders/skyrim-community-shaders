#pragma once

// DCLF's side of SceneWriterFramework, whose engine store hooks are shared with every plugin that embeds it. At kPostLoad every copy in the
// process elects one provider, which patches the engine and serves the events.

#include <swf/swf.h>

namespace SceneRenderer::SceneWriter
{
	/**
	 * @brief DCLF follows these writers by event alone: every family but the cell placement calls, which serve only a diagnostic. The switch
	 * child calls make native's switch catch-up (FrameView::CatchUpSwitch) and report the engine's.
	 */
	inline constexpr SWF_Caps kRequiredCaps = SWF_CAP_SWITCH_INDEX | SWF_CAP_FADE_RESET | SWF_CAP_STRUCTURE | SWF_CAP_SWITCH_STRUCTURAL |
	                                          SWF_CAP_FADE_CALLS | SWF_CAP_NODE_CALLS | SWF_CAP_PROPERTY_CALLS | SWF_CAP_GEOMETRY_CALLS |
	                                          SWF_CAP_MATERIAL_CALLS | SWF_CAP_ACTOR_CALLS | SWF_CAP_DECAL_CALLS | SWF_CAP_EFFECT_CALLS |
	                                          SWF_CAP_ALWAYS_RENDER | SWF_CAP_HIDDEN | SWF_CAP_MOVES | SWF_CAP_LOD_SEGMENT_CALLS |
	                                          SWF_CAP_TREE_LOD_CALLS | SWF_CAP_TREE_ANIM_CALLS | SWF_CAP_LOADED_3D |
	                                          SWF_CAP_SWITCH_CHILD_CALLS;

	/** @brief CS's kPostLoad, when DCLF will install. */
	void Elect();

	/** @brief CS's kPostPostLoad, after every plugin's election. Finds the provider another plugin elected when CS's copy did not. */
	void Connect();

	/** @brief The elected provider's, or null. */
	const SWF_Api* Api();

	/** @brief The provider's installed families, 0 without one. */
	SWF_Caps Caps();

	/** @brief Why DCLF cannot run on this provider, or empty. */
	std::string MissingReason();

	/** @brief False, logged, when the provider refuses. */
	bool Subscribe(std::uint32_t a_event, SWF_EventFn a_fn, std::uint32_t a_phases = SWF_PHASE_POST);

	/** @brief For a family in kRequiredCaps. Fatal when the provider refuses. */
	void Follow(std::uint32_t a_event, SWF_EventFn a_fn, std::uint32_t a_phases = SWF_PHASE_POST);
	/** @brief For an engine call hook's event. */
	inline void FollowCall(std::uint32_t a_hook, SWF_EventFn a_fn, std::uint32_t a_phases = SWF_PHASE_PRE | SWF_PHASE_POST)
	{
		Follow(SWF_EVENT_CALL(a_hook), a_fn, a_phases);
	}

	/** @brief One of SWF's patches another plugin rewrote after SWF installed it. */
	struct IntegrityChange
	{
		std::string family;
		std::string module;  // the module the new bytes lead into, empty for none
		std::uint32_t kind = 0;
		std::uint32_t offset = 0;  // from the image base
	};

	/** @brief At kDataLoaded, for the menu. Records the SWF patches rewritten since install. A no-op without a provider. */
	void CheckIntegrity();

	const std::vector<IntegrityChange>& IntegrityChanges();
	bool IntegrityChecked();

	/** @brief The provider's host and version, or why there is none. */
	std::string ProviderLine();

	std::string CapsLine();

	/** @brief For a family in kRequiredCaps. Fatal when the provider refuses. */
	void AddFilter(std::uint32_t a_filter, SWF_FilterFn a_fn);

	inline bool Has(SWF_Caps a_caps) { return (Caps() & a_caps) == a_caps; }

	inline const SWF_CallEvent& CallOf(const SWF_EventHeader* a_event) { return *reinterpret_cast<const SWF_CallEvent*>(a_event); }
	template <class T>
	T Arg(const SWF_EventHeader* a_event, std::uint32_t a_index)
	{
		const std::uint64_t word = CallOf(a_event).args[a_index];
		if constexpr (std::is_pointer_v<T>)
			return reinterpret_cast<T>(static_cast<std::uintptr_t>(word));
		else if constexpr (std::is_same_v<T, float>)
			return std::bit_cast<float>(static_cast<std::uint32_t>(word));
		else
			return static_cast<T>(word);
	}
	inline bool IsPre(const SWF_EventHeader* a_event) { return a_event->phase == SWF_PHASE_PRE; }
}
