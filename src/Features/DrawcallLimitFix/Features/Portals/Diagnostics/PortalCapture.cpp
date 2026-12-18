// The diagnostic capture's portal dump: its request, and the lines PortalViews hands over until the capture takes them.

#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalCapture.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <mutex>

namespace DCLF::Features::Portals::CaptureDump
{
	namespace
	{
		// The most lines kept of each part. Dragonsreach's walk takes a few hundred and its roots about 2,000; a big dungeon has more.
		constexpr std::size_t kMaxWalkLines = 20000;
		constexpr std::size_t kMaxRootLines = 40000;

		enum class State : std::uint8_t
		{
			Idle,
			WantWalk,   // asked; the next Build with a graph takes it
			Walking,    // a Build took it and is writing its lines
			WantRoots,  // the walk's lines are in; the next full judge adds the roots
			Done,
			NoWalk,  // the window ended before a Build with a graph took it
		};

		std::mutex mutex;
		State state = State::Idle;
		std::uint32_t capture = 0;
		std::uint32_t frame = ~0u;
		std::vector<std::string> walk, roots;
		std::size_t walkLeftOut = 0, rootsLeftOut = 0;

		void Clear()
		{
			state = State::Idle;
			frame = ~0u;
			walk.clear();
			roots.clear();
			walkLeftOut = 0;
			rootsLeftOut = 0;
		}

		/** @brief Keeps a_lines' first a_max lines in a_into, and counts the rest in a_leftOut. */
		void Keep(std::vector<std::string>& a_into, std::vector<std::string>&& a_lines, std::size_t a_max, std::size_t& a_leftOut)
		{
			a_into = std::move(a_lines);
			if (a_into.size() > a_max) {
				a_leftOut = a_into.size() - a_max;
				a_into.resize(a_max);
			}
		}

		void Append(std::string& a_text, const std::vector<std::string>& a_lines, std::size_t a_leftOut, std::size_t a_max, std::string_view a_what)
		{
			for (const auto& line : a_lines) {
				a_text += line;
				a_text += '\n';
			}
			if (a_leftOut)
				a_text += fmt::format("[... {} more {} lines left out: portals.txt keeps the first {} ...]\n", a_leftOut, a_what, a_max);
		}
	}

	void Request(std::uint32_t a_capture)
	{
		std::lock_guard lock(mutex);
		Clear();
		capture = a_capture;
		state = State::WantWalk;
	}

	void EndWindow()
	{
		std::lock_guard lock(mutex);
		if (state == State::WantWalk)
			state = State::NoWalk;
	}

	bool Settled()
	{
		std::lock_guard lock(mutex);
		return state != State::WantWalk && state != State::Walking && state != State::WantRoots;
	}

	Taken Take(std::uint32_t a_capture)
	{
		std::lock_guard lock(mutex);
		Taken taken;
		if (capture != a_capture || state == State::Idle) {
			taken.absent = "no portal dump was asked for";
		} else if (state == State::WantWalk || state == State::NoWalk) {
			taken.absent = "no portal graph during the window (DCLF's portal walk did not run)";
		} else if (state == State::Walking) {
			taken.absent = "the walk's dump did not finish before packaging";
		} else {
			auto& text = taken.text;
			text = fmt::format(
				"DCLF capture {}: portal dump of the main camera's walk at scene frame {}, the first Build with a portal graph in the window.\n"
				"The lines are CS_DCLF_PORTAL_DUMP's (docs/development/dclf-validation.md), with CS_DCLF_PORTAL_DUMP=2's line per root.\n",
				capture, frame);
			text += "\n[walk]\n";
			Append(text, walk, walkLeftOut, kMaxWalkLines, "walk");
			text += "\n[roots]\n";
			if (state == State::Done)
				Append(text, roots, rootsLeftOut, kMaxRootLines, "root");
			else
				text += "No full judge ran between the walk and the capture's end: no root lines.\n";
		}
		Clear();
		capture = 0;
		return taken;
	}

	void Cancel()
	{
		std::lock_guard lock(mutex);
		Clear();
		capture = 0;
	}

	bool ClaimWalk(std::uint32_t& a_capture)
	{
		std::lock_guard lock(mutex);
		if (state != State::WantWalk)
			return false;
		state = State::Walking;
		a_capture = capture;
		return true;
	}

	void PutWalk(std::uint32_t a_capture, std::uint32_t a_frame, std::vector<std::string> a_lines)
	{
		std::lock_guard lock(mutex);
		if (state != State::Walking || capture != a_capture)
			return;
		frame = a_frame;
		Keep(walk, std::move(a_lines), kMaxWalkLines, walkLeftOut);
		state = State::WantRoots;
	}

	void PutRoots(std::uint32_t a_capture, std::vector<std::string> a_lines)
	{
		std::lock_guard lock(mutex);
		if (state != State::WantRoots || capture != a_capture)
			return;
		Keep(roots, std::move(a_lines), kMaxRootLines, rootsLeftOut);
		state = State::Done;
	}
}
