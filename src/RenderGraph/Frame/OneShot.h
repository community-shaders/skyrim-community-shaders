#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace RenderGraph::Frame
{
	/**
	* @brief GPU work that must happen once: a capture, a fill, a reset. A request stays due until the stage whose commit took it is submitted.
	* With an output, the work is due again when the version it wrote is replaced (a resize). The pass must give the same result when
	* it runs twice. Render owner only, but for Completed.
	*
	* Call Request() where the need arises, or RequestUpTo() with a count from another thread's snapshot block. In the pass's commit:
	* if (shot.Due()) { open the gate; shot.Take(); }. Call Expect() once a frame where the frame reaches that place: a request due at
	* two such frames that nothing took or offered is TapError::Untaken.
	*/
	class OneShot
	{
	public:
		/** @brief a_output gives the number of the version the pass writes now, as FrameAnchors::Texture::Version does. Empty: no version. */
		explicit OneShot(std::string a_name, std::function<std::uint64_t()> a_output = {});
		OneShot(const OneShot&) = delete;
		OneShot& operator=(const OneShot&) = delete;

		/** @brief Returns the request's number, which Completed reaches once it is done. */
		std::uint64_t Request();

		/** @brief For a requester that counts its own. Numbers only grow. */
		void RequestUpTo(std::uint64_t a_number);

		bool Due() const;

		/** @brief Inside a commit: this run does the work. */
		void Take();

		/** @brief The request reached its pass, even if the schedule had no room for it (a stage that lags). */
		void Offer();

		void Expect();

		/** @brief Any thread. The newest request whose work was submitted, 0 before the first. */
		std::uint64_t Completed() const;

		/** @brief At each Begin, before versions are adopted: reports what nothing took last frame. */
		static void CheckExpected();

	private:
		struct State;
		std::shared_ptr<State> state;
	};
}
