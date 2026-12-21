#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <memory>

namespace org
{
	class RenderGraph;
	class RenderPass;
}

/**
* @brief Reduced pictures of screen textures, taken on the GPU right after a named pass of a CS stage.
*
* A transient's memory is another texture's a few passes later, so a picture of it has to be taken where it is used. A plan names the
* pass and the textures. The stages it names are built again with the taps in them, each tap copies an even grid of texels for one
* frame, and the stages are built again without. Nothing is in the graphs outside a plan. The header stays free of ORG includes.
*/
namespace RenderGraph::ScreenTaps
{
	/** @brief A reduced picture's grid: enough for an edge at a few pixels of a 1440p frame, and a crop of this many texels read one to one. */
	inline constexpr std::uint32_t kWidth = 480, kHeight = 270;

	/** @brief The epoch's end, as Want::after. */
	inline constexpr std::string_view kEnd = "(the stage's end)";

	/** @brief The part of a texture a picture covers, as shares of its width and height. */
	struct Region
	{
		float left = 0.0f, top = 0.0f, width = 1.0f, height = 1.0f;

		bool Whole() const { return left == 0.0f && top == 0.0f && width == 1.0f && height == 1.0f; }
	};

	/** @brief A tap: these textures right after this pass, or right before it. */
	struct Want
	{
		std::uint32_t epoch = 0;
		std::string pass;
		bool before = false;
		std::vector<std::string> textures;  // graph names
		Region region;
		bool everyTexel = false;  // the whole texture, each texel once, in place of the grid. Eight bytes a texel, so name few textures
	};

	/** @brief A graph texture's current shape. */
	struct Shape
	{
		std::uint32_t width = 0, height = 0;
		std::string format;
		std::string unreadable;  // why a tap cannot read it, empty when it can
	};

	struct Picture
	{
		std::string texture, pass;
		std::uint32_t epoch = 0;
		bool before = false;
		Shape shape;
		std::uint64_t frame = 0;            // State::frameCount of its recording
		std::vector<std::uint16_t> texels;  // width x height, four half floats each
		Region region;
		std::uint32_t width = kWidth, height = kHeight;
	};

	/** @brief The textures of the stages' graphs by graph name, as the graphs hold them now. Render thread. */
	class Textures
	{
	public:
		struct Table;
		Textures();
		~Textures();
		/** @brief Null for a name no graph registered. */
		const Shape* Find(const std::string& a_name) const;

	private:
		friend std::string Start(std::vector<Want> a_wants, const Textures& a_textures);
		std::unique_ptr<Table> table;
	};

	/** @brief Starts a plan and asks for its stages' builds. Why it cannot, or empty. Render thread. */
	std::string Start(std::vector<Want> a_wants, const Textures& a_textures);

	/** @brief Advances the plan. True once every picture that is coming is here. Render thread, every Present. */
	bool Poll();

	/** @brief Ends the plan and asks for its stages' builds without it. Returns the pictures. a_left: what it did not get and why. Render thread. */
	std::vector<Picture> Take(std::vector<std::string>& a_left);

	/** @brief A tap's two passes, in order: the compute pass that takes the picture, then the copy of it to host memory. */
	struct TapPasses
	{
		std::shared_ptr<org::RenderPass> tap, copy;
	};

	/**
	* @brief In a stage's build: the tap right before or right after a_pass of epoch a_epoch (kEnd: after the last), or none. A tap whose
	* buffers cannot be made drops the plan's taps and returns none. Build threads.
	*/
	TapPasses TapAt(org::RenderGraph& a_graph, std::uint32_t a_epoch, std::string_view a_pass, bool a_before);

	/**
	* @brief Drops the current plan's taps: no build takes them again, Poll ends the plan, and Take names a_why for every picture.
	* False when there is no plan or it was dropped already. Any thread.
	*/
	bool Drop(std::string_view a_why);
}
