#pragma once

// CS's shader for an engine draw with the defines ShaderCache gives its descriptor, plus the state the engine's state objects describe.
//
// Stages compile when CS loads one of a family's descriptors. The program keys a session draws with go into a manifest, and the next
// session's setup batch builds them before the first frame. A key first seen in a draw is posted to the program service and logged once as
// "not prebuilt". Its draws are left out until it is built, and a load hold waits for it. The render thread never builds or waits.

#include <array>
#include <compare>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace org::services
{
	struct RasterProgram;
}
using RasterProgram = org::services::RasterProgram;
struct ID3D11BlendState;
struct ID3D11DepthStencilState;
struct ID3D11RasterizerState;

namespace RE
{
	class BSShader;
}

namespace SceneRenderer::Family
{
	enum class DefineStage : std::uint8_t
	{
		Vertex,
		Pixel,
	};

	/** @brief One word per field of the D3D11 description, in order. */
	inline constexpr std::size_t kBlendWords = 2 + 8 * 8;
	inline constexpr std::size_t kDepthStencilWords = 14;
	inline constexpr std::size_t kRasterWords = 10;

	/** @brief Values, never addresses, so equal keys share one program across sessions. The states are the D3D11 descriptions field by field. */
	struct ProgramKey
	{
		std::uint32_t descriptor = 0;  // the engine descriptor whose defines the program takes
		DefineStage defineStage = DefineStage::Pixel;
		std::uint32_t variant = 0;  // the family's own permutation
		std::array<std::uint32_t, kBlendWords> blend{};
		std::uint32_t hasDepth = 0;  // 0: no depth attachment
		std::array<std::uint32_t, kDepthStencilWords> depthStencil{};
		std::array<std::uint32_t, kRasterWords> raster{};
		std::array<std::uint32_t, 4> colourFormats{};  // rhi::Format values, 0 past the targets
		std::uint32_t depthFormat = 0;
		std::uint32_t maskedTargets = 0;  // bound but never written, a bit each
		auto operator<=>(const ProgramKey&) const = default;
	};

	/** @brief Null a_depthStencil means no depth. False when an object has no description. */
	bool DescribeStates(ProgramKey& a_key, ID3D11BlendState* a_blend, ID3D11DepthStencilState* a_depthStencil, ID3D11RasterizerState* a_raster);

	/** @brief After DescribeStates: blends by the draw's alpha over every target. a_sourceAlpha is the D3D11_BLEND of the source's own alpha. */
	void SetAlphaOver(ProgramKey& a_key, std::uint32_t a_sourceAlpha);

	struct StageRequest
	{
		std::uint32_t descriptor = 0;
		DefineStage stage = DefineStage::Pixel;
		std::uint32_t variant = 0;
		auto operator<=>(const StageRequest&) const = default;
	};

	using Defines = std::vector<std::pair<std::wstring, std::wstring>>;

	struct ProgramSource
	{
		std::string source;                      // under Data/Shaders, both stages
		std::wstring languageVersion = L"2021";  // DXC -HV
		std::uint32_t constantWords = 0;         // the push block, in 32-bit words
		std::uint32_t shaderType = 0;            // RE::BSShader::Type whose descriptors the family draws with
		/** @brief Null for no variants. */
		Defines (*variantDefines)(std::uint32_t a_variant) = nullptr;
		/** @brief Appends the programs a loaded descriptor can be drawn with. None means the family never draws with it. */
		void (*stagesOf)(bool a_pixel, std::uint32_t a_descriptor, std::vector<StageRequest>& a_out) = nullptr;
	};

	/** @brief A family's programs by ProgramKey. */
	class EngineDrawPrograms
	{
	public:
		/** @brief Main thread, at install, before the engine loads its shaders. Registers the family for QueueStartupStages. */
		EngineDrawPrograms(std::string a_family, ProgramSource a_source);
		~EngineDrawPrograms();

		/**
		 * @brief Render thread. Null while the program builds (a_building is then true), and for a key whose states have no ORG form (logged once).
		 * An unseen key is posted to the program service, and listed in the manifest once built. A failed build of a key a draw asked for is
		 * fatal. After a failed rebuild (RebuildAll) the key keeps its previous program.
		 */
		std::shared_ptr<const RasterProgram> Get(const ProgramKey& a_key, bool* a_building = nullptr);

		/**
		 * @brief Render thread, once at CS's setup, before the setup batch is joined. Queues the manifest's keys. One that cannot be built is
		 * dropped from the manifest and logged. The engine need not have loaded the family's shader.
		 */
		void Prebuild();

		/** @brief Asked of the program service, and those of them whose build is done. */
		struct Counts
		{
			std::uint64_t requested = 0, done = 0;
		};
		/** @brief Render thread. Every family's, for a load hold's progress. */
		static Counts ProgramCounts();

		/** @brief Render thread. A program Get returned stays current while this returns the same value. It moves at every call while rebuilds are in flight. */
		std::uint64_t Epoch();

		struct Impl;

	private:
		std::unique_ptr<Impl> impl;
	};

	/** @brief Any thread. Asks for every family's stages of a descriptor before the first world (StartupStages). */
	void QueueStartupStages(const RE::BSShader& a_shader, bool a_pixel, std::uint32_t a_descriptor);

	/**
	 * @brief Any thread, for a shader cache clear, which can change CS's shader defines. Every program is built again. A key keeps drawing
	 * with its previous program until then, and for good when the rebuild fails.
	 */
	void RebuildAll();
}
