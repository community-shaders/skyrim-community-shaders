#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace RE
{
	class BSGeometry;
	class TESObjectREFR;
}

namespace SceneRenderer::WriterPublish
{
	struct ActorRecord;
}

/**
 * @brief The DCLF capture's poses/ section: enough to rebuild every nearby character's skinned geometry for each game update and each
 * render of the window, offline (tools/dclf-capture-poses.py).
 *
 * Once per skin it keeps the skin's mesh (its bind transforms, triangles and the vertices as CS draws them, shared meshes once) and
 * the skeleton bones the skin names (name, parent). Then every time a bone pose is taken it keeps the bones' world transforms:
 * - each actor record WriterPublish publishes (its source names the stage: the actor's world pass job, the player's 3D update, the
 *   sync point's republish, another writer's root update);
 * - the snapshot's capture, after every writer of the update.
 * For each render it keeps, per palette block of those skins, which samples the presentation blend drew from and its blend factor,
 * and the uploaded rows themselves whenever they are neither those samples' blend nor a record's palette.
 *
 * With CS_CAPTURE_BONE_WATCH set, hardware data breakpoints on the player's named bones log every write to them with the writer's
 * code address and callers. Built in every build; off it costs a relaxed load at each hook. The format is in
 * docs/development/dclf-validation.md.
 */
namespace PoseCapture
{
	namespace Detail
	{
		extern std::atomic<bool> g_recording;
	}

	/** @brief Whether a capture is recording poses. Any thread. */
	inline bool Recording() noexcept { return Detail::g_recording.load(std::memory_order_relaxed); }

	/** @brief Starts recording into a_dir (poses.bin) unless CS_CAPTURE_POSES=0. Returns why it did not start, or empty. Render thread. */
	std::string Begin(const std::filesystem::path& a_dir);
	/** @brief Stops recording and writes poses.bin. Returns the section's state for the manifest. Render thread. */
	std::string End();
	/** @brief Stops recording and drops what it holds. Render thread. */
	void Cancel();

	/** @brief In WriterPublish's publish, before it samples: the bone fault test (CS_CAPTURE_POSE_FAULT=bone). The writer's thread. */
	void BeforeRecord(const RE::TESObjectREFR& a_actor);
	/** @brief In WriterPublish's publish, under its index lock, after it sampled a_record: the record's pose. The writer's thread. */
	void OnRecord(const RE::TESObjectREFR& a_actor, const SceneRenderer::WriterPublish::ActorRecord& a_record);
	/** @brief At the snapshot's capture: the update's last pose of every recorded actor, the bone names, the watch. Main thread. */
	void OnCapture(std::uint64_t a_snapshot);
	/** @brief FrameValues sampled a recorded actor's skin into the palette block at a_offset. Sampling jobs. */
	void OnBlock(const void* a_actor, const RE::BSGeometry* a_geometry, const void* a_skinPartition, std::uint32_t a_offset, std::uint32_t a_rows);

	/** @brief A palette block of a recorded skin. */
	struct Block
	{
		std::uint32_t offset = 0;
		std::uint32_t rows = 0;
		std::uint32_t skin = 0;
	};
	/** @brief The palette blocks of recorded skins. FrameValues' upload. */
	std::vector<Block> Blocks();

	/** @brief One block's upload in a render. */
	struct RenderBlock
	{
		enum Flags : std::uint8_t
		{
			kBlending = 1 << 0,       // a presentation blend entry drew it
			kFirstPerson = 1 << 1,    // a first-person member, placed by the render's eye
			kTurned = 1 << 2,         // the player's body turned by the drawn camera
			kMatchesLerp = 1 << 3,    // the uploaded rows are the blend of the two samples at alpha
			kMatchesNewest = 1 << 4,  // the uploaded rows are the entry's newest sample
			kRowsStored = 1 << 5,     // set by PoseCapture: the rows follow
			kFault = 1 << 6,          // set by PoseCapture: the palette fault test changed these rows
			kPivots = 1 << 7,         // the blend turned each bone's rows about the bone (WriterPublish::BonePivots)
		};
		std::uint32_t offset = 0;
		std::uint32_t skin = 0;
		std::uint8_t flags = 0;
		std::uint8_t count = 0;  // the blend entry's samples
		float alpha = 1.0f;
		double time[2]{};
		std::uint64_t sample[2]{};  // Hash of the pair's samples
	};
	/** @brief Starts a render's blocks. FrameValues' upload. */
	void BeginRender(std::uint64_t a_render);
	/** @brief One block's upload: a_rows are the drawn current rows. FrameValues' upload. */
	void OnRenderBlock(RenderBlock a_block, std::span<const float> a_rows);
	/** @brief Ends the render's blocks. FrameValues' upload. */
	void EndRender();
	/**
	 * @brief The palette fault test (CS_CAPTURE_POSE_FAULT=palette): true when a_rows holds older rows of a_skin (a_floats floats) for
	 * the block to draw in this one render instead of its own. FrameValues' upload, before OnRenderBlock.
	 */
	bool FaultPalette(std::uint32_t a_skin, std::size_t a_floats, std::vector<float>& a_rows);

	/** @brief The hash poses.bin keys palettes by: FNV-1a over 64-bit words. */
	std::uint64_t Hash(const void* a_data, std::size_t a_bytes) noexcept;
}
