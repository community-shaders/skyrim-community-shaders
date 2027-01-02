#pragma once

#include "Features/HDRDisplay.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Port.h"

#include <d3d11.h>
#include <memory>
#include <string>

/**
* @brief HDR Display's step of the UI stage (HDROutput), which only ApplyHDR taps: the composite, its copy into the back buffer, and the UI
* texture's clear. The client is registered whatever the HDR state. Render thread throughout.
*/
class HDRDisplayPasses : public RenderGraph::Port<HDRDisplayPasses>
{
public:
	static constexpr std::string_view kName = "HDR Display";

	/** @brief At SetupResources. Declares the textures on DisplaySize. A failure is fatal. */
	void Setup();

	enum class Texture
	{
		Scene,   // ISHDR's float output
		Output,  // the composite, in the swap chain's format
		Ui,
		Count
	};

	/** @brief The UI texture's D3D11 export. Null before it is declared. */
	ID3D11Texture2D* UiTexture() const;

	/** @brief A texture's slot, stable for the session. Empty before it is declared. */
	FrameAnchors::Texture Slot(Texture a_texture) const;

	/** @brief Taps the step with this frame's constants. Composes nothing while the UI stage's schedule lags behind the client. */
	void Compose(const HDRDisplay::HDROutputConstants& a_constants);

	/**
	* @brief The composite without the UI as a pass of another client: frame generation's colour or a screenshot. The client declares the shared constants
	* (Builder::ReadsSharedConstants) and writes CleanConstants at a_latchOffset of its latch.
	*/
	RenderGraph::AnchorPasses::Dispatch CleanComposite(std::string a_name, FrameAnchors::Texture a_target, std::uint32_t a_latchOffset, std::uint32_t a_gate) const;
	static HDRDisplay::HDROutputConstants CleanConstants();
	/** @brief The composite's groups along an axis of a_extent pixels. */
	static std::uint32_t Groups(std::uint32_t a_extent);

	~HDRDisplayPasses();

	struct Impl;

private:
	friend class RenderGraph::Port<HDRDisplayPasses>;
	HDRDisplayPasses();

	std::unique_ptr<Impl> impl;
};
