#pragma once

#include "RenderGraph/Frame/SizeHistory.h"
#include "RenderGraph/PassSizes.h"
#include "RenderGraph/ScreenTaps.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace DCLF::Screen
{
	/** @brief The pass whose inputs and targets get pictures of their own. */
	inline constexpr std::string_view kComposite = "cs.deferred.composite";

	using Size = ::RenderGraph::Frame::SizeHistory::Size;

	/** @brief One pass of the frame, from its stage's schedule. */
	struct FramePass
	{
		std::string name, stage;
		std::uint32_t epoch = 0;
		bool cs = false;                         // a CS stage's, which taps can enter
		bool stageRan = false;                   // its stage ran in the watched frames
		std::vector<std::string> reads, writes;  // textures
	};

	/** @brief What a capture took, for the packaging worker. */
	struct Recording
	{
		std::uint64_t firstFrame = 0, sizesFrame = 0;
		double milliseconds = 0.0;  // from the request to the last picture
		std::uint32_t presents = 0;
		std::string mode;
		std::uint32_t uiEpoch = 0;

		::RenderGraph::Frame::SizeHistory::History history;
		std::vector<FramePass> passes;  // in frame order
		std::vector<::RenderGraph::PassSizes::Note> notes;
		// The host-written blocks' bytes of the frame whose sizes were taken, by name: a block has one region per stage copy.
		std::map<std::string, std::vector<std::vector<std::byte>>> blocks;

		struct Texture
		{
			::RenderGraph::ScreenTaps::Shape shape;
			bool known = false;         // the graphs have it under its name
			bool acrossFrames = false;  // its contents outlive the frame
		};
		std::map<std::string, Texture> textures;  // every texture a pass uses

		std::vector<::RenderGraph::ScreenTaps::Picture> before, used;
		// What the deferred composite lights with, read one to one in a crop at the middle of the screen: a pattern finer than the
		// reduced pictures' grid (stripes, banding, dots) shows in the buffer it starts in.
		std::vector<::RenderGraph::ScreenTaps::Picture> detail;
		// The surface set: the lit colour, the normals and the ambient occlusion at every texel, in one frame. The poses section
		// records that frame's skinned meshes, so a pattern on a character can be told apart: in the mesh, its skinning or the shading.
		std::vector<::RenderGraph::ScreenTaps::Picture> surface;
		/** @brief One frame's camera, for the frames the surface set may be from. The matrices take a column vector relative to the eye, as mesh/frame.json's do. */
		struct Camera
		{
			std::uint64_t frame = 0;
			std::uint64_t ns = 0;  // steady clock, as a render's in poses.bin
			std::array<float, 3> eye{};
			std::array<float, 16> view{}, viewProjection{};
		};
		std::vector<Camera> cameras;
		std::vector<std::string> left;  // what was not taken, and why
	};

	/** @brief The passes' names that had work in the watched frames: they ran, with a command whose counts were not zero. */
	std::set<std::string, std::less<>> PassesWithWork(const Recording& a_recording);

	/** @brief Whether the texture covers the screen: a fraction of the display size or of a render size of the session. */
	bool IsScreenSized(const Recording& a_recording, const ::RenderGraph::ScreenTaps::Shape& a_shape);

	/** @brief An earlier render size whose right or bottom edge shows in a picture. */
	struct Edge
	{
		Size size;
		bool right = false, bottom = false;
		bool both = false;  // in one channel
	};

	/** @brief The earlier sizes inside the present render size that a picture shows an edge of. Taps cover the whole texture, a_display its full size. */
	std::vector<Edge> FindEdges(const ::RenderGraph::ScreenTaps::Picture& a_picture, Size a_render, Size a_display, const std::vector<Size>& a_earlier);

	/**
	* @brief The picture as a JPEG, or as a PNG when a_lossless (a JPEG's blocks hide a fine pattern), empty when it cannot be made.
	* a_white: the value shown as white. Needs COM.
	*/
	std::string Encode(const ::RenderGraph::ScreenTaps::Picture& a_picture, float& a_white, bool a_lossless);

	/**
	* @brief The picture's values as a 16-bit PNG, linear and unsigned, empty when it cannot be made. a_white: the value of 65535, one
	* unless a finite value is above it. a_nonFinite: how many values are infinite or no number. Needs COM.
	*/
	std::string EncodeValues(const ::RenderGraph::ScreenTaps::Picture& a_picture, float& a_white, std::size_t& a_nonFinite);
}
