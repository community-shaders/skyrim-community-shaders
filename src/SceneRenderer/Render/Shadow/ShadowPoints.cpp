#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowPoints.h"

#include "Features/DrawcallLimitFix/Core/Handoff/ShadowViews.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Settings/Toggles.h"

namespace DCLF
{
	/**
	 * @brief Whether DCLF draws this frame's shadow views. It is decided before the first shadow map clear,
	 * and the clears go into DCLF's shadow epoch only when this is true. Render thread.
	 */
	bool DrawsShadowViews()
	{
		return ShadowViews::Get().DclfDraws();
	}
}

namespace DCLF::Draws
{
	void ListShadowViews()
	{
		// Everything downstream identifies a shadow view by its index in this list.
		ShadowViews::Get().Rebuild();
	}

	void NoteShadowRevisionInputs()
	{
		// The shadow candidates are a scene revision input, because the main latch holds one cascade and one shadow volume.
		IndirectDraws::Get().NoteRevisionInputs();
	}
}
