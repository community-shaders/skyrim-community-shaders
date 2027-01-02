#pragma once

// The compatibility monitor, which a player can turn on while playing. It finds engine state that another plugin changed where DCLF has
// no hook, and names the references and plugins involved. Its checks must not change what DCLF draws, or when.
// CS_DCLF_DIAGNOSTICS off compiles it out.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Observe/Hooks.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace DCLF::Diagnostics::PlayerParity
{
#if defined(CS_NO_DCLF_DIAGNOSTICS)
	inline constexpr bool kBuilt = false;
#else
	inline constexpr bool kBuilt = true;
#endif

	struct OffenderName
	{
		std::string plugin, lastPlugin, reference;  // lastPlugin: the last one that edits it
	};

	/** @brief Fields that changed with no event, on the objects under one reference. */
	struct Offender
	{
		std::uint32_t form = 0;        // the first owning reference's, 0 above any reference's root
		std::uint32_t references = 1;  // a property or alpha is shared by every instance of its mesh
		std::uint8_t type = 0;         // SceneMirror::kTypeNames, or kEvicted
		std::uint32_t fields = 0;
		std::uint64_t count = 0;  // the probes that found them missed
		std::uint32_t firstFrame = 0, lastFrame = 0;
		std::string example;  // the first difference, as the mirror parity logs it
		OffenderName name{};  // complete once the game thread looked it up
	};

	/** @brief The offender kind besides the mirror's record types: a subtree gone with no detach. */
	inline constexpr std::uint8_t kEvicted = 4;

	/** @brief Since the monitor last started or was cleared, oldest first. */
	struct Offenders
	{
		std::vector<Offender> entries;
		std::uint64_t probes = 0;    // checks since the session started
		std::uint64_t overflow = 0;  // new offenders past the table's limit, counted only
		std::uint32_t sessionFrame = 0;
	};

	/** @brief Subscribes the monitor's own observer. PostPostLoad. */
	void Install();

	/** @brief From the next frame with a probe point. */
	void Request(bool a_on);
	bool Requested();

	/** @brief Turns the monitor's observers on or off as last requested, or on with CS_DCLF_PARITY. Game half, at the mirror's probe point. */
	void TakeRequest();

	/** @brief On while the monitor runs. */
	Arm& Monitor();

	/** @brief On this frame. */
	bool Active();

	/** @brief True once after the monitor started, so its observers drop what they kept while off. Coordinator thread. */
	bool TakeReset();

	/** @brief A missed difference on an object of reference a_form. Coordinator thread. */
	void NoteMissed(const void* a_object, std::uint32_t a_form, std::uint8_t a_type, std::uint32_t a_fields, std::string_view a_example);

	/** @brief Looks up the references of new offenders. Game half, at the mirror's probe point. */
	void NameOffenders();

	/** @brief Publishes the offenders when they changed, applying a pending clear. Coordinator thread, after each mirror check. */
	void NoteCheck();

	/** @brief Any thread. */
	std::shared_ptr<const Offenders> Current();

	/** @brief At the coordinator's next check, or at once while the monitor is off. */
	void Clear();

	struct ReportResult
	{
		bool written = false;
		std::string text;  // the path, or why it was not written
	};
	/** @brief Main or render thread. */
	ReportResult WriteReport(const std::filesystem::path& a_path);

	void DrawPanel();

#if defined(CS_NO_DCLF_DIAGNOSTICS)
	inline void Install() {}
	inline void Request(bool) {}
	inline bool Requested() { return false; }
	inline bool Active() { return false; }
	inline bool TakeReset() { return false; }
	inline void NoteMissed(const void*, std::uint32_t, std::uint8_t, std::uint32_t, std::string_view) {}
	inline void NoteCheck() {}
	inline std::shared_ptr<const Offenders> Current() { return nullptr; }
	inline void Clear() {}
	inline ReportResult WriteReport(const std::filesystem::path&) { return { false, "not written: this build leaves the compatibility monitor out" }; }
	inline void DrawPanel() {}
#endif
}
