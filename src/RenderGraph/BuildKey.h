#pragma once

// Free of the engine and the graph, so a test can run it.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace FrameAnchors
{
	namespace detail
	{
		/**
		* @brief Which passes a stage's build includes; a left-out pass gets no barriers and no recording. Unlisted clients are present whole.
		* Desc is the clients' description, whose passRows names the rows of its passes.
		*/
		template <class Desc>
		struct BuildKeyOf
		{
			struct Client
			{
				std::shared_ptr<const Desc> desc;
				bool present = true;
				std::array<std::uint64_t, 4> rows{};  // rows present, a bit per row
			};
			bool all = true;  // before the stage's first key, or with absence off
			std::vector<Client> clients;
			std::uint64_t serial = 0;
			std::uint64_t frame = 0;  // the frame whose Begin made it

			/** @brief a_hint: keys list clients in the stage's order. */
			const Client* Find(const Desc* a_desc, std::size_t a_hint = SIZE_MAX) const
			{
				if (a_hint < clients.size() && clients[a_hint].desc.get() == a_desc)
					return &clients[a_hint];
				for (const auto& client : clients)
					if (client.desc.get() == a_desc)
						return &client;
				return nullptr;
			}
		};

		/** @brief Whether a client is present, and which rows. */
		template <class Desc>
		std::pair<bool, std::array<std::uint64_t, 4>> KeyPart(const BuildKeyOf<Desc>* a_key, const Desc& a_client, std::size_t a_hint = SIZE_MAX)
		{
			const auto& own = a_client.passRows;
			if (!a_key || a_key->all)
				return { true, own };
			const auto* client = a_key->Find(&a_client, a_hint);
			if (!client)
				return { true, own };
			if (!client->present)
				return { false, {} };
			std::array<std::uint64_t, 4> rows{};
			for (std::size_t w = 0; w < rows.size(); ++w)
				rows[w] = own[w] & client->rows[w];
			return { true, rows };
		}

		/** @brief Whether every pass of a client that a_inner has is in a_outer too. */
		template <class Desc>
		bool KeyCovers(const BuildKeyOf<Desc>* a_outer, const BuildKeyOf<Desc>* a_inner, const Desc& a_client, std::size_t a_hint)
		{
			const auto [outerOn, outerRows] = KeyPart(a_outer, a_client, a_hint);
			const auto [innerOn, innerRows] = KeyPart(a_inner, a_client, a_hint);
			if (innerOn && !outerOn)
				return false;
			for (std::size_t w = 0; w < innerRows.size(); ++w)
				if (innerRows[w] & ~outerRows[w])
					return false;
			return true;
		}

		template <class Desc>
		bool KeyCovers(const BuildKeyOf<Desc>* a_outer, const BuildKeyOf<Desc>* a_inner, const std::vector<std::shared_ptr<const Desc>>& a_clients)
		{
			for (std::size_t i = 0; i < a_clients.size(); ++i)
				if (!KeyCovers(a_outer, a_inner, *a_clients[i], i))
					return false;
			return true;
		}

		enum class KeyAsk : std::uint8_t
		{
			None,
			Wanted,    // a frame wants passes that no build has or is about to take
			FirstKey,  // the newest build was made before the stage had a key, so it has every pass
			Load,      // unused passes leave
		};

		/**
		* @brief Whether a_keep, the passes in use, asks for a build. a_built and a_next are the keys of the newest build and of the next one to
		* start, either may be null. a_holds tells whether the newest build has a client's registration; one it lacks has asked for its own build.
		* A pass nobody wants only costs a closed gate, while leaving it out costs a late frame, so in play it stays until something else asks.
		*/
		template <class Desc, class Holds>
		KeyAsk AskForKey(const BuildKeyOf<Desc>* a_built, const BuildKeyOf<Desc>* a_next, const BuildKeyOf<Desc>& a_keep,
			const std::vector<std::shared_ptr<const Desc>>& a_clients, const Holds& a_holds, bool a_inFlight, bool a_load)
		{
			const bool first = !a_built || a_built->all;
			bool covered = true;
			for (std::size_t i = 0; i < a_clients.size(); ++i) {
				const auto& client = a_clients[i];
				if (!first && a_built->Find(client.get(), i)) {
					covered = covered && KeyCovers(a_built, &a_keep, *client, i);
				} else if (!a_holds(client) && !KeyCovers(a_next, &a_keep, *client, i)) {
					// The client's own build may have taken the next key already, so passes that key leaves out need another.
					return KeyAsk::Wanted;
				}
			}
			if (!covered)
				return a_inFlight && a_next && KeyCovers(a_next, &a_keep, a_clients) ? KeyAsk::None : KeyAsk::Wanted;
			if ((!first && !a_load) || KeyCovers(&a_keep, a_built, a_clients))
				return KeyAsk::None;
			const bool asked = a_inFlight && a_next && KeyCovers(a_next, &a_keep, a_clients) && KeyCovers(&a_keep, a_next, a_clients);
			return asked ? KeyAsk::None : first ? KeyAsk::FirstKey :
			                                      KeyAsk::Load;
		}
	}
}
