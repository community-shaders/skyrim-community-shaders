#pragma once

// Draw families: a feature's instanced draws inside Core's main passes and a trees view's faces.
// Program families: a material port's keys, drawn by the main pipeline set.

#include "RenderGraph/FrameAnchors.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Api/SceneResources.h"
#include "SceneRenderer/Api/Views.h"

#include <cstdint>
#include <string_view>
#include <vector>

namespace SceneRenderer::Draws
{
	struct SceneBuffers;
}

namespace SceneRenderer::Api
{
	class DrawFamilyFrame;
	class DrawFamilyDeclare;
	class DrawFamilyDirect;
	class DrawFamilyRevision;
	class DrawFamilyRecord;
	class DrawFamilyFaceRow;
	class DrawFamilyLists;
	class DrawFamilyFaceWrite;

	/** @brief Core's fixed slot per draw family, with its pipelines, signature and pass points. */
	enum class DrawFamily : std::uint8_t
	{
		TreeInstances,
		// Arrays of instanced draws with a GPU count, one per bucket and LOD tier. No faces.
		Grass,
		Count,
	};

	enum class DrawFamilyBuild : std::uint8_t
	{
		// Depth with LESS and depth write, then colour with EQUAL and no depth write. Culling is off.
		DepthThenEqualColour,
		// The depth pipeline also writes an ID target (main.target, kFamilyIdFormat). The colour pipelines are fullscreen draws that the
		// feature's own pass records, so main.record is not called for colour.
		VisibilityThenResolve,
	};
	enum class DrawFamilySignature : std::uint8_t
	{
		// Non-indexed draws. SV_InstanceID counts from the first instance only on Vulkan, so stages that read it must not use one.
		DrawInstanced,
		// Indexed arguments after a word holding the first instance, 24 bytes per draw. The family binds its own R16 index buffer.
		// D3D12's SV_InstanceID ignores the first instance. Below Shader Model 6.8 the word goes to kDrawPushInstance for the stage to
		// add. With 6.8 the stage adds SV_StartInstanceLocation (DCLF_START_INSTANCE_INPUT), and the draw starts past the word, as on Vulkan.
		InstanceWordDrawIndexedInstanced,
	};

	/**
	 * @brief What Core builds a draw family's pipelines from.
	 *
	 * - The strings are literals. keyName is one word, which names the family's lines in the pipeline key lists.
	 * - shaderType: the engine shader whose defines the programs use. It must not be Lighting or another family's.
	 * - descriptors.forward is 0 without faces. colour2 is used only when colours is 2.
	 * - writeMode: the engine alphaBlendWriteMode (0-12) whose blend state the colour pipelines use.
	 */
	struct DrawFamilyProgram
	{
		std::uint8_t shaderType = 0xFF;
		std::string_view name, label, keyName, sourcePath;
		struct Descriptors
		{
			std::uint32_t colour = 0, depth = 0, forward = 0, colour2 = 0;
		} descriptors;
		std::uint8_t colours = 1;
		std::uint8_t writeMode = 1;
		DrawFamilyBuild build = DrawFamilyBuild::DepthThenEqualColour;
		DrawFamilySignature signature = DrawFamilySignature::DrawInstanced;
	};

	/**
	 * @brief A draw family's per-frame decisions and its part of each pass.
	 *
	 * - frame.serve: render thread, at each render's start.
	 * - frame.decide: once per game half, unless the family is off or not set up. Returns whether DCLF draws the family this frame.
	 * - main.record: only once the slot's pipelines are published.
	 * - faces: the callbacks and data come all together or not at all. The faces' cull is the feature's own pass.
	 */
	struct DrawFamilyContribution
	{
		DrawFamily family = DrawFamily::Count;
		SceneResourcesId resources;
		std::string_view colourRange;  // the timing range of its colour draws, empty for VisibilityThenResolve
		struct Frame
		{
			void (*serve)(const DrawFamilyFrame& a_frame) = nullptr;
			bool (*decide)(const DrawFamilyFrame& a_frame) = nullptr;
			const void* (*programSource)() = nullptr;
		} frame;
		struct Main
		{
			void (*declare)(DrawFamilyDeclare& a_declare) = nullptr;
			void (*revision)(const DrawFamilyRevision& a_revision, std::vector<std::uint64_t>& a_out) = nullptr;
			void (*record)(const DrawFamilyRecord& a_record) = nullptr;
			// Without it CPU-driven frames leave the family out.
			bool (*direct)(DrawFamilyDirect& a_direct) = nullptr;
			// VisibilityThenResolve only: the texture the depth draws write their IDs into, at the main depth's size.
			FrameAnchors::Texture (*target)(const Draws::SceneBuffers& a_scene) = nullptr;
		} main;
		struct Faces
		{
			void (*declare)(DrawFamilyDeclare& a_declare) = nullptr;
			void (*record)(const DrawFamilyRecord& a_record) = nullptr;
			bool (*row)(DrawFamilyFaceRow& a_row) = nullptr;
			void (*lists)(DrawFamilyLists& a_lists) = nullptr;
			std::string_view rowName, listName;
			std::uint32_t rowBytes = 0, headerBytes = 0, unitWords = 0, cullGroup = 0;
			ViewRoot root = ViewRoot::Count;
			void (*face)(DrawFamilyFaceWrite& a_face) = nullptr;
			// The family's tables are too small and a larger set is on its way, so its faces draw nothing yet.
			bool (*growing)(const Draws::SceneBuffers& a_scene) = nullptr;
		} faces;
		DrawFamilyProgram program;
	};

	/** @brief Core's fixed slot per program family. Its key bits, beside Lighting's, are in kProgramFamilySlots. */
	enum class ProgramFamily : std::uint8_t
	{
		Effect,
		Water,
		ParticleShader,  // drawn by the forward epoch
		Count,
	};

	enum class ProgramBuild : std::uint8_t
	{
		// Decals use the DEFERRED pixel stage. Never part of the Z-prepass, and the Z key is never shared.
		ForwardOrDecal,
		// Drawn only by the deferred ranges (Api/DeferredRanges.h), each with a pipeline of its own. The objects get kViewWater alone.
		DeferredRanges,
	};

	/**
	 * @brief Draws a material port's keys with the main pipeline set.
	 *
	 * - keyName: one word, and not "lighting", "shadow", "forward" or "refraction". It is the tag of the family's lines in the pipeline key lists.
	 * - rootViewsForwardOnly: a category root's view, such as first person, draws these keys only when forward.
	 * - records.alphaRefPassBits: pass bits whose keys keep the alpha threshold as reference whatever the alpha test.
	 * - records.untestedAlphaRef: the record flag of such a key's object without an alpha test.
	 */
	struct ProgramFamilyContribution
	{
		ProgramFamily family = ProgramFamily::Count;
		std::uint8_t shaderType = 0xFF;
		std::string_view name, keyName, sourcePath;
		ProgramBuild build = ProgramBuild::ForwardOrDecal;
		bool rootViewsForwardOnly = false;
		struct Records
		{
			std::uint32_t suppressEmittance = 0, alphaRefPassBits = 0, untestedAlphaRef = 0;
		} records;
		const void* (*programSource)() = nullptr;
	};
}
