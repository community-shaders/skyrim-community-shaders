#pragma once

#include "SceneRenderer/Api/RootStates.h"
#include "SceneRenderer/Scene/Model/Records.h"

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <span>
#include <string>

namespace SceneRenderer
{
	struct SceneTables;
	namespace Extensions
	{
		class TableFamilies;
	}
}

namespace SceneRenderer::Api
{
	// The listed roots of one tables, valid while those tables are held. The producer fills rows, nodes and index, and Core the rest.
	// Empty before its family's first write.
	class RootListView
	{
	public:
		std::span<const FadeRootStatic> rows;
		std::span<const void* const> nodes;
		const ankerl::unordered_dense::map<const void*, std::uint32_t>* index = nullptr;
		std::span<const std::uint32_t> objectRoot;
		std::uint64_t contentEpoch = 0;

		std::size_t Size() const { return rows.size(); }
		std::uint32_t Find(const void* a_node) const
		{
			if (!index)
				return kNoFadeRoot;
			const auto it = index->find(a_node);
			return it != index->end() ? it->second : kNoFadeRoot;
		}
		bool Contains(const void* a_node) const { return index && index->contains(a_node); }
		std::uint32_t RootOf(std::uint32_t a_object) const { return a_object < objectRoot.size() ? objectRoot[a_object] : kNoFadeRoot; }
		const void* NodeOf(std::uint32_t a_root) const { return a_root < nodes.size() ? nodes[a_root] : nullptr; }
	};

}

namespace SceneRenderer::Extensions
{
	// Main thread, from the producer's early hooks, before InstallFeatures. InstallUpdateEntry requires them.
	void NoteRootStatesInstalled();
	bool RootStatesInstalled();

	// Any thread holding a_tables, never per object.
	Api::RootListView RootListOf(const SceneTables& a_tables);
	Api::RootListView RootListOf(const TableFamilies& a_families);
}
