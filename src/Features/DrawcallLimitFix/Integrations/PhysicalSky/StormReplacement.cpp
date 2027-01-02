// The component is the scene lane's. Without an active storm it does nothing per object.

#include "Features/DrawcallLimitFix/Integrations/PhysicalSky/StormReplacement.h"

#include "Features/PhysicalSky.h"
#include "Globals.h"
#include "RenderGraph/Async/EventQueue.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/HeldEntries.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <memory>
#include <span>
#include <utility>

namespace DCLF::Integrations::PhysicalSky::StormReplacement
{
	namespace
	{
		using Replacement = CloudStormManager::Replacement;

		// Its keys say only that the replacement changed. No wake: the frame's own pass takes them.
		RenderGraph::Frame::EventQueue<const void*> changes;
		Api::EngineChannelId channel;

		struct State
		{
			std::shared_ptr<const Replacement> replacement;  // null without a storm
			Extensions::HeldEntries heldOut;
			bool logged = false;  // the log's last line says that objects are held out
		};

		std::shared_ptr<void> MakeState() { return std::make_shared<State>(); }

		bool Replaces(const Replacement& a_replacement, const SceneMirror& a_mirror, const void* a_geometry)
		{
			for (const auto* node = a_mirror.Node(a_geometry); node; node = node->parent ? a_mirror.Node(node->parent) : nullptr)  // lifetime-ok: the mirror's records, by key
				if (a_replacement.NamesReference(node->formID) || a_replacement.NamesNode(node->name))
					return true;
			if (a_replacement.textures.empty())
				return false;
			const auto* property = SceneCapture::LeafView::Port(a_mirror.Leaf(a_geometry).property);
			return property && !property->sourcePath.empty() && a_replacement.NamesTexture(property->sourcePath.c_str());
		}

		void Left(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			a_context.State<State>().heldOut.Release(a_context, a_slot);
		}

		void Judge(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& state = a_context.State<State>();
			if (!state.replacement && !state.heldOut.Count())
				return;
			// A layer is held out with its base geometry's entry.
			const void* geometry = state.replacement && !a_context.LayerSlot(a_slot) ? a_context.ObjectGeometry(a_slot) : nullptr;
			if (geometry && Replaces(*state.replacement, a_context.Mirror(), geometry))
				state.heldOut.Hold(a_context, a_slot, geometry);
			else
				state.heldOut.Release(a_context, a_slot);
		}

		/** @brief Another replacement, or none: every resident is judged again, once. Objects that come later are judged as they do. */
		void TakeChanges(const Api::CoordinatorComponentContext& a_context, Api::EngineChannelId a_channel, std::span<const void* const> a_keys)
		{
			if (a_channel != channel || a_keys.empty())
				return;
			auto& state = a_context.State<State>();
			auto now = globals::features::physicalSky.skyReplacement.Load();
			if (now == state.replacement)
				return;
			state.replacement = std::move(now);
			const auto& resident = a_context.tables.residentSlot;
			for (std::uint32_t slot = 0; slot < resident.size(); ++slot)
				if (resident[slot])
					Judge(a_context, slot);
		}

		/** @brief An LOD gate or a particle light that let go of an object dropped its veto: the hold goes back. */
		void Settle(const Api::CoordinatorComponentContext& a_context, bool)
		{
			a_context.State<State>().heldOut.Settle(a_context);
		}

		void Published(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<State>();
			const bool any = state.heldOut.Count() != 0;
			if (std::exchange(state.logged, any) == any)
				return;
			if (any)
				logger::info("[DCLF] Physical Sky's storms replace {} objects, which are not drawn", state.heldOut.Count());
			else
				logger::info("[DCLF] Physical Sky's storms replace no object any more");
		}

		void Reset(const Api::CoordinatorComponentContext& a_context)
		{
			a_context.State<State>().heldOut.Clear(a_context);
		}

		std::size_t Drain(Api::KeySink& a_sink) { return changes.Drain(a_sink); }
	}

	void Changed() { changes.Push(&changes); }

	void Register(Api::InstallContext& a_context)
	{
		channel = a_context.RegisterEngineChannel({ .name = "storm replacement", .drain = &Drain });
		a_context.RegisterCoordinatorComponent({ .name = "storm replacement",
			.make = &MakeState,
			.residency = { .resident = &Judge, .left = &Left },
			.retirement = { .reset = &Reset },
			.events = { .keys = &TakeChanges },
			.commit = { .settle = &Settle, .published = &Published } });
	}
}
