// First, because volk must precede every Vulkan header in the translation unit.
#include "SceneRenderer/Render/Internal.h"

#include "SceneRenderer/Api/VertexStreams.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Extensions/SceneResources.h"

#include <algorithm>

namespace SceneRenderer::Api
{
	std::shared_ptr<org::Buffer> SceneResourcesSetup::StructuredBuffer(std::uint32_t a_elements, std::uint32_t a_stride, const char* a_name, bool a_unorderedAccess) const
	{
		auto created = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, a_elements, a_stride, a_unorderedAccess);
		created->SetName(a_name);
		created->Materialize();
		(void)created->GetSRVInfo(0);
		return created;
	}

	void SceneResourcesSetup::Group(SceneBufferGroup a_group, Buffers a_buffers)
	{
		for (const auto& buffer : a_buffers)
			if (buffer)
				a_group.buffers.push_back(buffer);
		if (!a_group.buffers.empty())
			buffers.groups.push_back(std::move(a_group));
	}
}

namespace SceneRenderer::Extensions
{
	namespace
	{
		using Unit = Api::SceneBufferGroup::Unit;

		std::uint64_t UnitsNeeded(const Api::SceneBufferGroup& a_group, const SceneTables& a_tables)
		{
			switch (a_group.unit) {
			case Unit::FamilyRow:
				return TableFamilyRows(a_tables.families, a_group.family);
			case Unit::Object:
				return a_tables.objects.size();
			case Unit::StreamVertex:
				{
					std::uint64_t vertices = 0;
					for (const auto& row : a_tables.streamRows)
						if (row.object != Api::VertexStreamRow::kNoObject)
							vertices = std::max(vertices, std::uint64_t(row.first) + row.count);
					return vertices;
				}
			}
			return 0;
		}
	}

	SceneResourceStates SetUpSceneResources(rhi::Device a_device)
	{
		const auto registered = RegisteredSceneResources();
		SceneResourceStates states(registered.size());
		for (std::size_t i = 0; i < registered.size(); ++i) {
			Api::SceneResourcesSetup setup{ a_device, states[i].buffers };
			states[i].state = registered[i].setup(setup);
			if (!states[i].state)
				states[i].buffers = {};
		}
		return states;
	}

	void RegisterSceneResources(org::RenderGraph& a_graph, const SceneResourceStates& a_states)
	{
		for (const auto& entry : a_states)
			for (const auto& plain : entry.buffers.plain)
				Draws::RegisterPlain(a_graph, org::ResourceIdentifier(plain->GetName()), plain);
	}

	void RequireSceneResources(org::services::GrowableBufferSet::Build& a_build, const SceneTables& a_tables, const SceneResourceStates& a_states,
		const SceneResourceInputs& a_inputs)
	{
		auto& set = Draws::SceneBufferSet::Get();
		const auto registered = RegisteredSceneResources();
		for (std::size_t i = 0; i < a_states.size(); ++i) {
			const auto& entry = a_states[i];
			for (const auto& group : entry.buffers.groups) {
				const std::uint64_t units = std::max<std::uint64_t>(UnitsNeeded(group, a_tables), group.least);
				for (const auto& buffer : group.buffers)
					set.Require(a_build, buffer, units);
			}
			if (entry.state && registered[i].require)
				registered[i].require({ a_build, entry.state, std::span(a_inputs).subspan(registered[i].firstInput, registered[i].inputWords), static_cast<std::uint32_t>(a_tables.objects.size()) });
		}
	}

	void PostSceneResourceInputs(SceneResourceInputs& a_out)
	{
		a_out.fill(0);
		for (const auto& registered : RegisteredSceneResources())
			if (registered.postInputs)
				registered.postInputs(std::span(a_out).subspan(registered.firstInput, registered.inputWords));
	}

	std::span<const std::uint32_t> SceneResourceInputsOf(const SceneResourceInputs& a_inputs, Api::SceneResourcesId a_id)
	{
		const auto registered = RegisteredSceneResources();
		if (a_id.index >= registered.size())
			return {};
		return std::span(a_inputs).subspan(registered[a_id.index].firstInput, registered[a_id.index].inputWords);
	}

	void LatchSceneResources(const SceneResourceStates& a_states,
		void (*a_sink)(void*, const std::shared_ptr<org::Buffer>&, const std::shared_ptr<org::VersionedBuffer>&, std::size_t), void* a_context)
	{
		for (const auto& entry : a_states)
			for (const auto& latch : entry.buffers.latched)
				a_sink(a_context, latch.buffer, latch.versioned, latch.bytes);
	}

	void FitSceneResources(const org::services::NamedVersions& a_sealed, const SceneResourceStates& a_states, Draws::SceneFit& a_fit)
	{
		for (const auto& entry : a_states)
			for (const auto& group : entry.buffers.groups) {
				if (group.unit == Unit::FamilyRow && group.family.index >= kTableFamilySlots)
					continue;
				auto& least = group.unit == Unit::FamilyRow ? a_fit.familyRows[group.family.index] :
				              group.unit == Unit::Object    ? a_fit.objects :
				                                              a_fit.streamVertices;
				// A set sealed before any revision required a buffer names none of it, and then nothing fits.
				for (const auto& buffer : group.buffers)
					least = static_cast<std::uint32_t>(std::min<std::uint64_t>(least, Draws::NamedUnits(a_sealed, buffer)));
			}
	}

	void SealSceneResources(const org::services::NamedVersions& a_sealed, const SceneResourceStates& a_states)
	{
		const auto registered = RegisteredSceneResources();
		for (std::size_t i = 0; i < a_states.size(); ++i)
			if (a_states[i].state && registered[i].sealed)
				registered[i].sealed({ a_sealed, a_states[i].state });
	}

	const std::shared_ptr<void>& SceneResourcesStateOf(const Draws::SceneBuffers& a_scene, Api::SceneResourcesId a_id)
	{
		static const std::shared_ptr<void> kNone;
		return a_id.index < a_scene.sceneResources.size() ? a_scene.sceneResources[a_id.index].state : kNone;
	}
}
