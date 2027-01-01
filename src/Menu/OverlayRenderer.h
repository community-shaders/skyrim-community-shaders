#pragma once

class Menu;

/** @brief Draws CS's ImGui frame: the status card, the menu or an editor, and the features' overlays. */
class OverlayRenderer
{
public:
	/** @brief Render thread, once a frame. Takes the queued input first, and draws nothing while there is nothing to show. */
	static void RenderOverlay(Menu& menu);

	/** @brief Whether an Effects 11 file failed to load or cannot run, also while Hide Errors keeps the message off the screen. */
	static bool HasEffectErrors();

private:
	/** @brief Before the ImGui frame, the only safe place to change the font atlas. */
	static void HandleFontReload(Menu& menu);
	static void InitializeImGuiFrame(Menu& menu);
	static void RenderFirstTimeSetupOverlay();
	static void RenderFeatureOverlays();
	static void FinalizeImGuiFrame();
};