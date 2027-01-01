// The render thread's park handshake (RenderGraph/Native/ParkGate.h) with several parkers and a main thread that keeps letting it go on.
#include "Check.h"
#include "RenderGraph/Native/ParkGate.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

using RenderGraph::Engine::Native::ParkGate;
using namespace std::chrono_literals;

namespace
{
	/** Stands in for the render thread: frames without a pause, until it is told to stop. */
	struct Renderer
	{
		ParkGate gate;
		std::atomic<bool> inFrame{ false };
		std::atomic<bool> stop{ false };
		std::atomic<std::uint64_t> frames{ 0 };
		std::thread thread;

		void Publish()
		{
			if (gate.StartOrResume())
				thread = std::thread([this] {
					while (!stop.load()) {
						gate.StandIfAsked([] {});
						inFrame.store(true);
						std::this_thread::sleep_for(100us);
						inFrame.store(false);
						frames.fetch_add(1);
					}
				});
		}

		void Stop()
		{
			stop.store(true);
			gate.StartOrResume();
			thread.join();
		}
	};

	void NothingToWaitFor()
	{
		ParkGate gate;
		Require(gate.Stands(), "a thread that does not exist stands");
		Require(!gate.Running(), "a thread that does not exist does not run");
		gate.Park();
	}

	/** Every parker sees the frame ended, also one that asks while another waits, and one that asks after it stands. */
	void ParkersTogether()
	{
		Renderer renderer;
		renderer.Publish();
		for (int round = 0; round < 300; ++round) {
			std::array<std::thread, 3> parkers;
			for (auto& parker : parkers)
				parker = std::thread([&] {
					renderer.gate.Park();
					Require(!renderer.inFrame.load(), "a parker returned while the frame still ran");
				});
			for (auto& parker : parkers)
				parker.join();
			Require(renderer.gate.Stands() && !renderer.gate.Running(), "the thread runs on after a park");
			const auto frames = renderer.frames.load();
			renderer.gate.Park();
			Require(renderer.frames.load() == frames, "a frame was drawn while the thread stood");
			renderer.Publish();
		}
		renderer.Stop();
	}

	/** A publish between a parker's question and the frame's end takes the question back. The parker must still return. */
	void PublishesMeanwhile()
	{
		Renderer renderer;
		renderer.Publish();
		std::array<std::thread, 2> parkers;
		std::atomic<int> left{ 2 };
		for (auto& parker : parkers)
			parker = std::thread([&] {
				for (int i = 0; i < 100; ++i)
					renderer.gate.Park();
				--left;
			});
		while (left.load()) {
			renderer.Publish();
			std::this_thread::sleep_for(20us);
		}
		for (auto& parker : parkers)
			parker.join();
		renderer.Stop();
	}

	/** A closing game does not wait for the player's answer, and the thread stays in the dialog until the work is done. */
	void CloseInDialog()
	{
		ParkGate gate;
		gate.StartOrResume();
		std::atomic<bool> entered{ false }, answered{ false }, leaving{ false }, worked{ false }, left{ false };
		std::thread renderer([&] {
			gate.EnterDialog();
			entered.store(true);
			answered.wait(false);
			leaving.store(true);
			gate.LeaveDialog();
			Require(worked.load(), "the thread left the dialog during the close's work");
			left.store(true);
			gate.StandIfAsked([] {});
		});
		while (!entered.load())
			std::this_thread::yield();
		gate.ParkForClose();
		gate.Park();  // a later producer does not wait for the dialog either
		answered.store(true);
		answered.notify_one();
		while (!leaving.load())
			std::this_thread::yield();
		// The close's work, which leaves the thread room to go on if nothing holds it.
		for (int i = 0; i < 100; ++i)
			std::this_thread::yield();
		worked.store(true);
		gate.EndClose();
		while (!left.load())
			std::this_thread::yield();
		while (gate.Running())
			std::this_thread::yield();
		gate.StartOrResume();
		renderer.join();
	}
}

int main()
{
	NothingToWaitFor();
	ParkersTogether();
	PublishesMeanwhile();
	for (int round = 0; round < 200; ++round)
		CloseInDialog();
}
