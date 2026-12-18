#pragma once

// The client lifecycle every DCLF engine draw family shares.
// A family keeps one Family::Client: its client states and their declarations, the owners its runs keep, and its counts.
// A family's own client state derives from Family::ClientState. Its passes, commit, batch checks and programs stay the family's.
// Every client is declared through RenderGraph::Frame::DeclareClient, so it registers with a frame revision, never mid-frame.
// Render thread unless a function says otherwise.

#include "Features/DrawcallLimitFix/Core/Engine/Family/DrawStorage.h"
#include "Features/DrawcallLimitFix/Core/Engine/Family/EngineDrawFamily.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace DCLF::Family
{
	/** @brief What every family client hands from the render thread to the graph. A family's client state derives from it. */
	template <class Run>
	struct ClientState
	{
		std::string id;
		FrameAnchors::Anchor anchor = FrameAnchors::Anchor::EngineDraws;
		// Written by the render thread, read by the host's thread through Current().
		std::shared_ptr<const Run> run;
		// What run reads, for the commits of its submission. Null outside Client::Submit. Render thread.
		std::shared_ptr<const Owners> owners;
		// True while the client's anchor runs for its withheld batch. The registration's active reads it.
		bool pending = false;
		std::atomic<std::uint64_t> executed{ 0 };  // runs submitted with this client's passes

		/** @brief Any thread. The run the next commit takes. */
		std::shared_ptr<const Run> Current() const { return std::atomic_load(&run); }

		/** @brief The host's thread, from the registration's executed. Counts a run. True for the first, which the family logs. */
		bool CountExecuted() { return executed.fetch_add(1, std::memory_order_relaxed) == 0; }
	};

	/** @brief The key of a client whose registration depends on nothing that changes: its targets are imported once at setup. */
	struct NoKey
	{
		bool operator==(const NoKey&) const = default;
	};

	/**
	 * @brief One family's clients and the state they share. Run needs draws and owners. State derives from ClientState<Run>. kCount is the number of client slots, one per view.
	 */
	template <class Run, class State, std::size_t kCount = 1>
	class Client
	{
		static_assert(std::is_base_of_v<ClientState<Run>, State>, "a family's client state derives from Family::ClientState");

	public:
		/** @brief a_family names the family in logs and must outlive it (a literal). */
		explicit Client(std::string_view a_family) :
			family(a_family) {}

		/**
		 * @brief Main thread, at setup. Declares a_client at slot a_index through DeclareClient and keeps both. The client registers
		 * with the next frame revision, which is adopted before the first world frame.
		 */
		template <class Key>
		void Declare(std::size_t a_index, std::shared_ptr<State> a_client, ::RenderGraph::Frame::Dependencies a_dependencies,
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
			declarations[a_index] = ::RenderGraph::Frame::DeclareClient<Key>(a_client->id, std::move(a_dependencies), std::move(a_key), std::move(make));
			clients[a_index] = std::move(a_client);
		}

		/** @brief The client at a_index, or null when it was not declared. */
		const std::shared_ptr<State>& At(std::size_t a_index) const { return a_index < kCount ? clients[a_index] : None(); }

		/**
		 * @brief Render thread. Whether the graph draws the batch of the client at a_index now, at its anchor in segment a_segment. A batch
		 * whose client is not ready is a tap error that names it (HeldForBatch).
		 */
		bool CanTake(std::size_t a_index, std::uint32_t a_segment) const
		{
			const auto& client = At(a_index);
			return client ? Family::HeldForBatch(family, client->id, declarations[a_index].Registered(), a_segment, client->anchor) :
			                Family::HeldForBatch(family, "its undeclared client", false, a_segment, FrameAnchors::Anchor::EngineDraws);
		}

		/** @brief Any thread. Whether a frame revision registered the client at a_index, so its passes are in the graphs. */
		bool Registered(std::size_t a_index) const { return At(a_index) && declarations[a_index].Registered(); }

		/** @brief Keeps the imports and leases of a batch that ran nothing for the next frame's batch (RecentOwners). */
		void Keep(Owners&& a_owners) { recent.Add(std::make_shared<const Owners>(std::move(a_owners))); }

		/**
		 * @brief Hands a_run to the client at a_index and runs its anchor for the withheld batch. The submission holds the run's
		 * owners until the GPU is done. False when there is no run or client, or the run did not submit (logged).
		 */
		bool Submit(std::size_t a_index, std::shared_ptr<Run> a_run)
		{
			if (!a_run)
				return false;
			const auto& client = At(a_index);
			if (!client)
				return false;
			client->owners = std::make_shared<const Owners>(std::move(a_run->owners));
			recent.Add(client->owners);
			++runs;
			draws += a_run->draws.size();
			std::atomic_store(&client->run, std::shared_ptr<const Run>(std::move(a_run)));
			const bool ran = Family::RunClient(family, client->id, client->anchor, client->pending);
			client->owners.reset();
			return ran;
		}

		/** @brief The runs submitted. */
		std::uint64_t Runs() const { return runs; }

		/** @brief The draws of the runs submitted. */
		std::uint64_t Draws() const { return draws; }

		/** @brief Any thread. The runs every client's passes executed. */
		std::uint64_t Executed() const
		{
			std::uint64_t executed = 0;
			for (const auto& client : clients)
				if (client)
					executed += client->executed.load(std::memory_order_relaxed);
			return executed;
		}

	private:
		static const std::shared_ptr<State>& None()
		{
			static const std::shared_ptr<State> none;
			return none;
		}

		std::string_view family;
		std::array<std::shared_ptr<State>, kCount> clients{};
		std::array<::RenderGraph::Frame::DeclaredClient, kCount> declarations{};
		std::uint64_t runs = 0, draws = 0;
		RecentOwners recent;
	};
}
