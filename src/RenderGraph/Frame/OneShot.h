#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace RenderGraph::Frame
{
	/**
	* @brief GPU work that must happen once: a capture, a fill, a reset. A request stays due until the stage whose commit took it is
	* submitted. A commit that is dropped, or a pass the frame left out, leaves it due for the next frame.
	*
	* With an output, the work belongs to the version of it that the pass wrote. When that version is replaced (a resize), the work
	* is due again.
	*
	* Use:
	*  1. Request() where the need arises, on the render owner. A request from another thread arrives as that thread's own count in a
	*     snapshot block, through RequestUpTo().
	*  2. In the pass's commit, or for a batched draw where its gate entry opens: if (shot.Due()) { open the gate; shot.Take(); }.
	*  3. Once a frame, where the frame reaches the place a pass takes it: Expect(). When a request was due at an earlier such frame
	*     already and nothing took or offered it this time, that is TapError::Untaken at the next Begin.
	*
	* Render owner only, but for Completed. Its pass must give the same result when it runs twice.
	*/
	class OneShot
	{
	public:
		/**
		* @brief a_name is for the logs. a_output gives the number of the version the pass writes now, as FrameAnchors::Texture::Version
		* does, and 0 while there is none. Empty: the work belongs to no version.
		*/
		explicit OneShot(std::string a_name, std::function<std::uint64_t()> a_output = {});
		OneShot(const OneShot&) = delete;
		OneShot& operator=(const OneShot&) = delete;

		/** @brief Asks for the work once more. Returns the request's number, which Completed reaches once it is done. */
		std::uint64_t Request();

		/** @brief Asks for the work up to request a_number, for a requester that counts its own. Numbers only grow. */
		void RequestUpTo(std::uint64_t a_number);

		/** @brief Whether the work is due: asked for and not submitted, or its output has another version since. */
		bool Due() const;

		/** @brief Inside a commit at a stage's tap: this run does the work. It is done once the stage is submitted. */
		void Take();

		/** @brief The request reached its pass this frame, whether or not the schedule had room for it (a stage that lags). */
		void Offer();

		/** @brief The frame reached the place where a pass takes the request when it is due. */
		void Expect();

		/** @brief Any thread. The newest request whose work was submitted, 0 before the first. */
		std::uint64_t Completed() const;

		/** @brief At each Begin, before versions are adopted: reports the requests that nothing took last frame. */
		static void CheckExpected();

	private:
		struct State;
		std::shared_ptr<State> state;
	};
}
