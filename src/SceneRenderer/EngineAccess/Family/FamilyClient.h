#pragma once

// The client lifecycle every DCLF engine draw family shares. The commit, batch checks, programs and passes stay the family's, because each
// binds other targets and frame resources. Render thread unless a function says otherwise.

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/SegmentId.h"
#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/EngineAccess/Family/DrawStorage.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"

#include <ORGModuleServices/Async/PublishedValue.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SceneRenderer::Family
{
	/** @brief What a client hands from the render thread to the graph. A family's client state derives from it. */
	template <class Run>
	struct ClientState
	{
		std::string id;
		FrameAnchors::Anchor anchor = FrameAnchors::Anchor::EngineDraws;
		::RenderGraph::Frame::SegmentId segment{};  // the stage whose step holds it
		// What its draws may read by published id. Fixed at setup, so a new Publish needs no new client.
		PublishedInputs inputs;
		// Written by the render thread, read by the host's thread through Current().
		org::async::PublishedValue<const Run> run;
		// What run reads, for the commits of its submission. Null outside Client::Submit. Render thread.
		std::shared_ptr<const Owners> owners;

		/** @brief Any thread. The run the next commit takes. */
		std::shared_ptr<const Run> Current() const { return run.Load(); }
	};

	/** @brief For a client whose registration depends on nothing that changes: its targets are imported once at setup. */
	struct NoKey
	{
		bool operator==(const NoKey&) const = default;
	};

	/** @brief The view of a family that has one client. */
	enum class OnlyView : std::uint8_t
	{
		Only,
		Count
	};

	/** @brief A family's clients, one per View, an enum that ends in Count. Run needs owners, and with more views than one, view. */
	template <class Run, class View = OnlyView>
	class Client
	{
		using State = ClientState<Run>;
		static constexpr auto kCount = static_cast<std::size_t>(View::Count);

	public:
		/** @brief a_family must outlive it (a literal). */
		explicit Client(std::string_view a_family) :
			family(a_family) {}

		/** @brief Main thread, at setup. The client registers with the next frame revision, adopted before the first world frame. */
		template <class Key>
		void Declare(View a_view, std::shared_ptr<State> a_client, ::RenderGraph::Frame::Dependencies a_dependencies,
			std::function<std::optional<Key>(const ::RenderGraph::Frame::Inputs&)> a_key, std::function<bool(const Key&, FrameAnchors::ClientDesc&)> a_make)
		{
			auto make = [made = std::move(a_make), client = a_client](const Key& a_from, FrameAnchors::ClientDesc& a_desc) {
				if (!made(a_from, a_desc))
					return false;
				a_desc.commit = [client, commit = std::move(a_desc.commit)](const FrameAnchors::Point& a_point) {
					FrameAnchors::HoldForRun(client->owners);
					commit(a_point);
				};
				return true;
			};
			const auto index = static_cast<std::size_t>(a_view);
			declarations[index] = ::RenderGraph::Frame::DeclareClient<Key>(a_client->id, std::move(a_dependencies), std::move(a_key), std::move(make));
			clients[index] = std::move(a_client);
		}

		/** @brief Render thread. Whether the graph draws the view's batch now, at its client's anchor. A tap error when not (HeldForBatch). */
		bool CanTake(View a_view = {}) const
		{
			const auto& client = At(a_view);
			return client ? HeldForBatch(family, client->id, Registered(a_view), static_cast<std::uint32_t>(client->segment), client->anchor) :
			                HeldForBatch(family, "its undeclared client", false, 0, FrameAnchors::Anchor::EngineDraws);
		}

		/** @brief Any thread. A frame revision registered the client, so its passes are in the graphs the frame may run. */
		bool Registered(View a_view = {}) const { return At(a_view) && declarations[static_cast<std::size_t>(a_view)].MayRun(); }

		/** @brief Render thread. On Graph, a_index gets the bindless index of a published id the view's draws may read. */
		InputResult ReadPublished(std::string_view a_id, std::uint32_t& a_index, View a_view = {}) const
		{
			const auto& client = At(a_view);
			return client ? client->inputs.Resolve(a_id, a_index) : InputResult::NotListed;
		}

		/** @brief ReadPublished for one view, as a PublishedReader. */
		auto Reader(View a_view = {}) const
		{
			return [this, a_view](std::string_view a_id, std::uint32_t& a_index, std::string& a_why) {
				const auto result = ReadPublished(a_id, a_index, a_view);
				if (result == InputResult::Graph)
					return true;
				a_why = ReasonOf(result);
				return false;
			};
		}

		/** @brief Keeps the imports and leases of a batch that ran nothing for the next frame's batch (RecentOwners). */
		void Keep(Owners&& a_owners) { RecentOwners::Add(std::make_shared<const Owners>(std::move(a_owners))); }

		/** @brief Runs the anchor of the run's view. The submission holds the run's owners until the GPU is done. False when nothing submitted (logged). */
		bool Submit(std::shared_ptr<Run> a_run)
		{
			if (!a_run)
				return false;
			View view{};
			if constexpr (requires { a_run->view; })
				view = a_run->view;
			const auto& client = At(view);
			if (!client)
				return false;
			client->owners = std::make_shared<const Owners>(std::move(a_run->owners));
			RecentOwners::Add(client->owners);
			client->run.Publish(std::move(a_run));
			const bool ran = RunClient(family, client->id);
			client->owners.reset();
			return ran;
		}

	private:
		const std::shared_ptr<State>& At(View a_view) const { return clients[static_cast<std::size_t>(a_view)]; }

		std::string_view family;
		std::array<std::shared_ptr<State>, kCount> clients{};
		std::array<::RenderGraph::Frame::DeclaredClient, kCount> declarations{};
	};
}
