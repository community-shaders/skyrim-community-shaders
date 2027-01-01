#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Scene/Model/Tables.h"

namespace SceneRenderer::Extensions
{
	namespace
	{
		// Written only by the early hooks.
		bool rootStatesInstalled = false;
	}

	void NoteRootStatesInstalled() { rootStatesInstalled = true; }
	bool RootStatesInstalled() { return rootStatesInstalled; }

	Api::RootListView RootListOf(const TableFamilies& a_families)
	{
		Api::RootListView view;
		const auto* family = a_families.Find(Api::RootStatesFamily());
		if (!family || !family->columns)
			return view;
		Api::ViewRootStates(family->columns.get(), view);
		view.objectRoot = family->objectRow;
		view.contentEpoch = family->ContentEpoch();
		return view;
	}

	Api::RootListView RootListOf(const SceneTables& a_tables)
	{
		return RootListOf(a_tables.families);
	}
}
