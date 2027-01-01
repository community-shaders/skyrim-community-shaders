// The coordinator component for dynamic shapes. It gives each a region of the positions buffer, and on each new snapshot of a parent updates
// the shapes' vertex streams in place instead of rewriting them. A parent is called a head here, since it nearly always is one.

#include "Features/DrawcallLimitFix/Features/Faces/FaceSnapshots.h"
#include "Features/DrawcallLimitFix/Features/Faces/Faces.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

#include <ORGModuleServices/Buffers/RangeAllocator.h>
#include <ankerl/unordered_dense.h>

#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::Faces
{
	namespace
	{
		constexpr std::uint32_t kNoFaceRegion = Api::VertexStreamRow::kNoFirst;

		struct FaceShapes
		{
			struct FaceRegion
			{
				std::uint32_t first = 0, count = 0;
			};
			ankerl::unordered_dense::map<const RE::BSGeometry*, FaceRegion> faceRegions;
			org::buffers::FreeRuns faceRegionFree;
			std::uint32_t faceRegionTop = 0;
			std::vector<const RE::BSGeometry*> released;  // lost a slot since the last walk's end, and may have another by the next one
		};

		std::uint32_t StreamRowOf(const SceneTables& a_tables, std::uint32_t a_slot)
		{
			return a_slot < a_tables.streamRow.size() ? a_tables.streamRow[a_slot] : kNoStreamRow;
		}

		std::shared_ptr<void> Make() { return std::make_shared<FaceShapes>(); }

		// Walk thread only.
		std::uint32_t FaceRegionOf(const Api::CoordinatorComponentContext& a_context, FaceShapes& a_state, const RE::BSGeometry* a_geometry, std::uint32_t a_vertexCount)
		{
			auto& region = a_state.faceRegions[a_geometry];
			if (region.count != a_vertexCount) {
				// Retire rather than free, since an installed publication's streams may still name it.
				if (region.count)
					a_context.RetireRange(region.first, region.count);
				region = { org::buffers::AllocateRange(a_state.faceRegionFree, a_state.faceRegionTop, a_vertexCount), a_vertexCount };
			}
			return region.first;
		}

		// Freed records' engine references are released on the main thread, through the retirement chain.
		void WalkBegun(const Api::CoordinatorComponentContext& a_context)
		{
			FaceSnapshots::Get().BeginWalk();
			std::vector<RE::NiRefObject*> released;
			FaceSnapshots::Get().TakeReleased(released);
			for (auto* object : released) {
				RE::NiPointer<RE::NiRefObject> reference(object);
				object->DecRefCount();  // the count TakeReleased handed over
				a_context.HandBack(std::move(reference));
			}
		}

		void Scheduling(const Api::CoordinatorComponentContext& a_context, Api::WalkScheduling& a_scheduling)
		{
			auto& tables = a_context.tables;
			FaceSnapshots::Get().TakeChanges([&](RE::BSGeometry* a_shape, FaceSnapshots::ShapeView* a_view) {
				// A full walk writes every shape again.
				if (a_scheduling.full)
					return;
				if (!a_view) {
					a_context.ScheduleWrite(a_shape);
					return;
				}
				const auto entry = a_context.TrackedWriteOf(a_shape);
				if (!entry.tracked)
					return;
				// Also one that is still drawn as it was before: the write that waits may hold more than positions.
				if (entry.streamWaiting) {
					a_context.ScheduleWrite(a_shape);
					return;
				}
				const std::uint32_t index = StreamRowOf(tables, entry.slot);
				if (index == kNoStreamRow)
					return;
				auto& stream = tables.streamRows[index];
				if (!a_view->positions || a_view->vertexCount != stream.count) {
					a_context.ScheduleWrite(a_shape);
					return;
				}
				stream.vertices = a_view->positions;
				stream.generation = a_view->generation;
				stream.owner = std::move(a_view->owner);
				++tables.streamStamp;
			});
		}

		void NoteReleased(FaceShapes& a_state, const RE::BSGeometry* a_geometry)
		{
			if (a_state.faceRegions.contains(a_geometry))
				a_state.released.push_back(a_geometry);
		}

		void SlotReleased(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			NoteReleased(a_context.State<FaceShapes>(), a_context.tables.objectGeometry[a_slot]);
		}

		void WalkEnded(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<FaceShapes>();
			for (const auto* geometry : state.released) {
				const auto it = state.faceRegions.find(geometry);
				if (it == state.faceRegions.end())
					continue;
				if (const auto entry = a_context.TrackedWriteOf(geometry); entry.tracked && StreamRowOf(a_context.tables, entry.slot) != kNoStreamRow)
					continue;
				a_context.RetireRange(it->second.first, it->second.count);
				state.faceRegions.erase(it);
			}
			state.released.clear();
		}

		void Reset(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<FaceShapes>();
			state.faceRegions.clear();
			state.faceRegionFree.clear();
			state.faceRegionTop = 0;
			state.released.clear();
		}

		void Forgot(const Api::CoordinatorComponentContext& a_context, const void* a_entry)
		{
			const auto* geometry = static_cast<const RE::BSGeometry*>(a_entry);
			FaceSnapshots::Get().Unlist(geometry);
			// Also one that had a region and never a slot.
			NoteReleased(a_context.State<FaceShapes>(), geometry);
		}

		void Recycled(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_first, std::uint32_t a_count)
		{
			auto& state = a_context.State<FaceShapes>();
			org::buffers::ReturnRange(state.faceRegionFree, state.faceRegionTop, a_first, a_count);
		}

		void Listed(const Api::CoordinatorComponentContext&, const Api::EntryWrite& a_write)
		{
			FaceSnapshots::Get().List(&a_write.geometry, a_write.source);
		}

		Api::CoordinatorComponent::Resolution Resolve(const Api::CoordinatorComponentContext& a_context, Api::EntryWrite& a_write)
		{
			using Resolution = Api::CoordinatorComponent::Resolution;
			FaceSnapshots::ShapeView face{};
			if (auto* head = a_write.source) {
				const auto& mirror = a_context.Mirror();
				face = FaceSnapshots::Get().Shape(&a_write.geometry, head, [&](std::vector<FaceSnapshots::ShapeInput>& a_out) {
					const auto* record = mirror.Node(head);
					if (!record)
						return;
					for (const void* child : record->children) {
						const auto* g = child ? mirror.Geometry(child) : nullptr;
						if (!g || !DynamicGeometryType(g->type))
							continue;
						auto* geometry = a_context.TrackedGeometry(child);
						if (!geometry)
							continue;
						a_out.push_back({ geometry, g->vertexCount });
					}
				});
			}
			a_write.region = face.positions ? FaceRegionOf(a_context, a_context.State<FaceShapes>(), &a_write.geometry, face.vertexCount) : kNoFaceRegion;
			a_write.positions = face.positions;
			a_write.vertexCount = face.vertexCount;
			a_write.generation = face.generation;
			a_write.owner = std::move(face.owner);
			if (face.positions)
				return Resolution::Ready;
			return face.waiting ? Resolution::Waiting : Resolution::Refused;
		}

		void Streamed(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot, Api::EntryWrite& a_write)
		{
			a_context.tables.SetStreamRow(a_slot, { .object = a_slot,
													  .first = a_write.region,
													  .count = a_write.vertexCount,
													  .generation = a_write.generation,
													  .vertices = a_write.positions,
													  .owner = a_write.owner });
		}
	}

	void RegisterShapes(Api::InstallContext& a_context)
	{
		a_context.RegisterCoordinatorComponent({ .name = "faces",
			.make = &Make,
			.slots = { .released = &SlotReleased },
			.walk = { .begun = &WalkBegun, .scheduling = &Scheduling, .ended = &WalkEnded },
			.retirement = { .reset = &Reset, .forgot = &Forgot, .recycled = &Recycled },
			.entryClass = { .follows = Api::EntryClass::DynamicShape, .listed = &Listed, .resolve = &Resolve, .streamed = &Streamed } });
	}
}
