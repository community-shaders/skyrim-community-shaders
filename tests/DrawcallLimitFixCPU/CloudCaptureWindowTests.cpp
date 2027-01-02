// When the readers of the cloud occlusion may use it (CloudCaptureWindow.h).
#include "Check.h"
#include "Features/CloudCaptureWindow.h"

namespace
{
	constexpr std::uint32_t kFramesPerCube = 3;

	/** @brief A frame that draws the reflection: the copy comes before the faces, as in CloudShadows::ReflectionsPrepass. */
	void DrawReflection(CloudCaptureWindow& a_window, std::uint32_t a_frame)
	{
		if (a_window.IsCurrent(a_frame))
			a_window.Copied();
		a_window.Record(a_frame);
	}
}

int main()
{
	CloudCaptureWindow window{ .framesPerCube = kFramesPerCube };
	Require(!window.IsCopyCurrent(0), "nothing was captured");

	std::uint32_t frame = 10;
	for (std::uint32_t i = 0; i < kFramesPerCube; ++i, ++frame) {
		DrawReflection(window, frame);
		Require(!window.IsCopyCurrent(frame), "the first cube is not complete");
	}
	for (std::uint32_t i = 0; i < 20; ++i, ++frame) {
		DrawReflection(window, frame);
		Require(window.IsCopyCurrent(frame), "a reflection drawn every frame keeps the occlusion current");
	}

	// The reflection is no longer drawn.
	const std::uint32_t last = frame - 1;
	Require(window.IsCopyCurrent(last + kFramesPerCube), "a gap of one cube is allowed");
	for (frame = last + kFramesPerCube + 1; frame < last + 500; ++frame)
		Require(!window.IsCopyCurrent(frame), "the occlusion is out of date without a reflection");

	// Drawn again for exactly one cube, so no frame copied it: the readers' cubemap still holds the old clouds.
	for (std::uint32_t i = 0; i < kFramesPerCube; ++i, ++frame)
		DrawReflection(window, frame);
	Require(window.IsCurrent(frame), "the faces are one whole cube");
	Require(!window.IsCopyCurrent(frame), "the readers' copy is still the old one");
	DrawReflection(window, frame);
	Require(window.IsCopyCurrent(frame), "the copy of the new cube is current");
}
