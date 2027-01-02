#include "Features/CameraLatencyFix/LateLook.h"

#include "Diagnostics/Capture/Rows.h"
#include "Features/CameraLatencyFix.h"
#include "Features/CameraLatencyFix/LookHooks.h"
#include "Globals.h"
#include "Input/CursorGate.h"
#include "Input/InputThread.h"
#include "Menu.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "Utils/CameraAngles.h"
#include "Utils/Clocks.h"
#include "Utils/ThreadSide.h"

#include <atomic>
#include <cmath>
#include <numbers>
#include <optional>
#include <utility>

namespace CameraLatency::LateLook
{
	namespace
	{
		constexpr float kPi = std::numbers::pi_v<float>;
		constexpr float kDegrees = 180.0f / kPi;
		// The elevation a render turns the camera to at most: the game's own limit (Actor::SetLooking).
		constexpr float kMaxElevation = kPi * 0.5f;

		using LookMath::Wrap;

		std::atomic<bool> g_trueDirectionalMovement{ false };

		/** @brief The game half's state between Applies and captures. Game thread. */
		struct GameSide
		{
			InputTap::TapCounts applied{};  // the tap's consumed counts at the last Apply
			bool lastApplyTurned = false;
			bool yawUnlocked = false;  // Apply keeps free rotation on (not for True Directional Movement, which does so itself)
			// The angles this update's camera was built from (CameraShake). Apply clears it.
			std::optional<LookMath::Angles> cameraBase;
			// Radians Apply turned since the start (CameraSample::gameTurn leaves them out).
			double appliedYaw = 0.0, appliedElevation = 0.0;
		};

		GameSide& Game()
		{
			static GameSide game;
			return game;
		}

		// OnPollLookOwner. Game poll writes, any thread reads.
		std::atomic<bool> g_menuOwnsLook{ true };

		/** @brief What decides who gets look input. */
		struct InputOwners
		{
			std::uint32_t menus = 0, contexts = 0, topContext = 0;
			bool valid = false;

			bool operator==(const InputOwners&) const = default;
		};

		InputOwners ReadOwners()
		{
			const auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
			const auto* controlMap = RE::ControlMap::GetSingleton();
			if (!ui || !controlMap)
				return {};
			const auto& stack = controlMap->GetRuntimeData().contextPriorityStack;
			return { ui->menuStack.size(), stack.size(), stack.empty() ? 0u : static_cast<std::uint32_t>(stack.back()), true };
		}

		// The owners at the last poll whose mouse counts or stick the game took as look. Game poll.
		InputOwners g_cameraOwners{};

		/** @brief Whether the poll hook gives the game no events now. Any thread. */
		bool UiTakesInput()
		{
			const auto* menu = globals::menu;
			return menu && menu->SwallowsGameInput() && !menu->PreviewFliesPublished();
		}

		/** @brief The last poll's owner was a menu, or CS's UI takes input now. Any thread. */
		bool MenuOwnsLook()
		{
			return g_menuOwnsLook.load(std::memory_order_acquire) || UiTakesInput();
		}

		// RE::CameraState on flat runtimes.
		std::string CameraStateName(std::uint8_t a_state)
		{
			static constexpr std::string_view kNames[] = { "first-person", "auto-vanity", "vats", "free", "iron-sights", "furniture", "transition", "tween",
				"animated", "third-person", "mount", "bleedout", "dragon" };
			if (a_state == kNoCameraState)
				return "none";
			return a_state < std::size(kNames) ? std::string(kNames[a_state]) : fmt::format("state {}", a_state);
		}

		std::string WhyNames(std::uint32_t a_why)
		{
			static constexpr std::pair<std::uint32_t, std::string_view> kNames[] = { { kWhyNotWorldFrame, "not-world-frame" }, { kWhyPaused, "paused" },
				{ kWhyNoView, "no-view" }, { kWhyMenuOwnsLook, "menu-owns-look" }, { kWhyUiTakesInput, "cs-ui-takes-input" },
				{ kWhyConsoleOrDialogue, "console-or-dialogue" }, { kWhyNotApplied, "not-applied" }, { kWhyNoCamera, "no-camera" },
				{ kWhyCameraState, "camera-state" }, { kWhyKillMove, "kill-move" }, { kWhyAnimCam, "anim-cam" }, { kWhyHeadingHeld, "heading-held" }, { kWhyNoControls, "no-controls" },
				{ kWhyInputBlocked, "input-blocked" }, { kWhyLookingDisabled, "looking-disabled" }, { kWhyZoom, "zoom" }, { kWhyOff, "off" } };
			std::string text;
			for (const auto& [bit, name] : kNames)
				if (a_why & bit)
					text += (text.empty() ? "" : "|") + std::string(name);
			return text.empty() ? "-" : text;
		}

		using ::Diagnostics::Capture::Rows;

		double Now() { return Rows::Ms(Util::ClockNs()); }
		double Degrees(double a_radians) { return a_radians * kDegrees; }

		Rows renderRows{ "late-look/renders.csv",
			"ms,snapshot,history_break,outcome,menu_owns,totals_x,totals_y,pending_x,pending_y,lag_yaw_deg,lag_pitch_deg,yaw_deg,pitch_deg,pitch_at_limit",
			"  A row per render: what it turned its snapshot's camera by. updates.csv has the snapshot's row." };
		Rows applyRows{ "late-look/applies.csv",
			"ms,why,camera_state,third,free,unlocked,mounted,counts_x,counts_y,yaw_asked_deg,pitch_asked_deg,yaw_deg,pitch_deg,yaw_after_deg,pitch_after_deg",
			"  A row per update of the player: the look input CS applied, or in why, what left it to the game." };
		Rows updateRows{ "late-look/updates.csv",
			"ms,snapshot,why,camera_state,follows,third,free,unlocked,mounted,orbit,consumed_x,consumed_y,yaw_deg,pitch_deg,camera_yaw_deg,"
			"camera_pitch_deg,base_yaw_deg,base_pitch_deg,yaw_per_count,pitch_per_count,game_turn_yaw_deg,game_turn_pitch_deg",
			"  A row per snapshot: the camera's look state, and in why, what keeps the renders from turning it." };

		struct RenderRow
		{
			std::uint64_t snapshot = 0;
			bool historyBreak = false;
			bool menuOwns = false;
			InputTap::TapCounts totals{}, pending{};  // every count so far, and those the snapshot's camera lacks
			LookMath::Turn turn{};
		};

		void Record(const RenderRow& a_row, std::string_view a_outcome)
		{
			if (!Rows::Active())
				return;
			const auto& [lag, total, atLimit] = a_row.turn;
			renderRows.Add(fmt::format("{:.3f},{},{:d},{},{:d},{:.2f},{:.2f},{:.2f},{:.2f},{:.4f},{:.4f},{:.4f},{:.4f},{:d}", Now(), a_row.snapshot, a_row.historyBreak,
				a_outcome, a_row.menuOwns, a_row.totals.x, a_row.totals.y, a_row.pending.x, a_row.pending.y, Degrees(lag.yaw), Degrees(lag.elevation),
				Degrees(total.yaw), Degrees(total.elevation), atLimit));
		}

		struct ApplyRow
		{
			std::uint32_t why = 0;
			std::uint8_t cameraState = kNoCameraState;
			bool third = false, free = false, unlocked = false, mounted = false;
			InputTap::TapCounts counts{};
			LookMath::Angles asked{};   // the counts times the gains
			LookMath::Angles turned{};  // how far the camera's angles moved (the pitch limit can hold it)
			LookMath::Angles after{};
		};

		void Record(const ApplyRow& a_row)
		{
			if (!Rows::Active())
				return;
			applyRows.Add(fmt::format("{:.3f},{},{},{:d},{:d},{:d},{:d},{:.2f},{:.2f},{:.4f},{:.4f},{:.4f},{:.4f},{:.4f},{:.4f}", Now(), WhyNames(a_row.why),
				CameraStateName(a_row.cameraState), a_row.third, a_row.free, a_row.unlocked, a_row.mounted, a_row.counts.x, a_row.counts.y,
				Degrees(a_row.asked.yaw), Degrees(a_row.asked.elevation), Degrees(a_row.turned.yaw), Degrees(a_row.turned.elevation), Degrees(a_row.after.yaw),
				Degrees(a_row.after.elevation)));
		}

		void Record(const LookCamera& a_block, const Snapshot::CameraSample& a_sample)
		{
			if (!Rows::Active())
				return;
			const auto& b = a_block;
			const auto& camera = a_sample.view.rotation.entry;
			const bool third = b.Follows() && a_sample.mode == Snapshot::CameraMode::ThirdPerson;
			updateRows.Add(fmt::format("{:.3f},{},{},{},{:d},{:d},{:d},{:d},{:d},{:d},{:.2f},{:.2f},{:.4f},{:.4f},{:.4f},{:.4f},{:.4f},{:.4f},{:.8f},{:.8f},{:.4f},{:.4f}",
				Now(), a_sample.id, WhyNames(b.lockWhy), CameraStateName(b.cameraState), b.Follows(), third, a_sample.freeRotation, third && YawUnlocked(),
				a_sample.mounted, third && a_sample.hasPivot, b.consumed.x, b.consumed.y, Degrees(b.look.yaw), Degrees(b.look.elevation),
				Degrees(Util::CameraAngles::Heading(camera)), Degrees(Util::CameraAngles::Elevation(camera)), Degrees(b.base.yaw), Degrees(b.base.elevation),
				b.yawPerCount, b.pitchPerCount, Degrees(a_sample.gameTurn[0]), Degrees(a_sample.gameTurn[1])));
		}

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

		float PollDelta()
		{
			// The Poll controls job's frame delta (SE 523661, AE 410200): the one PlayerControls divides mouse x by.
			static REL::Relocation<float*> delta{ REL::RelocationID(523661, 410200) };
			return std::max(*delta, 1e-4f);
		}

		/** @brief Radians of heading and elevation a count of x and y, by the game's own formulas. */
		void Gains(const LookGains& a_gains, float& a_yawPerCount, float& a_pitchPerCount)
		{
			const float horse = a_gains.mounted ? a_gains.horseMult : 1.0f;
			// PlayerCamera::ApplyPitchInput: the pitch moves by the looking speed times the look vector's y, less while zoomed in.
			const float fov = a_gains.fov > 0.0f && a_gains.fov < a_gains.defaultFov ? a_gains.fov / a_gains.defaultFov : 1.0f;
			// The look vector's x is counts * sensitivity * x scale over the poll's delta, and the game integrates it over the update.
			a_yawPerCount = a_gains.sensitivity * a_gains.xScale * horse * a_gains.headingSpeed;
			// Mouse down raises the pitch angle (looks down) unless inverted; elevation is up.
			a_pitchPerCount = -(a_gains.invertY ? -1.0f : 1.0f) * a_gains.sensitivity * a_gains.yScale * horse * a_gains.lookingSpeed * fov;
		}

		/** @brief What look input turns now. */
		struct LookTarget
		{
			RE::PlayerCharacter* player = nullptr;
			RE::NiPointer<RE::Actor> actor;         // the camera's target: the player, their mount, or whom a script or the console chose
			RE::ThirdPersonState* third = nullptr;  // third person or mounted
			std::uint8_t cameraState = kNoCameraState;
			bool mounted = false;  // the target is the player's mount

			bool Free() const { return third && third->freeRotationEnabled; }
		};

		/** @brief ReadGains with the horizontal speed of what look input turns now. Game thread. */
		LookGains ReadGains(const LookTarget& a_target)
		{
			auto gains = LateLook::ReadGains();
			gains.mounted = a_target.mounted;
			if (a_target.third && (a_target.Free() || gains.mounted)) {
				// ThirdPersonState's and HorseCameraState's HandleLookInput: the camera turns around its target.
				gains.headingSpeed = gains.freeRotationSpeed;
			} else {
				// The movement agent turns the player at the current movement type's speed. A drawn bow, a sprint and the beast forms have their own.
				RE::Movement::MaxSpeeds speeds{};
				a_target.player->AsActorState()->DoGetCurrentMaxSpeeds(speeds);
				gains.headingSpeed = speeds.speeds[RE::Movement::SPEED_DIRECTIONS::kRotations][RE::Movement::MaxSpeeds::kRun];
			}
			return gains;
		}

		/** @brief The MovementControllerNPC::movementMode values in which the player's controls turn the player. */
		enum MovementMode : std::uint32_t
		{
			kMovedByControls = 1,
			kAnimatedTurnedByControls = 5,  // bAllowRotation: most power attacks
		};

		/**
		* @brief Whether the game would turn the player's heading by look input now. In other movement modes an animation, a package or a plugin
		* turns the player, and the controller does not run for a body that is ragdolled, paralysed or dead. In a seat, first person turns
		* the head within the seat's limit instead (the test of FirstPersonState::Update). Game thread.
		*/
		bool LookTurnsHeading(const RE::PlayerCharacter& a_player, bool a_firstPerson)
		{
			const auto* movement = a_player.GetActorRuntimeData().movementController.get();
			if (!movement || (movement->movementMode != kMovedByControls && movement->movementMode != kAnimatedTurnedByControls))
				return false;
			if (a_player.IsInRagdollState())
				return false;
			const auto& flags = a_player.GetPlayerFlags();
			const bool seated = a_player.AsActorState()->GetSitSleepState() == RE::SIT_SLEEP_STATE::kIsSitting || flags.aiControlledToPos ||
			                    flags.aiControlledFromPos || flags.aiControlledPackage;
			return !a_firstPerson || !seated;
		}

		bool InState(const RE::PlayerCamera& a_camera, RE::CameraState a_state)
		{
			return a_camera.IsCurrentState(a_state, a_state);
		}

		/** @brief LockWhy bits by the game's state alone. a_target gets the camera's target. Game thread. */
		std::uint32_t GameReasons(LookTarget& a_target)
		{
			std::uint32_t why = 0;
			if (g_menuOwnsLook.load(std::memory_order_acquire))
				why |= kWhyMenuOwnsLook;
			if (UiTakesInput())
				why |= kWhyUiTakesInput;
			if (auto* ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton()); ui && (ui->IsMenuOpen(RE::Console::MENU_NAME) || ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME)))
				why |= kWhyConsoleOrDialogue;
			auto* camera = CS_ENGINE_READ(Camera, RE::PlayerCamera::GetSingleton());
			a_target.player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
			if (camera && a_target.player)
				a_target.actor = camera->cameraTarget.get();
			if (!camera || !a_target.player || !camera->currentState || !a_target.actor)
				why |= kWhyNoCamera;
			else {
				a_target.cameraState = static_cast<std::uint8_t>(camera->currentState->id);
				const bool first = InState(*camera, RE::CameraState::kFirstPerson);
				const bool third = InState(*camera, RE::CameraState::kThirdPerson) || InState(*camera, RE::CameraState::kMount);
				if (!first && !third)
					why |= kWhyCameraState;
				if (a_target.player->IsInKillMove())
					why |= kWhyKillMove;
				if (third) {
					a_target.third = static_cast<RE::ThirdPersonState*>(camera->currentState.get());
					if (a_target.third->toggleAnimCam)
						why |= kWhyAnimCam;
				}
				if (a_target.actor.get() != a_target.player) {
					RE::NiPointer<RE::Actor> mount;
					a_target.mounted = InState(*camera, RE::CameraState::kMount) || (a_target.player->GetMount(mount) && mount == a_target.actor);
					// SetCameraTarget or the console's `tc`: the game steers that actor itself.
					if (!a_target.mounted)
						why |= kWhyHeadingHeld;
				}
				// These turn the camera around its target, whatever moves that.
				const bool around = a_target.mounted || a_target.Free() || (third && YawUnlocked());
				if ((first || third) && !around && !LookTurnsHeading(*a_target.player, first))
					why |= kWhyHeadingHeld;
			}
			const auto* controls = RE::PlayerControls::GetSingleton();
			const auto* controlMap = RE::ControlMap::GetSingleton();
			if (!controls || !controlMap)
				why |= kWhyNoControls;
			else {
				// First person has no such mode.
				if (a_target.third && controls->data.fovSlideMode)
					why |= kWhyZoom;
				if (controls->GetRuntimeData().blockPlayerInput)
					why |= kWhyInputBlocked;
				if (!controlMap->IsLookingControlsEnabled())
					why |= kWhyLookingDisabled;
			}
			return why;
		}

		/** @brief The camera's angles by CS's reckoning: the target's, with free rotation added as ThirdPersonState::UpdateRotation does. */
		LookMath::Angles TargetAngles(const LookTarget& a_target)
		{
			const auto& angle = a_target.actor->data.angle;
			float heading = angle.z, pitch = angle.x;
			if (a_target.mounted && a_target.third) {
				// HorseCameraState::UpdateRotation adds freeRotation.x whether or not free rotation is on. Its pitch is freeRotation.y negated,
				// which HandleLookInput sets from the mount's pitch.
				heading += a_target.third->freeRotation.x;
			} else if (a_target.Free()) {
				heading += a_target.third->freeRotation.x;
				pitch -= a_target.third->freeRotation.y;
			}
			return { Wrap(heading), -pitch };
		}

		/** @brief Ends the yaw unlock: turns the target to where the camera looks, so the picture stays, and free rotation off. Game thread. */
		void ReleaseYaw(const LookTarget& a_target)
		{
			auto* camera = CS_ENGINE_READ(Camera, RE::PlayerCamera::GetSingleton());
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
		* @brief PlayerCamera::ApplyCameraShake, which the first- and third-person states call once their rotation is built. Keeps the look
		* angles that rotation stands for. First person's rotation also has the animated camera node's turn in it, so its angles come from the
		* heading of the first-person 3D, as its last update took it from the player, and the player's pitch. Main thread, in PlayerCamera::Update.
		*/
		struct CameraShake
		{
			static RE::NiQuaternion* thunk(RE::PlayerCamera* a_camera, RE::NiQuaternion* a_out, const RE::NiQuaternion* a_rotation)
			{
				ThreadSide::ExpectGame("Camera Latency Fix's camera base");
				auto& base = Game().cameraBase;
				// A transition between states updates both of them and draws neither's rotation.
				if (InState(*a_camera, RE::CameraState::kThirdPerson) || InState(*a_camera, RE::CameraState::kMount))
					base = LookMath::OfQuaternion(a_rotation->w, a_rotation->x, a_rotation->y, a_rotation->z);
				else if (InState(*a_camera, RE::CameraState::kFirstPerson)) {
					const auto* player = RE::PlayerCharacter::GetSingleton();
					if (const auto* root = player ? player->Get3D(true) : nullptr) {
						const auto& r = root->world.rotate.entry;
						base = LookMath::Angles{ std::atan2(r[0][1], r[1][1]), -player->data.angle.x };
					}
				}
				return func(a_camera, a_out, a_rotation);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief ThirdPersonState::SetFreeRotationMode (vtable slot 0xD). The game ends free rotation when a weapon is drawn or the player moves,
		* turning the player to the camera. While the yaw is unlocked it sees free rotation off, so it has nothing to end, and the turn and mode
		* are put back after the call. The call always goes on, so another plugin's hook runs. Main thread, in PlayerCamera::Update.
		*/
		struct FreeRotationMode
		{
			static void thunk(RE::ThirdPersonState* a_state, bool a_weaponSheathed)
			{
				ThreadSide::ExpectGame("Camera Latency Fix's free rotation");
				// PlayerCamera::Update also asks this state while another one is current.
				if (!Game().yawUnlocked || !a_state->freeRotationEnabled)
					return func(a_state, a_weaponSheathed);
				const auto turn = a_state->freeRotation;
				a_state->freeRotationEnabled = false;
				func(a_state, a_weaponSheathed);
				a_state->freeRotation = turn;
				a_state->freeRotationEnabled = true;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void Capture(Snapshot::Builder& a_builder)
		{
			ThreadSide::ExpectGame("Camera Latency Fix's look capture");
			const auto& snapshot = a_builder.Built();
			const auto& game = Game();
			LookCamera block;
			LookTarget target;
			block.lockWhy = GameReasons(target);
			block.cameraState = target.cameraState;
			auto& sample = a_builder.GameSample();
			if (snapshot.kind != Snapshot::FrameKind::World)
				block.lockWhy |= kWhyNotWorldFrame;
			if (snapshot.menus.paused)
				block.lockWhy |= kWhyPaused;
			if (!sample.view.valid)
				block.lockWhy |= kWhyNoView;
			if (!game.lastApplyTurned)
				block.lockWhy |= kWhyNotApplied;
			if (!globals::features::cameraLatencyFix.lateLook.Adopted())
				block.lockWhy |= kWhyOff;
			if (block.Follows()) {
				block.consumed = game.applied;
				Gains(ReadGains(target), block.yawPerCount, block.pitchPerCount);
				block.look = TargetAngles(target);
				const auto& rotation = sample.view.rotation.entry;
				const LookMath::Angles camera{ Util::CameraAngles::Heading(rotation), Util::CameraAngles::Elevation(rotation) };
				// No base when another mod builds the camera: then all of it counts as lag.
				block.base = game.cameraBase.value_or(camera);
				// What the game put on top counts as its turning, since the drawn camera keeps it.
				const auto added = LookMath::Added(camera, block.base);
				sample.followsLook = true;
				sample.freeRotation = target.Free();
				sample.mounted = target.mounted;
				sample.gameTurn = { block.look.yaw + added.yaw - game.appliedYaw, block.look.elevation + added.elevation - game.appliedElevation };
			}
			Record(block, sample);
			a_builder.Set(block);
		}

		constexpr std::string_view kCorrected = "corrected";

		/** @brief Sets a_row's turn (Correction). Returns the row's outcome: kCorrected when the camera turns. */
		std::string_view FindTurn(const Snapshot::FrameSnapshot& a_snapshot, float a_placedElevation, RenderRow& a_row)
		{
			const auto* block = a_snapshot.Block<LookCamera>();
			if (!block)
				return "no block";
			// The block can be older than the frame, so the frame's own menu state locks it too.
			if (!block->Follows() || a_snapshot.kind != Snapshot::FrameKind::World || a_snapshot.menus.paused)
				return "locked";
			if (a_row.historyBreak)
				return "history reset";
			// While a menu or CS's UI owns the mouse, only the counts taken before it did turn the camera.
			a_row.totals = a_row.menuOwns ? InputTap::Consumed() : InputTap::Read();
			a_row.pending = { a_row.totals.x - block->consumed.x, a_row.totals.y - block->consumed.y };
			const LookMath::Angles input{ static_cast<float>(a_row.pending.x) * block->yawPerCount, static_cast<float>(a_row.pending.y) * block->pitchPerCount };
			a_row.turn = LookMath::TurnOf(block->look, block->base, input, a_placedElevation, kMaxElevation);
			const auto& total = a_row.turn.total;
			return std::abs(total.yaw) < 1e-6f && std::abs(total.elevation) < 1e-6f ? "no input" : kCorrected;
		}
	}

	LookGains ReadGains()
	{
		static const std::pair<RE::Setting*, float LookGains::*> floats[] = { { FindSetting("fMouseHeadingSensitivity:Controls"), &LookGains::sensitivity },
			{ FindSetting("fMouseHeadingXScale:Controls"), &LookGains::xScale }, { FindSetting("fMouseHeadingYScale:Controls"), &LookGains::yScale },
			{ FindSetting("fHorseHeadingMovementMult:Controls"), &LookGains::horseMult }, { FindSetting("fLookingSpeed:Camera"), &LookGains::lookingSpeed },
			{ FindSetting("fDefaultWorldFOV:Display"), &LookGains::defaultFov }, { FindSetting("fFreeRotationSpeed:Camera"), &LookGains::freeRotationSpeed } };
		static const RE::Setting* invertY = FindSetting("bInvertYValues:Controls");
		LookGains gains;
		for (const auto& [setting, gain] : floats)
			if (setting)
				gains.*gain = setting->GetFloat();
		if (invertY)
			gains.invertY = invertY->GetBool();
		// PlayerCamera::worldFOV leaves out an animated zoom.
		gains.fov = Util::GetGameWorldFOVDegrees();
		const auto* player = RE::PlayerCharacter::GetSingleton();
		gains.mounted = player && player->IsOnMount();
		return gains;
	}

	bool Install()
	{
		g_trueDirectionalMovement.store(GetModuleHandleW(L"TrueDirectionalMovement.dll") != nullptr, std::memory_order_release);
		stl::detour_thunk<CameraShake>(REL::RelocationID(49896, 50829));
		if (!CameraShake::func.address())
			return false;
		if (!TrueDirectionalMovementLoaded())
			stl::write_vfunc<0xD, FreeRotationMode>(RE::VTABLE_ThirdPersonState[0]);
		Snapshot::RegisterCapture(&Capture);
		logger::info("[CameraLatencyFix] late look: the look capture is registered{}",
			TrueDirectionalMovementLoaded() ? "; True Directional Movement is loaded: third person's yaw is unlocked" : "");
		return true;
	}

	std::vector<LookHooks::OwnHook> OwnHooks()
	{
		std::vector<LookHooks::OwnHook> hooks;
		if (CameraShake::func.address())
			hooks.push_back({ "PlayerCamera::ApplyCameraShake (entry)", REL::RelocationID(49896, 50829).address(), false, CameraShake::func.address() });
		if (FreeRotationMode::func.address()) {
			const auto vtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE_ThirdPersonState[0] }.address();
			hooks.push_back({ "ThirdPersonState::SetFreeRotationMode (vtable slot 0xD)", vtable + 0xD * sizeof(std::uintptr_t), true, FreeRotationMode::func.address() });
		}
		return hooks;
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
		ThreadSide::ExpectGame("Camera Latency Fix's look application");
		auto& game = Game();
		const auto now = InputTap::Consumed();
		ApplyRow row;
		row.counts = { now.x - game.applied.x, now.y - game.applied.y };
		game.applied = now;
		game.lastApplyTurned = false;
		game.cameraBase.reset();
		LookTarget target;
		row.why = GameReasons(target);
		row.cameraState = target.cameraState;
		const bool lateLook = globals::features::cameraLatencyFix.lateLook.Adopted();
		// Another actor is the camera's target: free rotation would circle the camera and not turn that actor. The target isn't turned to the
		// camera, whose direction was the player's.
		if (game.yawUnlocked && target.third && target.actor && target.actor.get() != target.player && !target.mounted) {
			game.yawUnlocked = false;
			target.third->freeRotation = {};
			target.third->freeRotationEnabled = false;
		}
		// Only when the camera is the game's to turn again.
		if (game.yawUnlocked && !row.why && !(lateLook && YawUnlocked())) {
			game.yawUnlocked = false;
			ReleaseYaw(target);
		}
		if (!lateLook)
			row.why |= kWhyOff;
		if (row.why) {
			Record(row);
			return;
		}
		// From here no one else may turn the camera by this poll's look vector.
		RE::PlayerControls::GetSingleton()->data.lookInputVec = {};
		auto* third = target.third;
		const bool mounted = target.mounted;
		// The horse camera keeps its own yaw offset, so there is nothing to free.
		if (third && !mounted && YawUnlocked()) {
			third->freeRotationEnabled = true;  // kept on by FreeRotationMode
			game.yawUnlocked = !TrueDirectionalMovementLoaded();
		}
		const auto gains = ReadGains(target);
		float yawPerCount = 0.0f, pitchPerCount = 0.0f;
		Gains(gains, yawPerCount, pitchPerCount);
		if (static bool s_logged = false; !std::exchange(s_logged, true))
			logger::info(
				"[CameraLatencyFix] the game's look settings: fMouseHeadingSensitivity {:.5f}, fMouseHeadingXScale {:.5f}, fMouseHeadingYScale {:.5f}, "
				"fHorseHeadingMovementMult {:.3f}, bInvertYValues {}, fLookingSpeed {:.3f}, world FOV {:.1f} of {:.1f}, turning speed {:.3f} rad/s, mounted {}: "
				"yaw {:.8f}, pitch {:.8f} rad a count",
				gains.sensitivity, gains.xScale, gains.yScale, gains.horseMult, gains.invertY, gains.lookingSpeed, gains.fov, gains.defaultFov, gains.headingSpeed,
				gains.mounted, yawPerCount, pitchPerCount);
		row.third = third != nullptr;
		row.free = target.Free();
		row.unlocked = row.third && YawUnlocked();
		row.mounted = mounted;
		row.asked.yaw = static_cast<float>(row.counts.x) * yawPerCount;
		row.asked.elevation = static_cast<float>(row.counts.y) * pitchPerCount;
		const auto before = TargetAngles(target);
		auto* actor = target.actor.get();
		if (row.asked.yaw != 0.0f) {
			// The horse camera's HandleLookInput (slot 0xF) always turns the camera around the mount, not the mount.
			if (row.free || (mounted && third))
				third->freeRotation.x += row.asked.yaw;
			else
				actor->SetHeading(actor->data.angle.z + row.asked.yaw);
		}
		if (row.asked.elevation != 0.0f) {
			// The horse camera's HandleLookInput sets freeRotation.y from the mount's pitch, so a rider's pitch goes to the mount.
			if (row.free && !mounted) {
				// HandleLookInput's limit: the camera's pitch, the target's less freeRotation.y, stays within 90 degrees.
				const float pitch = actor->data.angle.x;
				third->freeRotation.y = std::clamp(third->freeRotation.y + row.asked.elevation, pitch - kPi * 0.5f, pitch + kPi * 0.5f);
			} else {
				// As PlayerCamera::ApplyPitchInput. SetLooking clamps, and a rider looks where the mount does.
				actor->SetLooking(actor->data.angle.x - row.asked.elevation);
				if (mounted)
					target.player->SetLooking(actor->data.angle.x);
			}
		}
		row.after = TargetAngles(target);
		row.turned = { Wrap(row.after.yaw - before.yaw), row.after.elevation - before.elevation };
		game.appliedYaw += row.turned.yaw;
		game.appliedElevation += row.turned.elevation;
		game.lastApplyTurned = true;
		Record(row);
	}

	void OnPollDispatched(RE::InputEvent* const* a_events)
	{
		if (!globals::features::cameraLatencyFix.hooksInstalled || !a_events)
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
			InputTap::ConsumePad({}, PollDelta());
			return;
		}
		// The stick's look vector is a rate integrated over the update, like mouse x over the poll's delta. So the inverse of LookHandler's
		// scaling gives the counts that turn as far.
		const auto gains = ReadGains();
		const float horse = gains.mounted ? gains.horseMult : 1.0f;
		const auto& look = controls->data.lookInputVec;
		const double x = look.x * PollDelta() / std::max(gains.sensitivity * gains.xScale * horse, 1e-6f);
		const double y = -look.y * (gains.invertY ? -1.0 : 1.0) / std::max(gains.sensitivity * gains.yScale * horse, 1e-6f);
		InputTap::ConsumePad({ x, y }, PollDelta());
	}

	void OnPollLookOwner(bool a_uiTook)
	{
		if (!globals::features::cameraLatencyFix.hooksInstalled)
			return;
		bool menu = true;
		if (!a_uiTook) {
			const auto owners = ReadOwners();
			// PlayerControls clears the look vector at every dispatch, and LookHandler sets it only when the game takes look input. So a look
			// vector means the camera got this poll's input, from whichever device.
			const auto* controls = RE::PlayerControls::GetSingleton();
			if (controls && (controls->data.lookInputVec.x != 0.0f || controls->data.lookInputVec.y != 0.0f)) {
				menu = false;
				g_cameraOwners = owners;
			} else if (!InputTap::LastReadMoved()) {
				menu = !owners.valid || owners != g_cameraOwners;
			}
		}
		if (menu)
			InputTap::DropLastRead();
		g_menuOwnsLook.store(menu, std::memory_order_release);
	}

	std::optional<LookMath::Angles> Correction(const Snapshot::FrameSnapshot& a_snapshot, bool a_historyBreak, float a_placedElevation)
	{
		RenderRow row{ .snapshot = a_snapshot.id, .historyBreak = a_historyBreak, .menuOwns = MenuOwnsLook() };
		const auto outcome = FindTurn(a_snapshot, a_placedElevation, row);
		Record(row, outcome);
		return outcome == kCorrected ? std::optional(row.turn.total) : std::nullopt;
	}

	std::string Report()
	{
		const auto& feature = globals::features::cameraLatencyFix;
		const auto& settings = feature.settings;
		const auto input = Input::Thread::Read();
		const char* source = "not running";
		if (input.source == Input::Thread::Source::RawInput)
			source = "Raw Input";
		else if (input.source == Input::Thread::Source::DirectInput)
			source = input.bySetting ? "DirectInput (setting)" : "DirectInput (fallback)";
		auto text = fmt::format(
			"Camera Latency Fix: installed {}\n"
			"Settings as adopted: late look {}, unlock third-person yaw {}, raw input {}\n"
			"True Directional Movement loaded {}, third-person yaw unlocked {}\n"
			"Mouse source {}; Raw Input reports {}, registration lost {}, DirectInput reads {}; gamepad {}, polls {}; cursor confined {}\n",
			feature.hooksInstalled, feature.lateLook.Adopted(), settings.UnlockThirdPersonYaw.Adopted(), settings.RawInput.Adopted(), TrueDirectionalMovementLoaded(), YawUnlocked(),
			source, input.reports, input.registrationLost, input.fallbackReads, input.padConnected ? "connected" : "none", input.padPolls, Input::CursorGate::Confined());
		if (feature.hooksInstalled) {
			text += "\n[hooks]\n";
			for (const auto& line : LookHooks::Lines())
				text += line + '\n';
		}
		return text;
	}
}
