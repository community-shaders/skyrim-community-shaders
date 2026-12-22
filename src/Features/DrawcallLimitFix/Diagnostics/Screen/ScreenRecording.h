#pragma once

#include "Diagnostics/Sections/Anchor.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Frame/SizeHistory.h"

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
	inline constexpr std::string_view kComposite = ::Diagnostics::Anchor::kComposite;
	/** @brief A reduced picture's grid: enough for an edge at a few pixels of a 1440p frame, and a crop of this many texels read one to one. */
	inline constexpr std::uint32_t kWidth = org::capture::ContentsRequest::kGridWidth, kHeight = org::capture::ContentsRequest::kGridHeight;

	using Size = ::RenderGraph::Frame::SizeHistory::Size;

	struct Command
	{
		enum class Kind : std::uint8_t
		{
			Area,  // a render pass's area
			Viewport,
			Scissor,
			Dispatch,  // group counts
			Copy,
			Indirect,  // counts in a buffer: the host-written block and offset when known
		};
		Kind kind = Kind::Area;
		bool draw = false;                  // Indirect: a draw's counts
		std::int32_t x = 0, y = 0;          // the area's corner
		std::uint32_t a = 0, b = 0, c = 0;  // width and height, or the three group counts
		std::uint32_t offset = 0;           // Indirect: the counts' place in block
		std::string block;                  // Indirect: the block's name, empty when the GPU or another host buffer holds the counts
	};

	/** @brief One run of a pass: the sizes and constants its recording holds. */
	struct Note
	{
		std::string pass;
		std::uint64_t ticket = 0;  // the run's, which its blocks have too
		bool kept = true;          // recorded for an earlier frame, so it may be older than the frame's sizes
		std::uint64_t frame = 0;   // when it was recorded
		Size render;               // the render size then
		std::vector<Command> commands;
		std::vector<std::vector<std::uint32_t>> constants;  // push blocks as given
		bool cut = false;                                   // the pass recorded more than is kept
	};

	/** @brief A graph texture's shape. */
	struct Shape
	{
		std::uint32_t width = 0, height = 0;
		std::string format;
	};

	/** @brief The part of a texture a picture covers, as shares of its width and height. */
	struct Region
	{
		float left = 0.0f, top = 0.0f, width = 1.0f, height = 1.0f;
	};

	struct Picture
	{
		std::string texture, pass;
		bool before = false;  // taken before the pass
		Shape shape;
		std::vector<std::uint16_t> texels;  // width x height, four half floats each
		Region region;
		std::uint32_t width = kWidth, height = kHeight;
	};

	/** @brief One pass of the frame, from its epoch's schedule. */
	struct FramePass
	{
		std::string name, stage;
		std::vector<std::string> reads, writes;  // textures
	};

	/** @brief What the report is made from: the frame as played, and what the passes of the anchor frame wrote. */
	struct Recording
	{
		std::uint64_t playedFrame = 0, pictureFrame = 0;
		double milliseconds = 0.0;  // the anchor's, from its beginning to its last file
		std::uint32_t presents = 0;

		::RenderGraph::Frame::SizeHistory::History history;
		std::vector<FramePass> passes;  // in frame order
		std::vector<Note> notes;        // every run of a pass
		/** @brief The bytes of a block the host wrote for one run of an epoch. */
		struct Block
		{
			std::uint64_t ticket = 0;
			std::vector<std::byte> bytes;
		};
		std::map<std::string, std::vector<Block>> blocks;  // by name

		struct Texture
		{
			Shape shape;
			bool known = false;         // the frame's resources have it
			bool acrossFrames = false;  // its contents outlive the frame
			std::string noPicture;      // why the capture copied nothing of it
		};
		std::map<std::string, Texture> textures;  // every texture a pass uses

		std::vector<Picture> before, used;
		// What the deferred composite lights with, read one to one in a crop at the middle of the screen: a pattern finer than the
		// reduced pictures' grid (stripes, banding, dots) shows in the buffer it starts in.
		std::vector<Picture> detail;
		// The surface set: the lit colour, the normals and the ambient occlusion at every texel. The poses section records the frame's
		// skinned meshes, so a pattern on a character can be told apart: in the mesh, its skinning or the shading.
		std::vector<Picture> surface;
		std::vector<::Diagnostics::Anchor::CameraNote> cameras;
		std::vector<std::string> left;  // what was not taken, and why
	};

	/** @brief The recording of a capture. Packaging worker. Throws when a record cannot be read. */
	Recording Read(const ::Diagnostics::Anchor::Result& a_anchor, ::RenderGraph::Frame::SizeHistory::History a_history);

	/** @brief The passes' names that had work in the frame: they ran, with a command whose counts were not zero. */
	std::set<std::string, std::less<>> PassesWithWork(const Recording& a_recording);

	/** @brief Whether the texture covers the screen: a fraction of the display size or of a render size of the session. */
	bool IsScreenSized(const Recording& a_recording, const Shape& a_shape);

	/** @brief An earlier render size whose right or bottom edge shows in a picture. */
	struct Edge
	{
		Size size;
		bool right = false, bottom = false;
		bool both = false;  // in one channel
	};

	/** @brief The earlier sizes inside the present render size that a picture of a whole texture shows an edge of. a_display: the texture's full size. */
	std::vector<Edge> FindEdges(const Picture& a_picture, Size a_render, Size a_display, const std::vector<Size>& a_earlier);

	/**
	* @brief The picture as a JPEG, or as a PNG when a_lossless (a JPEG's blocks hide a fine pattern), empty when it cannot be made.
	* a_white: the value shown as white. Needs COM.
	*/
	std::string Encode(const Picture& a_picture, float& a_white, bool a_lossless);

	/**
	* @brief The picture's values as a 16-bit PNG, linear and unsigned, empty when it cannot be made. a_white: the value of 65535, one
	* unless a finite value is above it. a_nonFinite: how many values are infinite or no number. Needs COM.
	*/
	std::string EncodeValues(const Picture& a_picture, float& a_white, std::size_t& a_nonFinite);
}
