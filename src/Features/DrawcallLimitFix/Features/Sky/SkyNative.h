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
		Integrations::PhysicalSky::OrgHandles physSky{};
	};

	/**
	 * @brief What a sky pass's draw reads of its geometry and property (TakePass): the game half takes it for the sky root and the sun.
	 */
	struct PassObject
	{
		bool drawable = false;  // a property and geometry drawn by the sky shader
		bool triShape = false;  // a BSTriShape
		const RE::BSShader* shader = nullptr;
		const void* geometry = nullptr;  // a key only: CS's sky hooks compare it with captured meshes
		std::uint32_t type = 0;          // the property's uiSkyObjectType
		std::array<float, 4> blendColor{};
		float blendValue = 0.0f;
		std::uint16_t cloudLayer = 0;
		bool fadeSecond = false;
		bool alphaTest = false;  // the geometry's alpha property tests
		bool twoSided = false;   // the property's flag bit 36
		bool hasBase = false, hasBlend = false;
		// Held: a ticket's pass is drawn after the game half took it, and a weather change can release the property's texture by then.
		winrt::com_ptr<ID3D11ShaderResourceView> baseView;
		winrt::com_ptr<ID3D11ShaderResourceView> blendView;
		std::array<float, 13> world{}, previousWorld{};  // NiTransforms
		const Family::TriShape* shape = nullptr;         // the geometry's renderer data
		std::uint32_t triangles = 0;
		bool operator==(const PassObject&) const = default;
	};

	/** @brief Reads a_out from a geometry, its sky property and the pass's shader. Reads the engine. */
	PassObject TakePass(const RE::BSGeometry* a_geometry, const RE::BSShaderProperty* a_property, const RE::BSShader* a_shader);
	/** @brief Render thread: the sun the frame's ticket took, if it is a_geometry, else null. */
	const PassObject* TicketSunPass(const Snapshot::EngineRef& a_geometry);

	/** @brief One pass's draw: built, left out while its program builds or a texture streams in (a_why), or not computable (a_why). */
	enum class PassResult : std::uint8_t
	{
		Drawn,
		LeftOut,
		Failed,
	};

	/** @brief At install: the game half takes the sky root's objects into the frame ticket (TicketPart::SkyRoot), for BuildMain and BuildFace. */
	void RegisterRootCapture();

	/**
	 * @brief Render thread, at the main pass's sky batch. The sky batch's, the sky-object effects' and the cloud layers' draws from the
	 * sky root, in the engine's draw order. It draws the values the game half took. An effect that cannot be drawn is left out and
	 * refused (logged). False, with a_why, when a pass cannot be computed.
	 */
	bool BuildMain(const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why);

	/**
	 * @brief Render thread: the sun's occlusion draw (raw technique 0, SunOcclude) from the sun geometry, as the engine's sun query
	 * draw (AE 106604) makes it.
	 */
	PassResult BuildSun(const PassObject& a_object, const BatchInputs& a_inputs, Draw& a_draw, Family::Owners& a_owners, std::string& a_why);

	/**
	 * @brief A face's draws, with the face's camera: the passes the engine's face cull of the sky root would register, in its draw
	 * order, the sky-object effects as BuildMain draws them. False, with a_why, when a pass cannot be computed.
	 */
	bool BuildFace(const FaceView& a_view, const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why);

	/** @brief Render thread: whether the frame's ticket holds the sun glare (its node was not hidden at the capture). */
	bool GlareVisible();

	/**
	 * @brief Render thread: the sun glare's draw (raw technique 1, SunGlare) from the ticket's sky root, as the post-resolve's last
	 * RenderBatches (0x5C006072) draws it: depth off, additive, over kMAIN. Inside a point of the driver's RenderWorld (WorldPass), whose camera is
	 * the frame's.
	 */
	PassResult BuildGlare(const BatchInputs& a_inputs, Draw& a_draw, Family::Owners& a_owners, std::string& a_why);
}
