#pragma once

// The sky's draws computed from the sky root the game half took, the camera and a few engine globals.

#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <string>
#include <vector>

namespace RE
{
	class BSGeometry;
	class BSShader;
	class BSShaderProperty;
}

namespace DCLF::Features::Sky::Native
{
	/** @brief What the batch's draws share: the view and its targets. */
	struct BatchInputs
	{
		View view = View::Main;
		std::array<std::uint32_t, 3> colourFormats{};
		std::uint32_t depthFormat = 0;
		Integrations::PhysicalSky::LatchedHandles physSky{};
	};

	/** @brief What a sky pass's draw reads of its geometry and property, taken by the game half. */
	struct PassObject
	{
		bool drawable = false;
		bool triShape = false;
		const RE::BSShader* shader = nullptr;
		const void* geometry = nullptr;  // a key only: CS's sky hooks compare it with captured meshes
		std::uint32_t type = 0;          // the property's uiSkyObjectType
		std::array<float, 4> blendColor{};
		float blendValue = 0.0f;
		std::uint16_t cloudLayer = 0;
		bool fadeSecond = false;
		bool twoSided = false;
		bool hasBase = false, hasBlend = false;
		// Held: a ticket's pass is drawn after the game half took it, and a weather change can release the property's texture by then.
		winrt::com_ptr<ID3D11ShaderResourceView> baseView;
		winrt::com_ptr<ID3D11ShaderResourceView> blendView;
		std::array<float, 13> world{}, previousWorld{};  // NiTransforms
		// Held, as the views are. A plugin may replace the geometry's mesh by then.
		winrt::com_ptr<ID3D11Buffer> vertexBuffer, indexBuffer;
		std::uint64_t vertexDesc = 0;
		std::uint32_t triangles = 0;
		bool operator==(const PassObject&) const = default;
	};

	/** @brief Reads the engine. */
	PassObject TakePass(const RE::BSGeometry* a_geometry, const RE::BSShaderProperty* a_property, const RE::BSShader* a_shader);
	/** @brief Render thread: the sun the frame's ticket took, turned to the main camera, or null without one. */
	const PassObject* TicketSunPass();

	using PassResult = Family::PassResult;

	/** @brief At install: the game half takes the sky root's objects into the frame ticket (TicketPart::SkyRoot). */
	void RegisterRootCapture();

	/**
	 * @brief Render thread: the draws of the sky batch, the sky-object effects and the cloud layers, in the engine's order. An object that
	 * cannot be drawn is left out and logged. False, with a_why, when the batch cannot be computed.
	 */
	bool BuildMain(const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why);

	/** @brief Render thread: the sun's occlusion draw (raw technique 0), as the engine's sun query draw (AE 106604) makes it. */
	PassResult BuildSun(const PassObject& a_object, const BatchInputs& a_inputs, Draw& a_draw, Family::Owners& a_owners, std::string& a_why);

	/** @brief As BuildMain, with a face's camera. */
	bool BuildFace(const FaceView& a_view, const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why);

	/** @brief Render thread: whether the frame's ticket holds the sun glare (its node was not hidden at the capture). */
	bool GlareVisible();

	/**
	 * @brief Render thread, inside a point of the driver's RenderWorld (WorldPass): the sun glare (raw technique 1) as the post-resolve's last
	 * RenderBatches (0x5C006072) draws it: depth off, additive, over kMAIN.
	 */
	PassResult BuildGlare(const BatchInputs& a_inputs, Draw& a_draw, Family::Owners& a_owners, std::string& a_why);
}
