#include "Features/CameraLatencyFix/LateLook.h"

#include "Features/CameraLatencyFix.h"
#include "Features/CameraLatencyFix/UpdateChain.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Globals.h"
#include "Menu.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "Utils/ThreadSide.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numbers>

namespace CameraLatency::LateLook
{
	namespace
	{
		constexpr float kDegrees = 180.0f / std::numbers::pi_v<float>;
		// The elevation the correction never passes: the game's own limits are found from the snapshots (pitchUpBlocked).
		constexpr float kMaxElevation = 1.53f;
		// Residual monitor: a window of updates with look input, and the share of the predicted turn that may be missing or extra.
		constexpr std::uint32_t kWindowUpdates = 60;
		constexpr double kAutoDisableRatio = 0.5;
		constexpr float kMovedRadians = 0.1f / kDegrees;

		float Wrap(float a_angle)
		{
			return std::remainder(a_angle, 2.0f * std::numbers::pi_v<float>);
		}

		/** @brief The game half's state between captures. Game thread. */
		struct GameSide
		{
			bool havePrevious = false;
			LookLock previousLock = LookLock::Off;
			bool previousThird = false, previousFree = false;
			double previousY = 0.0;
			float previousElevation = 0.0f;
			// Elevation a count of y, learned from the snapshots: [0] the heading path, [1] free rotation. 0 until known.
			std::array<float, 2> pitchGain{};
			bool upBlocked = false, downBlocked = false;
			// Counts of y and the elevation they moved, summed over captures with y input until a whole count is in.
			double pendingCounts = 0.0;
			float pendingMoved = 0.0f;
			// The game-driven turn's run (LookCamera::gameTurn): the last capture's values while it followed look input.
			bool turnKnown = false;
			bool turnThird = false, turnFree = false;
			float yaw = 0.0f, elevation = 0.0f, yawPerCount = 0.0f;
			InputTap::TapCounts counts{};
			std::uint64_t turnId = 0, turnRun = 0, nextRun = 1;
			std::array<double, 2> gameTurn{};
		};

		GameSide& Game()
		{
			static GameSide game;
			return game;
		}

		// Whether the mouse belongs to a menu or CS's UI rather than the camera (OnPollLookOwner). Game poll writes, any thread reads.
		std::atomic<bool> g_menuOwnsLook{ true };

		/** @brief The menus open and the input contexts pushed: the state that decides who gets the mouse. */
		struct InputOwners
		{
			std::uint32_t menus = 0, contexts = 0, topContext = 0;
			bool valid = false;

			bool operator==(const InputOwners&) const = default;
		};

		InputOwners ReadOwners()
		{
			const auto* ui = CS_ENGINE_READ(UI, Other, RE::UI::GetSingleton());
			const auto* controlMap = RE::ControlMap::GetSingleton();
			if (!ui || !controlMap)
				return {};
			const auto& stack = controlMap->GetRuntimeData().contextPriorityStack;
			return { ui->menuStack.size(), stack.size(), stack.empty() ? 0u : static_cast<std::uint32_t>(stack.back()), true };
		}

		// The owners at the last poll whose mouse counts the game applied to look. Game poll.
		InputOwners g_cameraOwners{};

		/** @brief Whether CS's UI takes the game's input now: the poll hook gives the game no events then. Any thread. */
		bool UiTakesInput()
		{
			const auto* menu = globals::menu;
			return menu && menu->SwallowsGameInput() && !menu->PreviewFliesPublished();
		}

		/** @brief The render side's state and counters. Render owner, except the atomics. */
		struct RenderSide
		{
			std::uint64_t lastId = 0;
			LookCamera last{};
			bool haveLast = false;
			bool wasOff = false;
			std::uint32_t windowUpdates = 0;
			double windowResidual = 0.0, windowMoved = 0.0;
			std::chrono::steady_clock::time_point logged{};
			std::uint64_t loggedCorrected = 0;
			std::atomic<bool> autoDisabled{ false }, clearRequested{ false };
			// Counters: written by the render owner, read by the Debug section under the lock.
			std::mutex statsMutex;
			LateLookStats stats;
			double correctionSum = 0.0, residualSum = 0.0;
		};

		RenderSide& Render()
		{
			static RenderSide render;
			return render;
		}

		struct SettingRefs
		{
			RE::Setting* sensitivity = nullptr;
			RE::Setting* xScale = nullptr;
			RE::Setting* yScale = nullptr;
			RE::Setting* freeRotationSpeed = nullptr;
			RE::Setting* horseMult = nullptr;
			RE::Setting* invertY = nullptr;
		};

		RE::Setting* FindSetting(std::string_view a_name)
		{
			if (auto* ini = RE::INISettingCollection::GetSingleton())
				if (auto* setting = ini->GetSetting(a_name))
					return setting;
			if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton())
				if (auto* setting = prefs->GetSetting(a_name))
					return setting;
			return nullptr;
		}

		const SettingRefs& Settings()
		{
			static const SettingRefs refs{ FindSetting("fMouseHeadingSensitivity:Controls"), FindSetting("fMouseHeadingXScale:Controls"),
				FindSetting("fMouseHeadingYScale:Controls"), FindSetting("fFreeRotationSpeed:Camera"), FindSetting("fHorseHeadingMovementMult:Controls"),
				FindSetting("bInvertYValues:Controls") };
			return refs;
		}

		float PollDelta()
		{
			// The Poll controls job's frame delta (SE 523661, AE 410200): the one PlayerControls divides mouse x by.
			static REL::Relocation<float*> delta{ REL::RelocationID(523661, 410200) };
			return std::max(*delta, 1e-4f);
		}

		/** @brief The yaw and elevation of a camera rotation (Skyrim cameras look down their local X). */
		void Angles(const RE::NiMatrix3& a_rotation, float& a_yaw, float& a_elevation)
		{
			a_yaw = std::atan2(a_rotation.entry[0][0], a_rotation.entry[1][0]);
			a_elevation = std::asin(std::clamp(a_rotation.entry[2][0], -1.0f, 1.0f));
		}

		/** @brief Whether the camera follows look input now, as late look would correct it with the setting on. */
		LookLock Classify(const Snapshot::FrameSnapshot& a_snapshot, const UpdateChain::LookLatch& a_latch, bool& a_third, RE::ThirdPersonState*& a_state)
		{
			a_third = false;
			a_state = nullptr;
			if (a_snapshot.kind != Snapshot::FrameKind::World || a_snapshot.menus.paused || !a_snapshot.cameras.Current(Snapshot::ViewId::Main).valid)
				return LookLock::NotWorld;
			if (MenuOwnsLook())
				return LookLock::Menu;
			if (auto* ui = CS_ENGINE_READ(UI, CapturePoint, RE::UI::GetSingleton()); ui && (ui->IsMenuOpen(RE::Console::MENU_NAME) || ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME)))
				return LookLock::Menu;
			if (!a_latch.valid)
				return LookLock::Chain;
			auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::PlayerCamera::GetSingleton());
			auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
			if (!camera || !player || !camera->currentState)
				return LookLock::Camera;
			const bool first = camera->IsCurrentState(RE::CameraState::kFirstPerson, RE::CameraState::kFirstPerson);
			a_third = camera->IsCurrentState(RE::CameraState::kThirdPerson, RE::CameraState::kThirdPerson) ||
			          camera->IsCurrentState(RE::CameraState::kMount, RE::CameraState::kMount);
			if ((!first && !a_third) || player->IsInKillMove())
				return LookLock::Camera;
			if (a_third) {
				a_state = static_cast<RE::ThirdPersonState*>(camera->currentState.get());
				if (a_state->toggleAnimCam)
					return LookLock::Camera;
			}
			const auto* controls = RE::PlayerControls::GetSingleton();
			const auto* controlMap = RE::ControlMap::GetSingleton();
			if (!controls || controls->blockPlayerInput || !controlMap || !controlMap->IsLookingControlsEnabled())
				return LookLock::Input;
			return LookLock::None;
		}

		/**
		* @brief Learns the elevation a count of y gives, and the game's pitch limits, from consecutive snapshots. Game thread.
		* Mouse counts are whole, and the game applies a capture's counts before the camera is built, so one count gives an exact
		* sample: slow pitch input (one count every few updates) is learned at its first count. The stick's counts are fractional,
		* so captures with y input are summed until a whole count is in. Captures without y input are left out of the sum: a turn
		* there is the game's own.
		*/
		void LearnPitch(LookCamera& a_block)
		{
			auto& game = Game();
			const bool same = game.havePrevious && game.previousLock == LookLock::None && a_block.lock == LookLock::None &&
			                  game.previousThird == a_block.thirdPerson && game.previousFree == a_block.freeRotation;
			if (!same) {
				game.upBlocked = game.downBlocked = false;
				game.pendingCounts = 0.0;
				game.pendingMoved = 0.0f;
			}
			auto& gain = game.pitchGain[a_block.freeRotation ? 1 : 0];
			if (same && a_block.consumed.y != game.previousY) {
				game.pendingCounts += a_block.consumed.y - game.previousY;
				game.pendingMoved += a_block.elevation - game.previousElevation;
				const double counts = game.pendingCounts;
				const float moved = game.pendingMoved;
				// The first gain needs a move well above rounding, so a low sensitivity sums a few counts first.
				if (std::abs(counts) >= 1.0 && (gain != 0.0f || std::abs(moved) < 1e-5f || std::abs(moved) > 2e-4f)) {
					game.pendingCounts = 0.0;
					game.pendingMoved = 0.0f;
					if (std::abs(moved) < 1e-5f) {
						// Input but no change: the game holds the pitch at a limit in the direction the input points.
						if (gain != 0.0f)
							(gain * counts > 0.0 ? game.upBlocked : game.downBlocked) = true;
					} else {
						game.upBlocked = game.downBlocked = false;
						const float sample = static_cast<float>(moved / counts);
						if (gain == 0.0f)
							gain = sample;
						else if (sample * gain > 0.0f && std::abs(sample) < std::abs(gain) * 3.0f && std::abs(sample) * 3.0f > std::abs(gain))
							gain = 0.8f * gain + 0.2f * sample;
					}
				}
			}
			a_block.pitchPerCount = gain;
			a_block.pitchUpBlocked = game.upBlocked;
			a_block.pitchDownBlocked = game.downBlocked;
			game.havePrevious = true;
			game.previousLock = a_block.lock;
			game.previousThird = a_block.thirdPerson;
			game.previousFree = a_block.freeRotation;
			game.previousY = a_block.consumed.y;
			game.previousElevation = a_block.elevation;
		}

		/**
		* @brief Splits the capture's turn into the look input's part and the game's, for heading and elevation alike: the game's is the
		* change the counts consumed since the previous capture do not explain. Game thread, after the gains are set and before LearnPitch
		* takes this capture into the pitch gain (the split uses the gain the previous captures gave).
		*/
		void SplitTurn(LookCamera& a_block, bool a_follows, std::uint64_t a_id)
		{
			auto& game = Game();
			if (!a_follows) {
				game.turnKnown = false;
				return;
			}
			std::array<double, 2> step{};
			bool continues = game.turnKnown && game.turnThird == a_block.thirdPerson && game.turnFree == a_block.freeRotation;
			if (continues) {
				step[0] = Wrap(a_block.yaw - game.yaw) - (a_block.consumed.x - game.counts.x) * game.yawPerCount;
				const double countsY = a_block.consumed.y - game.counts.y;
				const double moved = a_block.elevation - game.elevation;
				const double gain = game.pitchGain[a_block.freeRotation ? 1 : 0];
				if (std::abs(countsY) >= 1.0 && gain == 0.0) {
					// Pitch input whose elevation per count is not learned yet: the split is unknown, so the run starts again.
					continues = false;
				} else {
					const double input = countsY * gain;
					step[1] = moved - input;
					// A pitch limit cut the input short (the camera moved less than the input asks, the same way or not at all): the
					// game added no turn of its own.
					if (input != 0.0 && step[1] * input < 0.0 && moved * input >= 0.0)
						step[1] = 0.0;
				}
				continues = continues && std::sqrt(step[0] * step[0] + step[1] * step[1]) <= kMaxGameTurnBlend;
			}
			if (continues) {
				game.gameTurn[0] += step[0];
				game.gameTurn[1] += step[1];
				a_block.gameTurnPrevious = game.turnId;
			} else {
				game.turnRun = game.nextRun++;
				game.gameTurn = {};
				step = {};
			}
			a_block.gameTurnRun = game.turnRun;
			a_block.gameTurn = game.gameTurn;
			a_block.gameTurnStep = step;
			game.turnKnown = true;
			game.turnThird = a_block.thirdPerson;
			game.turnFree = a_block.freeRotation;
			game.yaw = a_block.yaw;
			game.elevation = a_block.elevation;
			game.yawPerCount = a_block.yawPerCount;
			game.counts = a_block.consumed;
			game.turnId = a_id;
		}

		void Capture(Snapshot::Builder& a_builder)
		{
			ThreadSide::ExpectGame("Camera Latency Fix's look capture");
			const auto& settings = globals::features::cameraLatencyFix.settings;
			const auto latch = UpdateChain::Take();
			const auto& snapshot = a_builder.Built();
			LookCamera block;
			block.autoDisable = settings.AutoDisable.Adopted();
			block.maxCorrection = std::clamp(settings.MaxCorrectionDegrees.Adopted(), 0.0f, 30.0f) / kDegrees;
			const auto& view = snapshot.cameras.Current(Snapshot::ViewId::Main);
			if (view.valid)
				Angles(view.rotation, block.yaw, block.elevation);
			RE::ThirdPersonState* third = nullptr;
			// The gains are taken whenever the camera follows look input: the presentation blend splits the turn with them even
			// while late look is off.
			const LookLock follows = Classify(snapshot, latch, block.thirdPerson, third);
			block.lock = settings.LateLook.Adopted() ? follows : LookLock::Off;
			block.follows = follows == LookLock::None;
			if (follows == LookLock::None) {
				const auto gains = ReadGains();
				block.mounted = gains.mounted;
				const float horse = gains.mounted ? gains.horseMult : 1.0f;
				block.freeRotation = third && third->freeRotationEnabled;
				// The heading turns by the look vector times the movement agent's speed scale; mouse x is counts * sensitivity * x scale
				// over the poll's delta, and the agent's step multiplies by the update's delta again. Free rotation adds its own speed.
				const float scale = block.freeRotation ? gains.freeRotationSpeed : (latch.rotationScale != 0.0f ? latch.rotationScale : std::numbers::pi_v<float>);
				block.yawPerCount = gains.sensitivity * gains.xScale * horse * scale;
				// Yaw: the heading turns in the movement agent after the camera is built, so the camera holds the previous update's poll;
				// free rotation turns in the camera step itself. Third person's chased camera holds one poll less after a simulation lane
				// main-only pass (UpdateChain's headingThird). Pitch turns before the camera in every mode (measured: a pitch step shows
				// in the next snapshot), so it holds this update's poll.
				block.consumed = { block.freeRotation ? latch.free.x : (third ? latch.headingThird.x : latch.heading.x), latch.free.y };
				// Third person's chase (UpdateDelayedParameters: currentYaw follows the heading at fChaseCameraSpeed, at most
				// fChaseCameraMaxAngle behind) catches up within the update at any turn under about 570 degrees a second, so the camera
				// holds the latched heading. Faster flicks lag in the game's camera; the correction's limit covers them.
				if (third) {
					if (const auto* anchor = third->thirdPersonCameraObj) {
						const auto& p = anchor->world.translate;
						block.pivot = { p.x, p.y, p.z };
						const float dx = view.position.x - p.x, dy = view.position.y - p.y, dz = view.position.z - p.z;
						block.orbit = dx * dx + dy * dy + dz * dz < 3000.0f * 3000.0f;
					}
				}
			}
			SplitTurn(block, follows == LookLock::None, snapshot.id);
			LearnPitch(block);
			a_builder.Set(block);
		}

		/** @brief Rotation about a unit axis (Rodrigues). */
		RE::NiMatrix3 AxisRotation(const RE::NiPoint3& a_axis, float a_angle)
		{
			const float c = std::cos(a_angle), s = std::sin(a_angle), t = 1.0f - c;
			const float x = a_axis.x, y = a_axis.y, z = a_axis.z;
			RE::NiMatrix3 m;
			m.entry[0][0] = c + t * x * x;
			m.entry[0][1] = t * x * y - s * z;
			m.entry[0][2] = t * x * z + s * y;
			m.entry[1][0] = t * x * y + s * z;
			m.entry[1][1] = c + t * y * y;
			m.entry[1][2] = t * y * z - s * x;
			m.entry[2][0] = t * x * z - s * y;
			m.entry[2][1] = t * y * z + s * x;
			m.entry[2][2] = c + t * z * z;
			return m;
		}

		/** @brief The turn Turn applies to a_rotation: elevation about its right axis, then heading about world up. Identity without a right axis. */
		RE::NiMatrix3 TurnMatrix(const RE::NiMatrix3& a_rotation, float a_yaw, float a_elevation)
		{
			// Elevation about the camera's right axis (its local Z, the view's x), then heading about world up.
			const auto& r = a_rotation.entry;
			RE::NiPoint3 right{ r[0][2], r[1][2], r[2][2] };
			const float length = std::sqrt(right.x * right.x + right.y * right.y + right.z * right.z);
			if (length < 1e-6f)
				return RE::NiMatrix3{};
			right = { right.x / length, right.y / length, right.z / length };
			RE::NiMatrix3 heading;
			const float c = std::cos(a_yaw), s = std::sin(a_yaw);
			heading.entry[0][0] = c;
			heading.entry[0][1] = s;
			heading.entry[0][2] = 0.0f;
			heading.entry[1][0] = -s;
			heading.entry[1][1] = c;
			heading.entry[1][2] = 0.0f;
			heading.entry[2][0] = 0.0f;
			heading.entry[2][1] = 0.0f;
			heading.entry[2][2] = 1.0f;
			return heading * AxisRotation(right, a_elevation);
		}

		/** @brief The residual monitor: a new snapshot's camera against the one the previous snapshot and the counts between them predict. */
		void Monitor(const Snapshot::FrameSnapshot& a_snapshot, const LookCamera& a_block, bool a_historyBreak)
		{
			auto& render = Render();
			if (render.haveLast && a_snapshot.id == render.lastId)
				return;
			const auto& last = render.last;
			if (render.haveLast && !a_historyBreak && a_block.lock == LookLock::None && last.lock == LookLock::None && a_block.thirdPerson == last.thirdPerson &&
				a_block.freeRotation == last.freeRotation) {
				const float before = last.yaw;
				const float predicted = before + static_cast<float>(a_block.consumed.x - last.consumed.x) * last.yawPerCount;
				const float residual = std::abs(Wrap(a_block.yaw - predicted));
				const float moved = std::abs(Wrap(predicted - before));
				if (moved > kMovedRadians) {
					render.windowResidual += residual;
					render.windowMoved += moved;
					++render.windowUpdates;
					std::scoped_lock lock(render.statsMutex);
					auto& stats = render.stats;
					++stats.residualUpdates;
					render.residualSum += residual * kDegrees;
					stats.meanResidualDeg = render.residualSum / static_cast<double>(stats.residualUpdates);
					stats.maxResidualDeg = std::max(stats.maxResidualDeg, static_cast<double>(residual * kDegrees));
				}
				if (render.windowUpdates >= kWindowUpdates) {
					const double ratio = render.windowResidual / std::max(render.windowMoved, 1e-6);
					{
						std::scoped_lock lock(render.statsMutex);
						render.stats.windowRatio = ratio;
					}
					if (ratio > kAutoDisableRatio && a_block.autoDisable && !render.autoDisabled.exchange(true, std::memory_order_acq_rel))
						logger::warn(
							"[CameraLatencyFix] late look turned itself off: over the last {} updates with look input, the game's camera differed from the "
							"prediction by {:.0f}% of the turn. Another mod is shaping look input (a camera or sensitivity mod).",
							render.windowUpdates, ratio * 100.0);
					render.windowUpdates = 0;
					render.windowResidual = render.windowMoved = 0.0;
				}
			}
			render.last = a_block;
			render.lastId = a_snapshot.id;
			render.haveLast = true;
			std::scoped_lock lock(render.statsMutex);
			render.stats.pitchPerCount = a_block.pitchPerCount;
		}

		void LogStats(bool a_force)
		{
			auto& render = Render();
			const auto now = std::chrono::steady_clock::now();
			if (!a_force && now - render.logged < std::chrono::seconds(10))
				return;
			const auto stats = GetStats();
			if (stats.corrected == render.loggedCorrected && !a_force)
				return;
			render.logged = now;
			render.loggedCorrected = stats.corrected;
			const auto& locked = stats.locked;
			logger::info(
				"[CameraLatencyFix] late look: renders {}, corrected {}, correction mean {:.2f} max {:.2f} deg, residual mean {:.3f} max {:.3f} deg over {} "
				"updates (last window {:.0f}%), pitch {:.6f} rad a count, history resets {}, locked: off {}, not world {}, menu {}, chain {}, camera {}, "
				"input {}{}",
				stats.renders, stats.corrected, stats.meanCorrectionDeg, stats.maxCorrectionDeg, stats.meanResidualDeg, stats.maxResidualDeg,
				stats.residualUpdates, stats.windowRatio * 100.0, stats.pitchPerCount, stats.historyResets, locked[1], locked[2], locked[3], locked[4],
				locked[5], locked[6], stats.autoDisabled ? ", turned off by the residual monitor" : "");
		}
	}

	LookGains ReadGains()
	{
		const auto& refs = Settings();
		LookGains gains;
		if (refs.sensitivity)
			gains.sensitivity = refs.sensitivity->GetFloat();
		if (refs.xScale)
			gains.xScale = refs.xScale->GetFloat();
		if (refs.yScale)
			gains.yScale = refs.yScale->GetFloat();
		if (refs.freeRotationSpeed)
			gains.freeRotationSpeed = refs.freeRotationSpeed->GetFloat();
		if (refs.horseMult)
			gains.horseMult = refs.horseMult->GetFloat();
		if (refs.invertY)
			gains.invertY = refs.invertY->GetBool();
		const auto* player = RE::PlayerCharacter::GetSingleton();
		gains.mounted = player && player->IsOnMount();
		return gains;
	}

	void Install()
	{
		Snapshot::RegisterCapture(&Capture);
		logger::info("[CameraLatencyFix] late look: the look capture is registered");
	}

	void OnPollDispatched(RE::InputEvent* const* a_events)
	{
		if (!InputTap::Installed() || !a_events)
			return;
		bool mouse = false, stick = false;
		for (const auto* event = *a_events; event; event = event->next) {
			const auto type = event->GetEventType();
			if (type == RE::INPUT_EVENT_TYPE::kMouseMove)
				mouse = true;
			else if (type == RE::INPUT_EVENT_TYPE::kThumbstick && static_cast<const RE::ThumbstickEvent*>(event)->IsRight())
				stick = true;
		}
		const auto* controls = RE::PlayerControls::GetSingleton();
		if (mouse || !stick || !controls) {
			// No stick look this poll: the render side stops turning by the pad until a poll applies some.
			InputTap::ConsumePad({});
			return;
		}
		// The stick's look vector is a rate the agent integrates over the update, like mouse x over the poll's delta: the counts that
		// would turn as far are x * delta / (sensitivity * x scale). Mouse y is counts * sensitivity * y scale, signed by the invert setting.
		const auto gains = ReadGains();
		const float horse = gains.mounted ? gains.horseMult : 1.0f;
		const auto& look = controls->data.lookInputVec;
		const double x = look.x * PollDelta() / std::max(gains.sensitivity * gains.xScale * horse, 1e-6f);
		const double y = -look.y * (gains.invertY ? -1.0 : 1.0) / std::max(gains.sensitivity * gains.yScale * horse, 1e-6f);
		InputTap::ConsumePad({ x, y });
	}

	void OnPollLookOwner(bool a_uiTook)
	{
		if (!InputTap::Installed())
			return;
		bool menu = true;
		if (!a_uiTook) {
			const auto owners = ReadOwners();
			if (InputTap::LastReadMoved()) {
				// PlayerControls::ProcessEvent clears the look vector at every dispatch, and LookHandler sets it from a mouse move only
				// when the game takes look input (PlayerControls::CanProcessInput: nothing pauses the game, and the input context maps
				// the move to Look). So a poll with counts and no look vector gave them to a menu.
				const auto* controls = RE::PlayerControls::GetSingleton();
				menu = !controls || (controls->data.lookInputVec.x == 0.0f && controls->data.lookInputVec.y == 0.0f);
				if (!menu)
					g_cameraOwners = owners;
			} else {
				// No counts to judge by: the camera keeps the mouse while the menus and input contexts are the ones it last had it
				// under. Any change gives it to a menu until a poll with counts shows the game applying them.
				menu = !owners.valid || owners != g_cameraOwners;
			}
		}
		if (menu)
			InputTap::DropLastRead();
		g_menuOwnsLook.store(menu, std::memory_order_release);
	}

	bool MenuOwnsLook()
	{
		return g_menuOwnsLook.load(std::memory_order_acquire) || UiTakesInput();
	}

	void ApplyTestLook(std::int32_t a_x, std::int32_t a_y)
	{
		if (!a_x && !a_y)
			return;
		auto* controls = RE::PlayerControls::GetSingleton();
		if (!controls)
			return;
		// PlayerControls::ProcessEvent cleared the look vector and set it from this poll's events. LookHandler sets (dx, -dy); the scaling
		// inverts y when asked, then multiplies x by sensitivity * x scale over the frame delta and y by sensitivity * y scale.
		const auto gains = ReadGains();
		const float horse = gains.mounted ? gains.horseMult : 1.0f;
		controls->data.lookInputVec.x += static_cast<float>(a_x) * gains.sensitivity * gains.xScale * horse / PollDelta();
		controls->data.lookInputVec.y += static_cast<float>(-a_y) * (gains.invertY ? -1.0f : 1.0f) * gains.sensitivity * gains.yScale * horse;
		if (InputTap::Installed())
			InputTap::ConsumeVirtual({ static_cast<double>(a_x), static_cast<double>(a_y) });
	}

	RE::NiMatrix3 Turn(const RE::NiMatrix3& a_rotation, float a_yaw, float a_elevation)
	{
		return TurnMatrix(a_rotation, a_yaw, a_elevation) * a_rotation;
	}

	bool Correct(const Snapshot::FrameSnapshot& a_snapshot, bool a_historyBreak, const Snapshot::CameraView& a_view, Snapshot::CameraView& a_out,
		const RE::NiPoint3* a_pivot)
	{
		auto& render = Render();
		const auto* block = a_snapshot.Block<LookCamera>();
		{
			std::scoped_lock lock(render.statsMutex);
			++render.stats.renders;
		}
		if (!block)
			return false;
		Monitor(a_snapshot, *block, a_historyBreak);
		LogStats(false);
		// The block can be older than the frame: a frame no game update stands for keeps the last one. The frame's own menu state locks
		// it too.
		LookLock lockNow = block->lock;
		if (lockNow == LookLock::None && (a_snapshot.kind != Snapshot::FrameKind::World || a_snapshot.menus.paused))
			lockNow = LookLock::NotWorld;
		if (lockNow != LookLock::None) {
			if (lockNow == LookLock::Off)
				render.wasOff = true;
			std::scoped_lock lock(render.statsMutex);
			++render.stats.locked[static_cast<std::size_t>(lockNow)];
			return false;
		}
		// Turning the setting off and on again, or the Debug section's button, lifts an automatic disable.
		if (std::exchange(render.wasOff, false) || render.clearRequested.exchange(false, std::memory_order_acq_rel))
			render.autoDisabled.store(false, std::memory_order_release);
		if (render.autoDisabled.load(std::memory_order_acquire) || !a_view.valid)
			return false;
		if (a_historyBreak) {
			std::scoped_lock lock(render.statsMutex);
			++render.stats.historyResets;
			return false;
		}
		// While a menu or CS's UI owns the mouse, only the counts the game's polls applied before it took over turn the camera: the
		// next snapshots show them. Counts read since never reach the camera.
		const auto totals = MenuOwnsLook() ? InputTap::Consumed() : InputTap::Read();
		const float limit = block->maxCorrection;
		float yaw = std::clamp(static_cast<float>(totals.x - block->consumed.x) * block->yawPerCount, -limit, limit);
		float elevation = std::clamp(static_cast<float>(totals.y - block->consumed.y) * block->pitchPerCount, -limit, limit);
		if ((elevation > 0.0f && block->pitchUpBlocked) || (elevation < 0.0f && block->pitchDownBlocked))
			elevation = 0.0f;
		elevation = std::clamp(block->elevation + elevation, -kMaxElevation, kMaxElevation) - block->elevation;
		if (std::abs(yaw) < 1e-6f && std::abs(elevation) < 1e-6f)
			return false;

		const auto& r = a_view.rotation.entry;
		if (r[0][2] * r[0][2] + r[1][2] * r[1][2] + r[2][2] * r[2][2] < 1e-12f)
			return false;
		const auto turn = TurnMatrix(a_view.rotation, yaw, elevation);
		a_out = a_view;
		a_out.rotation = turn * a_view.rotation;
		if (block->orbit) {
			const RE::NiPoint3 pivot = a_pivot ? *a_pivot : RE::NiPoint3{ block->pivot[0], block->pivot[1], block->pivot[2] };
			a_out.position = pivot + turn * (a_view.position - pivot);
		}
		RE::NiTransform world;
		world.rotate = a_out.rotation;
		world.translate = a_out.position;
		world.scale = 1.0f;
		std::array<float, 4> port;
		static_assert(sizeof(port) == sizeof(a_view.port));
		std::memcpy(port.data(), &a_view.port, sizeof(port));
		DCLF::ShadowCameras::Camera matrices;
		DCLF::ShadowCameras::CameraMatrices(world, a_view.frustum, port, matrices);
		a_out.view = matrices.view;
		a_out.proj = matrices.proj;
		a_out.viewProj = matrices.viewProj;
		::Snapshot::FrameCamera::UpdateWorldToCam(a_out);

		const double degrees = std::sqrt(yaw * yaw + elevation * elevation) * kDegrees;
		std::scoped_lock lock(render.statsMutex);
		auto& stats = render.stats;
		++stats.corrected;
		render.correctionSum += degrees;
		stats.meanCorrectionDeg = render.correctionSum / static_cast<double>(stats.corrected);
		stats.maxCorrectionDeg = std::max(stats.maxCorrectionDeg, degrees);
		return true;
	}

	float GuardAngle()
	{
		static const bool native = RenderGraph::Engine::Native::Requested();
		const auto& feature = globals::features::cameraLatencyFix;
		if (!native || !feature.loaded)
			return 0.0f;
		const float blend = Snapshot::PresentationClock::Enabled() ? kMaxGameTurnBlend : 0.0f;
		if (!feature.settings.LateLook.Adopted())
			return blend;
		return std::max(blend, std::clamp(feature.settings.MaxCorrectionDegrees.Adopted(), 0.0f, 30.0f) / kDegrees);
	}

	void ClearAutoDisable()
	{
		Render().clearRequested.store(true, std::memory_order_release);
	}

	LateLookStats GetStats()
	{
		auto& render = Render();
		LateLookStats stats;
		{
			std::scoped_lock lock(render.statsMutex);
			stats = render.stats;
		}
		stats.autoDisabled = render.autoDisabled.load(std::memory_order_acquire);
		return stats;
	}
}
