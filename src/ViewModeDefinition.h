#pragma once

#include <functional>
#include <string>
#include <vector>

/**
 * @brief The contract between a feature and the View Modes feature.
 *
 * A feature describes its debug views by returning ViewMode::Definition entries from
 * Feature::GetViewModes(). View Modes lists them, lets the user pick them, and does all the
 * drawing: the feature only hands over data. Guide: docs/development/view-modes.md.
 *
 * Every callback runs at present time on the render thread, once per frame and only while its
 * view is active. Read GPU resources and render-thread data there; never game-thread-only state
 * such as forms being edited, and never assume the menu is open or closed.
 */
namespace ViewMode
{
	/** @brief How View Modes draws a definition. */
	enum class Kind
	{
		Texture,     ///< One texture shown full screen. No shader needed.
		Markers,     ///< Points in the world, drawn as labelled markers. No shader needed.
		Panel,       ///< An ImGui panel in the View Modes page, such as a table.
		ScreenPass,  ///< A compute shader that colours every pixel, given depth and world position.
		Draw         ///< The game's own shaders change what they output while the view is on (per-draw data such as LOD tiers).
	};

	/**
	 * @brief Per-draw views a shader can check for. While one is on, View Modes publishes its value
	 * in the shared feature buffer as SharedData::viewModesSettings.DrawView, and the shaders that
	 * know it change their output. Mirrors ViewModes::Draw in Common/SharedData.hlsli; append only.
	 */
	enum class DrawView : uint32_t
	{
		None = 0,
		GrassLODTiers = 1
	};

	/** @brief A colour and what it means, for a legend. */
	struct LegendEntry
	{
		ImVec4 color;
		std::string label;
	};

	/** @brief Which channels of a texture are shown. */
	enum class Channels : uint32_t
	{
		RGB,
		R,
		G,
		B,
		A
	};

	/** @brief How the chosen channels become colours. */
	enum class Encoding : uint32_t
	{
		Color,   ///< RGB as is, or one channel as grey.
		Heatmap  ///< One channel through the Turbo colour map, with a gradient legend.
	};

	/** @brief The texture to show this frame. */
	struct TextureSource
	{
		ID3D11ShaderResourceView* srv = nullptr;  ///< Null when there is nothing to show this frame (feature off, resource missing).
		float2 uvMax{ 1.0f, 1.0f };               ///< Part of the texture holding the image; use ViewMode::DynamicResolutionUV() for screen-sized buffers.
	};

	struct TextureView
	{
		/** @brief Returns the texture for this frame. Required. */
		std::function<TextureSource()> getSource;
		/** @brief RGB on a one-channel texture (R16_FLOAT, R8_UNORM, ...) shows that channel as grey. */
		Channels channels = Channels::RGB;
		Encoding encoding = Encoding::Color;
		/** @brief Values mapped to black and white (Color) or to the ends of the colour map (Heatmap). The user can change them. */
		float rangeMin = 0.0f;
		float rangeMax = 1.0f;
		/** @brief Shows 1 - value, for textures that store the opposite of what reads naturally (occlusion as visibility). */
		bool invert = false;
		/** @brief What the values mean, for the legend title ("Occlusion", "Lux"). */
		std::string valueLabel;
	};

	/** @brief Marker shapes, so a second property can be told apart from colour. */
	enum class MarkerShape
	{
		Circle,
		Diamond
	};

	/** @brief One labelled point in the world. */
	struct Marker
	{
		RE::NiPoint3 position;  ///< World position, not camera-relative.
		ImVec4 color;
		MarkerShape shape = MarkerShape::Circle;
		std::string label;     ///< Drawn next to the marker; may hold several lines.
		bool problem = false;  ///< Shown when the user picks "Problems only".
	};

	struct MarkersView
	{
		/** @brief Appends this frame's markers. Required. View Modes culls them by distance and screen bounds. */
		std::function<void(std::vector<Marker>&)> collect;
		/** @brief Colours and shapes explained in the legend. */
		std::vector<LegendEntry> legend;
	};

	struct PanelView
	{
		/** @brief Draws the panel into the View Modes page. Required. */
		std::function<void()> draw;
	};

	struct ScreenPassView
	{
		/**
		 * @brief Compute shader path, such as L"Data\\Shaders\\MyFeature\\ViewModes\\MyViewCS.hlsl".
		 * It includes "ViewModes/ScreenPass.hlsli", which declares what View Modes binds: depth at t0,
		 * the output at u0 and ViewModes::Frame at b0. The feature binds its own inputs from t1 and b1.
		 */
		std::wstring shaderPath;
		/** @brief Binds the feature's inputs for this frame; false skips the pass (data not ready). Required. */
		std::function<bool(ID3D11DeviceContext*)> bind;
		/** @brief Draws the legend, into the corner window or the View Modes page. */
		std::function<void()> drawLegend;
	};

	struct DrawViewDefinition
	{
		DrawView view = DrawView::None;
		/** @brief Draws the legend, into the corner window or the View Modes page. */
		std::function<void()> drawLegend;
	};

	/** @brief One debug view of a feature. */
	struct Definition
	{
		/** @brief Stable across versions and unique within the feature; saved in settings ("light_count"). */
		std::string id;
		std::string name;         ///< Translated, shown in the picker.
		std::string description;  ///< Translated, shown as the tooltip.
		/** @brief Translated sub-heading the view is listed under; consecutive views with the same group share it. Empty for none. */
		std::string group;
		Kind kind = Kind::Texture;

		TextureView texture;      ///< Used when kind is Texture.
		MarkersView markers;      ///< Used when kind is Markers.
		PanelView panel;          ///< Used when kind is Panel.
		ScreenPassView pass;      ///< Used when kind is ScreenPass.
		DrawViewDefinition draw;  ///< Used when kind is Draw.

		/** @brief Called every frame the view is active, before drawing; use it to ask the feature to record debug data. */
		std::function<void()> onActive;
		/** @brief Draws the view's own options under it in the View Modes page. */
		std::function<void()> drawOptions;
	};

	/** @brief uvMax for a screen-sized buffer that holds the image in its dynamic-resolution corner. */
	float2 DynamicResolutionUV();

	/** @brief Whether a texture's image sits in the dynamic-resolution corner (screen buffers) or fills it (LUTs, shadow maps). */
	enum class Extent
	{
		Screen,
		Whole
	};

	/**
	 * @brief A Texture definition for a buffer, the common case in one call. Set channels, encoding
	 * and range on the result when the buffer is not a colour image in 0..1.
	 * @param a_getTexture Returns the buffer, or null while there is nothing to show.
	 */
	Definition MakeTextureView(std::string a_id, std::string a_name, std::string a_description, std::function<ID3D11ShaderResourceView*()> a_getTexture, Extent a_extent = Extent::Screen, std::string a_group = {});

	/** @brief A Panel definition for an existing ImGui debug drawing, such as thumbnails with their own controls. */
	Definition MakePanelView(std::string a_id, std::string a_name, std::string a_description, std::function<void()> a_draw, std::string a_group = {});

	// Legend helpers for drawLegend callbacks, so every view's key looks and reads the same.

	/** @brief The Turbo colour map, matching ViewModes::Turbo in ViewModes/ScreenPass.hlsli. */
	ImVec4 TurboColor(float a_x);
	/** @brief Mirrors ViewModes::SkyColor in ScreenPass.hlsli. */
	inline constexpr ImVec4 kSkyColor{ 0.0f, 0.0f, 0.0f, 1.0f };
	/** @brief Mirrors ViewModes::NoDataColor in ScreenPass.hlsli: surfaces the view has nothing to say about. */
	inline constexpr ImVec4 kNoDataColor{ 0.35f, 0.35f, 0.35f, 1.0f };
	/** @brief A colour square followed by its label. */
	void DrawLegendSwatch(const ImVec4& a_color, const char* a_label);
	/** @brief A titled gradient bar (Turbo, or grey when a_turbo is false) with labels under its start, middle and end. */
	void DrawGradientLegend(const char* a_title, bool a_turbo, const std::string& a_min, const std::string& a_mid, const std::string& a_max);
}
