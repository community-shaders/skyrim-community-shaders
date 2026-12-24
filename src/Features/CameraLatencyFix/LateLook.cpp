#include "Features/CameraLatencyFix/LateLook.h"

#include "Features/CameraLatencyFix.h"
#include "Features/CameraLatencyFix/LookHooks.h"
#include "Features/CameraLatencyFix/UpdateChain.h"
#include "Snapshot/ShadowCameras.h"
#include "Globals.h"
#include "Input/InputThread.h"
#include "Menu.h"
#include "RenderGraph/Native/Native.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/Publication.h"
#include "Testing/Testing.h"
#include "Utils/CameraAngles.h"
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
		constexpr float kPi = std::numbers::pi_v<float>;
		constexpr float kDegrees = 180.0f / kPi;
		// The elevation a render turns the camera to at most: the game's own limit (Actor::SetLooking).
		constexpr float kMaxElevation = kPi * 0.5f;
		// The heading's speed for a look vector of 1, radians a second: the player's movement type turns at 180 degrees a second, and
		// the movement agent integrates the look vector's x (counts * sensitivity * x scale over the poll's delta) over the update.
		constexpr float kHeadingSpeed = kPi;
		// PlayerCamera::ApplyPitchInput: the pitch moves by 0.1 of the look vector's y, scaled down by the world FOV below 80 degrees.
		constexpr float kPitchGain = 0.1f;
		constexpr float kPitchFullFov = 80.0f;

		float Wrap(float a_angle)
		{
			return std::remainder(a_angle, 2.0f * kPi);
		}

		std::atomic<bool> g_trueDirectionalMovement{ false };

		/** @brief The game half's state between Applies and captures. Game thread. */
		struct GameSide
		{
			InputTap::TapCounts applied{};  // the tap's consumed counts at the last Apply: those are turned or left to the game
			bool lastApplyTurned = false;   // the last Apply turned the camera (else it left look input to the game)
			bool yawUnlocked = false;       // Apply keeps third person's free rotation on for the setting (not for True Directional Movement)
			// The turn Apply made since the last capture (radians): the capture's split leaves it out of the game-driven turn.
			double appliedYaw = 0.0, appliedElevation = 0.0;
			// The game-driven turn's run (LookCamera::gameTurn): the last capture's values while the camera followed look input.
			bool turnKnown = false;
			bool turnThird = false, turnFree = false, turnMounted = false;
			float yaw = 0.0f, elevation = 0.0f;
			std::uint64_t turnId = 0, turnRun = 0, nextRun = 1;
			std::array<double, 2> gameTurn{};
			std::atomic<std::uint64_t> applies{ 0 }, leftToGame{ 0 };
		};

		GameSide& Game()
		{
			static GameSide game;
			return game;
		}

		// Whether look input belongs to a menu or CS's UI rather than the camera (OnPollLookOwner). Game poll writes, any thread reads.
		std::atomic<bool> g_menuOwnsLook{ true };

		/** @brief The menus open and the input contexts pushed: the state that decides who gets look input. */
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

		// The owners at the last poll whose mouse counts or stick the game took as look. Game poll.
		InputOwners g_cameraOwners{};

		/** @brief Whether CS's UI takes the game's input now: the poll hook gives the game no events then. Any thread. */
		bool UiTakesInput()
		{
			const auto* menu = globals::menu;
			return menu && menu->SwallowsGameInput() && !menu->PreviewFliesPublished();
		}

		/** @brief The render side's state and counters. Render owner, except under the lock. */
		struct RenderSide
		{
			std::chrono::steady_clock::time_point logged{};
			std::uint64_t loggedCorrected = 0;
			// Counters: written by the render owner, read by the Debug section under the lock.
			std::mutex statsMutex;
			LateLookStats stats;
			double correctionSum = 0.0, lagSum = 0.0;
			// The last new snapshot's block, for the report and the trace. Under the lock.
			LookCamera seen{};
			std::uint64_t seenId = 0;
			bool haveSeen = false;
		};

		RenderSide& Render()
		{
			static RenderSide render;
			return render;
		}

		/** @brief The game half's values the report reads: the gains of the last Apply that turned the camera. */
		struct GameDiagnosticsState
		{
			std::mutex mutex;
			LookGains gains;
			bool haveGains = false;
		};

		GameDiagnosticsState& GameDiagnostics()
		{
			static GameDiagnosticsState state;
			return state;
		}

		/** @brief How a render left Correct. */
		enum class Outcome : std::uint8_t
		{
			Corrected,
			NoBlock,       // the snapshot carries no look block
			Locked,        // the block's lock, or the frame's own menu state
			NoView,        // no main camera to turn
			HistoryReset,  // a camera cut: the history starts again
			NoInput,       // the snapshot camera stands at CS's angles and no input came since
			Degenerate,    // the camera rotation has no right axis
		};

		constexpr std::string_view OutcomeName(Outcome a_outcome)
		{
			switch (a_outcome) {
			case Outcome::Corrected:
				return "corrected";
			case Outcome::NoBlock:
				return "no block";
			case Outcome::Locked:
				return "locked";
			case Outcome::NoView:
				return "no view";
			case Outcome::HistoryReset:
				return "history reset";
			case Outcome::NoInput:
				return "no input";
			case Outcome::Degenerate:
				return "degenerate";
			}
			return "?";
		}

		constexpr std::string_view LockName(LookLock a_lock)
		{
			switch (a_lock) {
			case LookLock::None:
				return "none";
			case LookLock::Off:
				return "off";
			case LookLock::NotWorld:
				return "not world";
			case LookLock::Menu:
				return "menu";
			case LookLock::Camera:
				return "camera";
			case LookLock::Input:
				return "input";
			case LookLock::Count:
				break;
			}
			return "?";
		}

		/** @brief RE::CameraState's name, as LookCamera::cameraState holds it (flat runtimes' numbering). */
		std::string CameraStateName(std::uint8_t a_state)
		{
			static constexpr std::string_view kNames[] = { "first-person", "auto-vanity", "vats", "free", "iron-sights", "furniture", "transition", "tween",
				"animated", "third-person", "mount", "bleedout", "dragon" };
			if (a_state == kNoCameraState)
				return "none";
			return a_state < std::size(kNames) ? std::string(kNames[a_state]) : fmt::format("state {}", a_state);
		}

		/** @brief LockWhy bits as names joined by '|', or "-" without any. */
		std::string WhyNames(std::uint16_t a_why)
		{
			static constexpr std::pair<std::uint16_t, std::string_view> kNames[] = { { kWhyNotWorldFrame, "not-world-frame" }, { kWhyPaused, "paused" },
				{ kWhyNoView, "no-view" }, { kWhyMenuOwnsLook, "menu-owns-look" }, { kWhyUiTakesInput, "cs-ui-takes-input" },
				{ kWhyConsoleOrDialogue, "console-or-dialogue" }, { kWhyNotApplied, "not-applied" }, { kWhyNoCamera, "no-camera" },
				{ kWhyCameraState, "camera-state" }, { kWhyKillMove, "kill-move" }, { kWhyAnimCam, "anim-cam" }, { kWhyNoControls, "no-controls" },
				{ kWhyInputBlocked, "input-blocked" }, { kWhyLookingDisabled, "looking-disabled" } };
			std::string text;
			for (const auto& [bit, name] : kNames)
				if (a_why & bit)
					text += (text.empty() ? "" : "|") + std::string(name);
			return text.empty() ? "-" : text;
		}

		/** @brief One render's row: what Correct read and did. */
		struct RenderRow
		{
			double ms = 0.0;
			std::uint64_t snapshot = 0;
			bool historyBreak = false;
			Outcome outcome = Outcome::NoBlock;
			LookLock lock = LookLock::Off, lockNow = LookLock::Off;
			std::uint16_t why = 0;
			std::uint8_t cameraState = kNoCameraState;
			bool third = false, free = false, mounted = false, menuOwns = false;
			InputTap::TapCounts consumed{}, totals{};
			float yawPerCount = 0.0f, pitchPerCount = 0.0f;
			float lagYaw = 0.0f, lagElevation = 0.0f;  // radians the snapshot camera stood from CS's angles
			float yaw = 0.0f, elevation = 0.0f;        // radians turned
			bool pitchAtLimit = false;
		};

		/** @brief One Apply's row: what it turned, or why it left look input to the game. */
		struct ApplyRow
		{
			double ms = 0.0;
			bool turned = false;
			std::uint16_t why = 0;
			std::uint8_t cameraState = kNoCameraState;
			bool third = false, free = false, unlocked = false, mounted = false;
			InputTap::TapCounts counts{};
			float yawAsked = 0.0f, elevationAsked = 0.0f;  // radians: the counts times the gains
			float yaw = 0.0f, elevation = 0.0f;            // radians the camera's angles moved (the pitch limit can hold it)
			float yawAfter = 0.0f, elevationAfter = 0.0f;
		};

		/** @brief One new snapshot's row: its look block. */
		struct UpdateRow
		{
			double ms = 0.0;
			std::uint64_t snapshot = 0;
			bool historyBreak = false;
			LookCamera block{};
		};

		// A capture's rows: ten seconds at a few hundred renders a second fits.
		constexpr std::size_t kMaxTraceRows = std::size_t(1) << 16;

		struct TraceState
		{
			std::atomic<bool> on{ false };
			std::mutex mutex;
			std::int64_t start = 0;
			std::vector<RenderRow> renders;
			std::vector<ApplyRow> applies;
			std::vector<UpdateRow> updates;
			std::uint64_t rendersDropped = 0, appliesDropped = 0, updatesDropped = 0;
		};

		TraceState& Tracing()
		{
			static TraceState trace;
			return trace;
		}

		double TraceMs(std::int64_t a_start)
		{
			LARGE_INTEGER now, frequency;
			QueryPerformanceCounter(&now);
			QueryPerformanceFrequency(&frequency);
			return static_cast<double>(now.QuadPart - a_start) * 1000.0 / static_cast<double>(frequency.QuadPart);
		}

		template <class Row>
		void Record(const Row& a_row, std::vector<Row> TraceState::* a_rows, std::uint64_t TraceState::* a_dropped)
		{
			auto& trace = Tracing();
			if (!trace.on.load(std::memory_order_acquire))
				return;
			std::scoped_lock lock(trace.mutex);
			if (!trace.on.load(std::memory_order_relaxed))
				return;
			auto& rows = trace.*a_rows;
			if (rows.size() >= kMaxTraceRows) {
				++(trace.*a_dropped);
				return;
			}
			rows.push_back(a_row);
			rows.back().ms = TraceMs(trace.start);
		}

		void Record(const RenderRow& a_row) { Record(a_row, &TraceState::renders, &TraceState::rendersDropped); }
		void Record(const ApplyRow& a_row) { Record(a_row, &TraceState::applies, &TraceState::appliesDropped); }
		void Record(const UpdateRow& a_row) { Record(a_row, &TraceState::updates, &TraceState::updatesDropped); }

		struct SettingRefs
		{
			RE::Setting* sensitivity = nullptr;
			RE::Setting* xScale = nullptr;
			RE::Setting* yScale = nullptr;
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
				FindSetting("fMouseHeadingYScale:Controls"), FindSetting("fHorseHeadingMovementMult:Controls"), FindSetting("bInvertYValues:Controls") };
			return refs;
		}

		float PollDelta()
		{
			// The Poll controls job's frame delta (SE 523661, AE 410200): the one PlayerControls divides mouse x by.
			static REL::Relocation<float*> delta{ REL::RelocationID(523661, 410200) };
			return std::max(*delta, 1e-4f);
		}

		/** @brief Radians of heading and elevation a count of x and y, as the game turned a mouse's look vector. */
		void Gains(const LookGains& a_gains, float& a_yawPerCount, float& a_pitchPerCount)
		{
			const float horse = a_gains.mounted ? a_gains.horseMult : 1.0f;
			const float fov = a_gains.fov > 0.0f && a_gains.fov < kPitchFullFov ? a_gains.fov / kPitchFullFov : 1.0f;
			a_yawPerCount = a_gains.sensitivity * a_gains.xScale * horse * kHeadingSpeed;
			// Mouse down raises the pitch angle (looks down) unless inverted; elevation is up.
			a_pitchPerCount = -(a_gains.invertY ? -1.0f : 1.0f) * a_gains.sensitivity * a_gains.yScale * horse * kPitchGain * fov;
		}

		/** @brief What look input turns now: the camera, its state and the actor it follows. */
		struct LookTarget
		{
			RE::PlayerCharacter* player = nullptr;
			RE::NiPointer<RE::Actor> actor;             // the camera's target: the player, or the mount the player rides
			RE::ThirdPersonState* third = nullptr;      // third person or mounted
			std::uint8_t cameraState = kNoCameraState;  // RE::CameraState

			bool Mounted() const { return actor && actor.get() != player; }
			bool Free() const { return third && third->freeRotationEnabled; }
		};

		/**
		* @brief Whether CS drives the camera from look input now, by the game's state alone: every reason against it goes into the
		* returned LockWhy bits. a_target gets the camera's target. Game thread.
		*/
		std::uint16_t GameReasons(LookTarget& a_target)
		{
			std::uint16_t why = 0;
			if (g_menuOwnsLook.load(std::memory_order_acquire))
				why |= kWhyMenuOwnsLook;
			if (UiTakesInput())
				why |= kWhyUiTakesInput;
			if (auto* ui = CS_ENGINE_READ(UI, CapturePoint, RE::UI::GetSingleton()); ui && (ui->IsMenuOpen(RE::Console::MENU_NAME) || ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME)))
				why |= kWhyConsoleOrDialogue;
			auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::PlayerCamera::GetSingleton());
			a_target.player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
			if (camera && a_target.player)
				a_target.actor = camera->cameraTarget.get();
			if (!camera || !a_target.player || !camera->currentState || !a_target.actor)
				why |= kWhyNoCamera;
			else {
				a_target.cameraState = static_cast<std::uint8_t>(camera->currentState->id);
				const bool first = camera->IsCurrentState(RE::CameraState::kFirstPerson, RE::CameraState::kFirstPerson);
				const bool third = camera->IsCurrentState(RE::CameraState::kThirdPerson, RE::CameraState::kThirdPerson) ||
				                   camera->IsCurrentState(RE::CameraState::kMount, RE::CameraState::kMount);
				if (!first && !third)
					why |= kWhyCameraState;
				if (a_target.player->IsInKillMove())
					why |= kWhyKillMove;
				if (third) {
					a_target.third = static_cast<RE::ThirdPersonState*>(camera->currentState.get());
					if (a_target.third->toggleAnimCam)
						why |= kWhyAnimCam;
				}
			}
			const auto* controls = RE::PlayerControls::GetSingleton();
			const auto* controlMap = RE::ControlMap::GetSingleton();
			if (!controls || !controlMap)
				why |= kWhyNoControls;
			else {
				if (controls->GetRuntimeData().blockPlayerInput)
					why |= kWhyInputBlocked;
				if (!controlMap->IsLookingControlsEnabled())
					why |= kWhyLookingDisabled;
			}
			return why;
		}

		/** @brief The first lock by LookLock's order among a_why's reasons. */
		LookLock LockOf(std::uint16_t a_why)
		{
			if (a_why & (kWhyNotWorldFrame | kWhyPaused | kWhyNoView))
				return LookLock::NotWorld;
			if (a_why & (kWhyMenuOwnsLook | kWhyUiTakesInput | kWhyConsoleOrDialogue))
				return LookLock::Menu;
			if (a_why & (kWhyNoCamera | kWhyCameraState | kWhyKillMove | kWhyAnimCam | kWhyNotApplied))
				return LookLock::Camera;
			if (a_why & (kWhyNoControls | kWhyInputBlocked | kWhyLookingDisabled))
				return LookLock::Input;
			return LookLock::None;
		}

		/**
		* @brief The camera's angles by CS's reckoning: the target's heading and pitch, with third person's free rotation added the way
		* ThirdPersonState::UpdateRotation adds it (yaw + freeRotation.x, pitch - freeRotation.y). Elevation is up, the negated pitch.
		*/
		void TargetAngles(const LookTarget& a_target, float& a_yaw, float& a_elevation)
		{
			const auto& angle = a_target.actor->data.angle;
			float heading = angle.z, pitch = angle.x;
			if (a_target.Mounted() && a_target.third) {
				// HorseCameraState::UpdateRotation (vtable slot 0xE): yaw is the mount's heading plus freeRotation.x whether
				// or not free rotation is on, and pitch is freeRotation.y negated, which its HandleLookInput sets from the mount's pitch.
				heading += a_target.third->freeRotation.x;
			} else if (a_target.Free()) {
				heading += a_target.third->freeRotation.x;
				pitch -= a_target.third->freeRotation.y;
			}
			a_yaw = Wrap(heading);
			a_elevation = -pitch;
		}

		/**
		* @brief Gives third person's free rotation back to the game once the yaw unlock ends: off, with the camera's direction kept by turning
		* its target there, as look input turns both again. The game turns it on itself where it wants it. Game thread.
		*/
		void ReleaseYaw(const LookTarget& a_target)
		{
			auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::PlayerCamera::GetSingleton());
			auto* third = camera ? static_cast<RE::ThirdPersonState*>(camera->GetRuntimeData().cameraStates[RE::CameraStates::kThirdPerson].get()) : nullptr;
			if (!third || !third->freeRotationEnabled)
				return;
			if (a_target.third == third && a_target.actor) {
				auto* actor = a_target.actor.get();
				actor->SetHeading(actor->data.angle.z + third->freeRotation.x);
				actor->SetLooking(actor->data.angle.x - third->freeRotation.y);
			}
			third->freeRotation.x = 0.0f;
			third->freeRotation.y = 0.0f;
			third->freeRotationEnabled = false;
		}

		/**
		* @brief Splits the capture's turn into CS's look application and the game's: the game's is the change Apply did not make since
		* the previous capture, for heading and elevation alike. Game thread.
		*/
		void SplitTurn(LookCamera& a_block, std::uint64_t a_id)
		{
			auto& game = Game();
			const double appliedYaw = std::exchange(game.appliedYaw, 0.0);
			const double appliedElevation = std::exchange(game.appliedElevation, 0.0);
			if (!a_block.follows) {
				game.turnKnown = false;
				return;
			}
			std::array<double, 2> step{};
			bool continues = game.turnKnown && game.turnThird == a_block.thirdPerson && game.turnFree == a_block.freeRotation &&
			                 game.turnMounted == a_block.mounted;
			if (continues) {
				step[0] = Wrap(a_block.yaw - game.yaw) - appliedYaw;
				step[1] = (a_block.elevation - game.elevation) - appliedElevation;
				continues = std::sqrt(step[0] * step[0] + step[1] * step[1]) <= kMaxGameTurnBlend;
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
			game.turnMounted = a_block.mounted;
			game.yaw = a_block.yaw;
			game.elevation = a_block.elevation;
			game.turnId = a_id;
		}

		void Capture(Snapshot::Builder& a_builder)
		{
			ThreadSide::ExpectGame("Camera Latency Fix's look capture");
			const auto& settings = globals::features::cameraLatencyFix.settings;
			const auto& snapshot = a_builder.Built();
			auto& game = Game();
			LookCamera block;
			LookTarget target;
			block.lockWhy = GameReasons(target);
			block.cameraState = target.cameraState;
			const auto& view = Snapshot::GameCameraAccess::Main(snapshot);
			if (snapshot.kind != Snapshot::FrameKind::World)
				block.lockWhy |= kWhyNotWorldFrame;
			if (snapshot.menus.paused)
				block.lockWhy |= kWhyPaused;
			if (!view.valid)
				block.lockWhy |= kWhyNoView;
			if (!game.lastApplyTurned)
				block.lockWhy |= kWhyNotApplied;
			const bool on = settings.LateLook.Adopted() && InputTap::Installed();
			block.lock = on ? LockOf(block.lockWhy) : LookLock::Off;
			block.follows = block.lock == LookLock::None;
			if (block.follows) {
				block.thirdPerson = target.third != nullptr;
				block.mounted = target.Mounted();
				block.freeRotation = target.Free();
				block.yawUnlocked = block.thirdPerson && YawUnlocked();
				block.consumed = game.applied;
				auto gains = ReadGains();
				gains.mounted = block.mounted;
				Gains(gains, block.yawPerCount, block.pitchPerCount);
				TargetAngles(target, block.yaw, block.elevation);
				block.cameraYaw = Util::CameraAngles::Heading(view.rotation.entry);
				block.cameraElevation = Util::CameraAngles::Elevation(view.rotation.entry);
				if (const auto* anchor = target.third ? target.third->thirdPersonCameraObj : nullptr) {
					const auto p = Snapshot::GameCameraAccess::OrbitPivot(*anchor, target.actor.get());
					block.pivot = { p.x, p.y, p.z };
					const float dx = view.position.x - p.x, dy = view.position.y - p.y, dz = view.position.z - p.z;
					block.orbit = dx * dx + dy * dy + dz * dz < 3000.0f * 3000.0f;
				}
			}
			SplitTurn(block, snapshot.id);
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

		/** @brief Keeps a new snapshot's block for the report and records its row. Render owner. */
		void NoteSnapshot(const Snapshot::FrameSnapshot& a_snapshot, const LookCamera& a_block, bool a_historyBreak)
		{
			auto& render = Render();
			{
				std::scoped_lock lock(render.statsMutex);
				if (render.haveSeen && render.seenId == a_snapshot.id)
					return;
				render.seen = a_block;
				render.seenId = a_snapshot.id;
				render.haveSeen = true;
			}
			UpdateRow row;
			row.snapshot = a_snapshot.id;
			row.historyBreak = a_historyBreak;
			row.block = a_block;
			Record(row);
		}

		/** @brief The counters as one log line. */
		std::string StatsLine(const LateLookStats& a_stats)
		{
			const auto& locked = a_stats.locked;
			return fmt::format(
				"[CameraLatencyFix] late look: updates turned by CS {}, left to the game {}; renders {}, corrected {}, correction mean {:.2f} max {:.2f} "
				"deg, snapshot lag mean {:.2f} max {:.2f} deg, history resets {}, locked: off {}, not world {}, menu {}, camera {}, input {}; not "
				"corrected otherwise: no block {}, no view {}, no input {}, degenerate {}; held at the pitch limit {}",
				a_stats.applied, a_stats.leftToGame, a_stats.renders, a_stats.corrected, a_stats.meanCorrectionDeg, a_stats.maxCorrectionDeg, a_stats.meanLagDeg,
				a_stats.maxLagDeg, a_stats.historyResets, locked[1], locked[2], locked[3], locked[4], locked[5], a_stats.noBlock, a_stats.noView, a_stats.noInput,
				a_stats.degenerate, a_stats.pitchAtLimit);
		}

		void LogStats()
		{
			auto& render = Render();
			const auto now = std::chrono::steady_clock::now();
			if (now - render.logged < std::chrono::seconds(10))
				return;
			const auto stats = GetStats();
			if (stats.corrected == render.loggedCorrected)
				return;
			render.logged = now;
			render.loggedCorrected = stats.corrected;
			logger::info("{}", StatsLine(stats));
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
		if (refs.horseMult)
			gains.horseMult = refs.horseMult->GetFloat();
		if (refs.invertY)
			gains.invertY = refs.invertY->GetBool();
		if (auto* camera = RE::PlayerCamera::GetSingleton())
			gains.fov = camera->GetRuntimeData2().worldFOV;
		const auto* player = RE::PlayerCharacter::GetSingleton();
		gains.mounted = player && player->IsOnMount();
		return gains;
	}

	void Install()
	{
		g_trueDirectionalMovement.store(GetModuleHandleW(L"TrueDirectionalMovement.dll") != nullptr, std::memory_order_release);
		Snapshot::RegisterCapture(&Capture);
#if !defined(CS_RELEASE_PROFILE)
		// For test runs, the horse camera: the first "call camfix.mount" places a horse at the player, the next has the player mount it,
		// once the horse's 3D has loaded.
		::Testing::RegisterFeatureCommand("camfix", "mount", [](const std::string&, std::string& a_error) {
			auto* tasks = SKSE::GetTaskInterface();
			if (!tasks) {
				a_error = "no SKSE task interface";
				return false;
			}
			tasks->AddTask([] {
				static RE::ObjectRefHandle placed;
				auto* player = RE::PlayerCharacter::GetSingleton();
				auto* data = RE::TESDataHandler::GetSingleton();
				if (!player || !data)
					return;
				if (const auto horse = placed.get()) {
					const bool loaded = horse->Get3D() != nullptr;
					if (loaded)
						horse->ActivateRef(player, 0, nullptr, 1, false);
					logger::info("[CameraLatencyFix] test mount: {} {:08X}", loaded ? "activated" : "no 3D yet for", horse->GetFormID());
					return;
				}
				const RE::TESRace* horseRace = nullptr;
				for (const auto* race : data->GetFormArray<RE::TESRace>())
					if (race && race->formEditorID == "HorseRace")
						horseRace = race;
				RE::TESNPC* base = nullptr;
				for (auto* npc : data->GetFormArray<RE::TESNPC>())
					if (npc && horseRace && npc->race == horseRace && !npc->IsUnique()) {
						base = npc;
						break;
					}
				if (!base) {
					logger::warn("[CameraLatencyFix] test mount: no horse to place");
					return;
				}
				if (const auto horse = player->PlaceObjectAtMe(base, false)) {
					placed = horse->GetHandle();
					logger::info("[CameraLatencyFix] test mount: placed {:08X}", horse->GetFormID());
				}
			});
			return true;
		});
#endif
		logger::info("[CameraLatencyFix] late look: the look capture is registered{}",
			TrueDirectionalMovementLoaded() ? "; True Directional Movement is loaded: third person's yaw is unlocked" : "");
	}

	bool TrueDirectionalMovementLoaded()
	{
		return g_trueDirectionalMovement.load(std::memory_order_acquire);
	}

	bool YawUnlocked()
	{
		return globals::features::cameraLatencyFix.settings.UnlockThirdPersonYaw.Adopted() || TrueDirectionalMovementLoaded();
	}

	void Apply()
	{
		if (!InputTap::Installed())
			return;
		ThreadSide::ExpectGame("Camera Latency Fix's look application");
		auto& game = Game();
		const auto now = InputTap::Consumed();
		ApplyRow row;
		row.counts = { now.x - game.applied.x, now.y - game.applied.y };
		game.applied = now;
		game.lastApplyTurned = false;
		LookTarget target;
		row.why = GameReasons(target);
		row.cameraState = target.cameraState;
		const bool lateLook = globals::features::cameraLatencyFix.settings.LateLook.Adopted();
		// After the menu that changed the setting closed, when the camera is the game's to turn again.
		if (game.yawUnlocked && !row.why && !(lateLook && YawUnlocked())) {
			game.yawUnlocked = false;
			ReleaseYaw(target);
		}
		if (!lateLook || row.why) {
			// The game applies its look vector itself, as it always did.
			game.leftToGame.fetch_add(1, std::memory_order_relaxed);
			Record(row);
			return;
		}
		// From here the camera follows CS: no one else turns it by this poll's look vector.
		RE::PlayerControls::GetSingleton()->data.lookInputVec = {};
		auto* third = target.third;
		const bool mounted = target.Mounted();
		// The horse camera keeps its own yaw offset (HandleLookInput below), so the unlock has nothing to free there.
		if (third && !mounted && YawUnlocked()) {
			third->freeRotationEnabled = true;
			// True Directional Movement keeps it on by itself, so then it is not CS's to turn off.
			game.yawUnlocked = !TrueDirectionalMovementLoaded();
		}
		auto gains = ReadGains();
		gains.mounted = mounted;
		{
			auto& diagnostics = GameDiagnostics();
			std::scoped_lock lock(diagnostics.mutex);
			diagnostics.gains = gains;
			diagnostics.haveGains = true;
		}
		float yawPerCount = 0.0f, pitchPerCount = 0.0f;
		Gains(gains, yawPerCount, pitchPerCount);
		row.third = third != nullptr;
		row.free = target.Free();
		row.unlocked = row.third && YawUnlocked();
		row.mounted = mounted;
		row.yawAsked = static_cast<float>(row.counts.x) * yawPerCount;
		row.elevationAsked = static_cast<float>(row.counts.y) * pitchPerCount;
		float yawBefore = 0.0f, elevationBefore = 0.0f;
		TargetAngles(target, yawBefore, elevationBefore);
		auto* actor = target.actor.get();
		if (row.yawAsked != 0.0f) {
			// Free rotation turns the camera around its target (ThirdPersonState::HandleLookInput's free rotation), else the target turns.
			// The horse camera's HandleLookInput (slot 0xF) always turns freeRotation.x: the mouse turns the camera around the mount,
			// not the mount.
			if (row.free || (mounted && third))
				third->freeRotation.x += row.yawAsked;
			else
				actor->SetHeading(actor->data.angle.z + row.yawAsked);
		}
		if (row.elevationAsked != 0.0f) {
			// The horse camera's HandleLookInput sets freeRotation.y from the mount's pitch at each call, so a rider's pitch goes to the
			// mount (below) even with free rotation on.
			if (row.free && !mounted) {
				// HandleLookInput's limit: the camera's pitch (the target's less freeRotation.y) stays within 90 degrees.
				const float pitch = actor->data.angle.x;
				third->freeRotation.y = std::clamp(third->freeRotation.y + row.elevationAsked, pitch - kPi * 0.5f, pitch + kPi * 0.5f);
			} else {
				// PlayerCamera::ApplyPitchInput: the target's pitch within its limits (Actor::SetLooking clamps); a rider looks where the
				// mount does.
				actor->SetLooking(actor->data.angle.x - row.elevationAsked);
				if (mounted)
					target.player->SetLooking(actor->data.angle.x);
			}
		}
		TargetAngles(target, row.yawAfter, row.elevationAfter);
		row.yaw = Wrap(row.yawAfter - yawBefore);
		row.elevation = row.elevationAfter - elevationBefore;
		game.appliedYaw += row.yaw;
		game.appliedElevation += row.elevation;
		game.lastApplyTurned = true;
		row.turned = true;
		game.applies.fetch_add(1, std::memory_order_relaxed);
		Record(row);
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
			InputTap::ConsumePad({}, PollDelta());
			return;
		}
		// The stick's look vector is a rate the agent integrates over the update, like mouse x over the poll's delta: the counts that
		// would turn as far are x * delta / (sensitivity * x scale). Mouse y is counts * sensitivity * y scale, signed by the invert setting.
		const auto gains = ReadGains();
		const float horse = gains.mounted ? gains.horseMult : 1.0f;
		const auto& look = controls->data.lookInputVec;
		const double x = look.x * PollDelta() / std::max(gains.sensitivity * gains.xScale * horse, 1e-6f);
		const double y = -look.y * (gains.invertY ? -1.0 : 1.0) / std::max(gains.sensitivity * gains.yScale * horse, 1e-6f);
		InputTap::ConsumePad({ x, y }, PollDelta());
	}

	void OnPollLookOwner(bool a_uiTook)
	{
		if (!InputTap::Installed())
			return;
		bool menu = true;
		if (!a_uiTook) {
			const auto owners = ReadOwners();
			// PlayerControls::ProcessEvent clears the look vector at every dispatch, and LookHandler sets it from a mouse move or the right
			// stick only when the game takes look input (PlayerControls::CanProcessInput: nothing pauses the game, and the input context
			// maps the event to Look). So a look vector means the camera got this poll's input, whichever device it came from.
			const auto* controls = RE::PlayerControls::GetSingleton();
			if (controls && (controls->data.lookInputVec.x != 0.0f || controls->data.lookInputVec.y != 0.0f)) {
				menu = false;
				g_cameraOwners = owners;
			} else if (!InputTap::LastReadMoved()) {
				// No look and no counts to judge by: the camera keeps the input while the menus and input contexts are the ones it last
				// had it under. Any change gives it to a menu until a poll shows the game taking look input.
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
		RenderRow row;
		row.snapshot = a_snapshot.id;
		row.historyBreak = a_historyBreak;
		row.menuOwns = MenuOwnsLook();
		// Every way out but a correction: counted (a_counter, under the lock) and recorded for the capture.
		const auto leave = [&](Outcome a_outcome, std::uint64_t LateLookStats::* a_counter) {
			row.outcome = a_outcome;
			if (a_counter) {
				std::scoped_lock lock(render.statsMutex);
				++(render.stats.*a_counter);
			}
			Record(row);
			return false;
		};
		LogStats();
		if (!block)
			return leave(Outcome::NoBlock, &LateLookStats::noBlock);
		row.lock = block->lock;
		row.why = block->lockWhy;
		row.cameraState = block->cameraState;
		row.third = block->thirdPerson;
		row.free = block->freeRotation;
		row.mounted = block->mounted;
		row.consumed = block->consumed;
		row.yawPerCount = block->yawPerCount;
		row.pitchPerCount = block->pitchPerCount;
		NoteSnapshot(a_snapshot, *block, a_historyBreak);
		// The block can be older than the frame: a frame no game update stands for keeps the last one. The frame's own menu state locks
		// it too.
		LookLock lockNow = block->lock;
		if (lockNow == LookLock::None && (a_snapshot.kind != Snapshot::FrameKind::World || a_snapshot.menus.paused))
			lockNow = LookLock::NotWorld;
		row.lockNow = lockNow;
		if (lockNow != LookLock::None) {
			{
				std::scoped_lock lock(render.statsMutex);
				++render.stats.locked[static_cast<std::size_t>(lockNow)];
			}
			return leave(Outcome::Locked, nullptr);
		}
		if (!a_view.valid)
			return leave(Outcome::NoView, &LateLookStats::noView);
		if (a_historyBreak)
			return leave(Outcome::HistoryReset, &LateLookStats::historyResets);
		// While a menu or CS's UI owns the mouse, only the counts the game's polls took before it did turn the camera: the next Apply
		// applies them. Counts read since never reach the camera.
		const auto totals = row.menuOwns ? InputTap::Consumed() : InputTap::Read();
		row.totals = totals;
		// The snapshot camera can stand behind CS's angles (first person follows the 3D root an update late, third person chases the
		// heading): the drawn camera goes to CS's angles, then on by the counts read since the capture.
		row.lagYaw = Wrap(block->yaw - block->cameraYaw);
		row.lagElevation = block->elevation - block->cameraElevation;
		const float yaw = row.lagYaw + static_cast<float>(totals.x - block->consumed.x) * block->yawPerCount;
		const float elevationAsked = row.lagElevation + static_cast<float>(totals.y - block->consumed.y) * block->pitchPerCount;
		const float viewElevation = Util::CameraAngles::Elevation(a_view.rotation.entry);
		// Within the game's pitch limits, and never further out than the view already stands.
		const float low = std::min(-kMaxElevation, viewElevation), high = std::max(kMaxElevation, viewElevation);
		const float elevation = std::clamp(viewElevation + elevationAsked, low, high) - viewElevation;
		row.pitchAtLimit = std::abs(elevation) < std::abs(elevationAsked) - 1e-6f;
		row.yaw = yaw;
		row.elevation = elevation;
		{
			std::scoped_lock lock(render.statsMutex);
			auto& stats = render.stats;
			const double lag = std::sqrt(row.lagYaw * row.lagYaw + row.lagElevation * row.lagElevation) * kDegrees;
			render.lagSum += lag;
			stats.maxLagDeg = std::max(stats.maxLagDeg, lag);
			stats.meanLagDeg = render.lagSum / static_cast<double>(stats.renders);
		}
		if (std::abs(yaw) < 1e-6f && std::abs(elevation) < 1e-6f)
			return leave(Outcome::NoInput, &LateLookStats::noInput);

		const auto& r = a_view.rotation.entry;
		if (r[0][2] * r[0][2] + r[1][2] * r[1][2] + r[2][2] * r[2][2] < 1e-12f)
			return leave(Outcome::Degenerate, &LateLookStats::degenerate);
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
		{
			std::scoped_lock lock(render.statsMutex);
			auto& stats = render.stats;
			++stats.corrected;
			render.correctionSum += degrees;
			stats.meanCorrectionDeg = render.correctionSum / static_cast<double>(stats.corrected);
			stats.maxCorrectionDeg = std::max(stats.maxCorrectionDeg, degrees);
			stats.pitchAtLimit += row.pitchAtLimit;
		}
		row.outcome = Outcome::Corrected;
		Record(row);
		return true;
	}

	LateLookStats GetStats()
	{
		auto& render = Render();
		LateLookStats stats;
		{
			std::scoped_lock lock(render.statsMutex);
			stats = render.stats;
		}
		const auto& game = Game();
		stats.applied = game.applies.load(std::memory_order_relaxed);
		stats.leftToGame = game.leftToGame.load(std::memory_order_relaxed);
		return stats;
	}

	void LogStatsNow()
	{
		logger::info("{}", StatsLine(GetStats()));
	}

	void BeginTrace()
	{
		auto& trace = Tracing();
		std::scoped_lock lock(trace.mutex);
		trace.renders.clear();
		trace.applies.clear();
		trace.updates.clear();
		trace.renders.reserve(4096);
		trace.applies.reserve(1024);
		trace.updates.reserve(1024);
		trace.rendersDropped = trace.appliesDropped = trace.updatesDropped = 0;
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		trace.start = now.QuadPart;
		trace.on.store(true, std::memory_order_release);
	}

	bool Recording() { return Tracing().on.load(std::memory_order_acquire); }

	Trace EndTrace()
	{
		auto& trace = Tracing();
		std::vector<RenderRow> renders;
		std::vector<ApplyRow> applies;
		std::vector<UpdateRow> updates;
		Trace out;
		{
			std::scoped_lock lock(trace.mutex);
			trace.on.store(false, std::memory_order_release);
			renders.swap(trace.renders);
			applies.swap(trace.applies);
			updates.swap(trace.updates);
			out.rendersDropped = trace.rendersDropped;
			out.appliesDropped = trace.appliesDropped;
			out.updatesDropped = trace.updatesDropped;
		}
		const auto deg = [](double a_radians) { return a_radians * kDegrees; };
		out.renders =
			"ms,snapshot,history_break,outcome,lock,lock_now,why,camera_state,third,free,mounted,menu_owns,consumed_x,consumed_y,totals_x,totals_y,"
			"pending_x,pending_y,yaw_per_count,pitch_per_count,lag_yaw_deg,lag_pitch_deg,yaw_deg,pitch_deg,pitch_at_limit\n";
		for (const auto& r : renders)
			out.renders += fmt::format(
				"{:.3f},{},{:d},{},{},{},{},{},{:d},{:d},{:d},{:d},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.8f},{:.8f},{:.4f},{:.4f},{:.4f},{:.4f},{:d}\n",
				r.ms, r.snapshot, r.historyBreak, OutcomeName(r.outcome), LockName(r.lock), LockName(r.lockNow), WhyNames(r.why), CameraStateName(r.cameraState),
				r.third, r.free, r.mounted, r.menuOwns, r.consumed.x, r.consumed.y, r.totals.x, r.totals.y, r.totals.x - r.consumed.x, r.totals.y - r.consumed.y,
				r.yawPerCount, r.pitchPerCount, deg(r.lagYaw), deg(r.lagElevation), deg(r.yaw), deg(r.elevation), r.pitchAtLimit);
		out.applies =
			"ms,turned,why,camera_state,third,free,unlocked,mounted,counts_x,counts_y,yaw_asked_deg,pitch_asked_deg,yaw_deg,pitch_deg,yaw_after_deg,"
			"pitch_after_deg\n";
		for (const auto& a : applies)
			out.applies += fmt::format("{:.3f},{:d},{},{},{:d},{:d},{:d},{:d},{:.2f},{:.2f},{:.4f},{:.4f},{:.4f},{:.4f},{:.4f},{:.4f}\n", a.ms, a.turned,
				WhyNames(a.why), CameraStateName(a.cameraState), a.third, a.free, a.unlocked, a.mounted, a.counts.x, a.counts.y, deg(a.yawAsked),
				deg(a.elevationAsked), deg(a.yaw), deg(a.elevation), deg(a.yawAfter), deg(a.elevationAfter));
		out.updates =
			"ms,snapshot,history_break,lock,why,camera_state,follows,third,free,unlocked,mounted,orbit,consumed_x,consumed_y,yaw_deg,pitch_deg,"
			"camera_yaw_deg,camera_pitch_deg,yaw_per_count,pitch_per_count,game_turn_run,game_turn_step_yaw_deg,game_turn_step_pitch_deg\n";
		for (const auto& u : updates) {
			const auto& b = u.block;
			out.updates += fmt::format("{:.3f},{},{:d},{},{},{},{:d},{:d},{:d},{:d},{:d},{:d},{:.2f},{:.2f},{:.4f},{:.4f},{:.4f},{:.4f},{:.8f},{:.8f},{},{:.4f},{:.4f}\n",
				u.ms, u.snapshot, u.historyBreak, LockName(b.lock), WhyNames(b.lockWhy), CameraStateName(b.cameraState), b.follows, b.thirdPerson, b.freeRotation,
				b.yawUnlocked, b.mounted, b.orbit, b.consumed.x, b.consumed.y, deg(b.yaw), deg(b.elevation), deg(b.cameraYaw), deg(b.cameraElevation),
				b.yawPerCount, b.pitchPerCount, b.gameTurnRun, deg(b.gameTurnStep[0]), deg(b.gameTurnStep[1]));
		}
		return out;
	}

	std::string Report(bool a_hooks)
	{
		std::string text = "Camera Latency Fix: late look\n";
		const auto section = [&](std::string_view a_name) { text += fmt::format("\n[{}]\n", a_name); };
		const auto line = [&](std::string a_line) { text += a_line + '\n'; };

		const auto& feature = globals::features::cameraLatencyFix;
		const auto& settings = feature.settings;
		section("settings (as adopted)");
		line(fmt::format("loaded {}, native renderer requested {}, early poll {}, late look {}, unlock third-person yaw {}, raw input {}", feature.loaded,
			RenderGraph::Engine::Native::Requested(), settings.EarlyPoll.Adopted(), settings.LateLook.Adopted(), settings.UnlockThirdPersonYaw.Adopted(),
			settings.RawInput.Adopted()));
		line(fmt::format("installed: early poll {}, input tap {}; True Directional Movement loaded {}, third-person yaw unlocked {}", UpdateChain::Installed(),
			InputTap::Installed(), TrueDirectionalMovementLoaded(), YawUnlocked()));

		section("late look (since start)");
		line(StatsLine(GetStats()));

		const auto chain = UpdateChain::GetStats();
		section("early poll (since start)");
		line(fmt::format("early polls {}, after the player's update {}, Poll controls jobs skipped {}, polled {}; PlayerCharacter::Update calls {}", chain.earlyPolls, chain.lanePolls, chain.jobSkips,
			chain.jobPolls, chain.playerUpdates));

		if (InputTap::Installed()) {
			const auto input = Input::Thread::GetStats();
			const char* source = "not running";
			if (input.source == Input::Thread::Source::RawInput)
				source = "Raw Input";
			else if (input.source == Input::Thread::Source::DirectInput)
				source = input.bySetting ? "DirectInput (setting)" : "DirectInput (fallback)";
			const auto tap = InputTap::GetStats();
			const auto consumed = InputTap::Consumed();
			const auto read = InputTap::Read();
			section("input (since start)");
			line(fmt::format(
				"mouse source {}; Raw Input reports {}, registration lost {}, DirectInput reads {}; gamepad {}, polls {}; cursor confined {} "
				"({} times, released {})",
				source, input.reports, input.registrationLost, input.fallbackReads, input.padConnected ? "connected" : "none", input.padPolls, input.clipped,
				input.clips, input.clipReleases));
			line(fmt::format("tap: game reads {}, render reads {}, polls with a gamepad gain {}; counts read ({:.1f}, {:.1f}), consumed by the game ({:.1f}, {:.1f})",
				tap.gameReads, tap.renderReads, tap.padPolls, read.x, read.y, consumed.x, consumed.y));
		}

		section("game look settings (the last update CS turned the camera)");
		{
			auto& diagnostics = GameDiagnostics();
			std::scoped_lock lock(diagnostics.mutex);
			if (!diagnostics.haveGains)
				line("none: CS has not turned the camera yet");
			else {
				const auto& g = diagnostics.gains;
				float yawPerCount = 0.0f, pitchPerCount = 0.0f;
				Gains(g, yawPerCount, pitchPerCount);
				line(fmt::format(
					"fMouseHeadingSensitivity {:.5f}, fMouseHeadingXScale {:.5f}, fMouseHeadingYScale {:.5f}, fHorseHeadingMovementMult {:.3f}, "
					"bInvertYValues {}, world FOV {:.1f}, mounted {}: yaw {:.8f}, pitch {:.8f} rad a count",
					g.sensitivity, g.xScale, g.yScale, g.horseMult, g.invertY, g.fov, g.mounted, yawPerCount, pitchPerCount));
			}
		}

		section("last snapshot's look state");
		{
			auto& render = Render();
			std::scoped_lock lock(render.statsMutex);
			if (!render.haveSeen)
				line("none: no render has read a look block yet");
			else {
				const auto& b = render.seen;
				line(fmt::format("snapshot {}: lock {} (reasons {}), camera state {}, follows {}, third person {}, free rotation {}, yaw unlocked {}, mounted {}, orbit {}",
					render.seenId, LockName(b.lock), WhyNames(b.lockWhy), CameraStateName(b.cameraState), b.follows, b.thirdPerson, b.freeRotation, b.yawUnlocked,
					b.mounted, b.orbit));
				line(fmt::format(
					"applied through ({:.1f}, {:.1f}); CS's angles yaw {:.3f} deg, elevation {:.3f} deg; snapshot camera yaw {:.3f} deg, elevation {:.3f} deg; "
					"yaw {:.8f}, pitch {:.8f} rad a count; game turn run {}, step ({:.4f}, {:.4f}) deg",
					b.consumed.x, b.consumed.y, b.yaw * kDegrees, b.elevation * kDegrees, b.cameraYaw * kDegrees, b.cameraElevation * kDegrees, b.yawPerCount,
					b.pitchPerCount, b.gameTurnRun, b.gameTurnStep[0] * kDegrees, b.gameTurnStep[1] * kDegrees));
			}
		}

		if (a_hooks) {
			section("hooks");
			for (auto& hookLine : LookHooks::Lines())
				line(std::move(hookLine));
		}
		return text;
	}
}
