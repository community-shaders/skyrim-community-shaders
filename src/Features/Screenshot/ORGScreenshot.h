#pragma once

#include "RenderGraph/Port.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace DirectX
{
	class ScratchImage;
}

/**
* @brief The Screenshot feature's GPU readback on the render graph, in graph mode.
*
* One copy pass at the Capture anchor copies the source into a readback buffer. It is recorded at execution from the capture its
* run stored, so a kept recording needs nothing new. The bytes come back at a later capture point and the frame never waits.
* A capture the graph cannot take yet is asked for again at a later capture point. D3D11's staging copy is used only for a source the
* graph cannot import, and never in native mode, which has no D3D11 content.
* The pre-UI clean scene is a graph copy too: at the UI stage's FrameGeneration step, after the post chain and before the UI, kFRAMEBUFFER
* is copied into a graph texture that a capture of that frame then reads. It needs no D3D11 content, so it also works in native mode.
* The texture and its client are declared once, at setup, on DisplaySize and HdrEnabled, so they switch in with a frame revision.
* Render thread throughout, except Crop. Free of ORG/Vulkan includes.
*/
class ORGScreenshot : public RenderGraph::Port<ORGScreenshot>
{
public:
	static constexpr std::string_view kName = "Screenshot";

	/** @brief The SRV may be null. engineTarget is -1 when it is not one. */
	struct Source
	{
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* srv = nullptr;
		std::int32_t engineTarget = -1;
		const char* importName = nullptr;  // imported as "cs.d3d11.<importName>" when it is no engine target
		bool cleanScene = false;           // this frame's SnapshotCleanScene copy; texture and srv are not used
		std::int32_t cubeFace = -1;        // a face of the water reflection cube, which texture is: the copy reads its array slice
	};

	/** @brief The frame a capture copied: its Present (State::frameCount), render frame and snapshot. */
	struct Frame
	{
		std::uint32_t present = 0;
		std::uint64_t renderFrame = 0;
		std::uint64_t snapshot = 0;
		std::uint32_t rendersOfSnapshot = 0;
		bool repeat = false;
	};

	/** @brief The first subresource at offset in data, rows rowPitch bytes apart. */
	struct Pixels
	{
		std::vector<std::byte> data;
		std::uint64_t offset = 0;
		std::uint32_t rowPitch = 0;
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		Frame frame;
	};

	/** @brief Called on the render thread from Poll. Empty data means the capture was lost: its copy never ran or its readback failed. */
	using OnPixels = std::function<void(Pixels&&)>;

	/** @brief At SetupResources. Outside graph mode it does nothing; in graph mode a failure is fatal. */
	void Setup();

	enum class Taken : std::uint8_t
	{
		Yes,
		Busy,        // earlier captures still hold the source or every buffer: ask again at a later capture point
		Unsupported  // the graph cannot read the source
	};

	/** @brief At the capture point. a_onPixels runs from a later Poll once the GPU copy is done, only after Yes. A burst (a_burst) logs nothing. */
	Taken Capture(const Source& a_source, OnPixels a_onPixels, bool a_burst = false);

	/** @brief The readback buffers to keep from the next source change on (never fewer than before). A burst asks for one per frame in flight. */
	void SetRing(std::size_t a_buffers);

	/**
	* @brief Whether a capture of a_source would copy at once into a free buffer, with the ring SetRing asked for. It sets the source,
	* so the registration for it is made at the next revision. A burst starts only when it is.
	*/
	bool Ready(const Source& a_source);

	/** @brief Every capture point. Takes a waiting capture and hands finished readbacks to their callbacks. */
	void Poll();

	/**
	* @brief After the ImageSpace chain, before the UI: copies kFRAMEBUFFER into the clean scene on the graph.
	* @return False when it did not copy this frame: no adopted revision holds a copy for kFRAMEBUFFER's import at its size yet.
	*/
	bool SnapshotCleanScene();

	/** @brief Whether SnapshotCleanScene copied this frame. */
	bool HasFreshCleanScene() const;

	/** @brief The clean scene's description at the size of its last copy. Null when there is no clean scene on the graph. */
	const D3D11_TEXTURE2D_DESC* CleanSceneDesc() const;

	/** @brief Any thread, since the encoding worker calls it. @return False when the readback does not hold the crop. */
	static bool Crop(const Pixels& a_pixels, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format,
		DirectX::ScratchImage& a_image);
	~ORGScreenshot();

private:
	friend class RenderGraph::Port<ORGScreenshot>;
	ORGScreenshot();

	/** @brief The copy pass reads it from its next build. */
	bool SetSource(const Source& a_source);

	struct Impl;
	std::unique_ptr<Impl> impl;
};
