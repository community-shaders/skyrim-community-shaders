# Adding View Modes to a Feature

View Modes is a Utility feature that draws debug views over the game: heatmaps, buffer views,
markers in the world and info panels. It has no views of its own. Every view is a
`ViewMode::Definition` that some feature returns from `Feature::GetViewModes()`. View Modes lists
them, lets the user switch them on, and does all the drawing.

Buffers that belong to the renderer rather than one feature, such as the deferred G-buffer, are
View Modes' own definitions (`ViewModes::GetViewModes()`), listed under **Scene Buffers**. Add a
view there only when no feature owns the data.

This guide is written so that an agent can add views to a feature without reading View Modes'
source. The contract is `src/ViewModeDefinition.h`; read it before writing a definition.

Working examples:

- `ScreenSpaceGI::GetViewModes()` (`src/Features/ScreenSpaceGI.cpp`): two Texture views.
- `LightLimitFix::GetViewModes()` (`src/Features/LightLimitFix.cpp`): a ScreenPass, a Markers
  view and a Panel.

## How the user sees it

1. In the View Modes page, the user picks a feature from **Watch a feature...**.
2. The feature's definitions appear under its name: image and marker views as checkboxes, panels
   as tree nodes.
3. Only one **image view** (Texture, ScreenPass or Draw) is on at a time, drawn over the whole frame.
   **Marker views** stack, and panels are drawn in the page.
4. While the menu is open, the active view's options and legend show in the page. Once the menu is
   closed, the legends move to the bottom-left corner, so the user can walk around with the view on.

The same toggles also appear at the end of the feature's own **Debug** section, with nothing to
add: the feature page draws them from `GetViewModes()`. A feature with views but no Debug section
gets one that holds only them. So don't add buffer viewers (`BUFFER_VIEWER_NODE`) for anything a
view already shows; the view is the one place for it.

Views draw over the finished frame, after exposure and tonemapping. A colour always means what the
legend says, whatever the scene brightness.

## Choosing a kind

Pick the first kind that can show what you want. Each one down the list is more work.

| Kind         | Use it for                                                               | You write                                          |
| ------------ | ------------------------------------------------------------------------ | -------------------------------------------------- |
| `Texture`    | A buffer the feature already has, shown full screen                      | A lambda returning the SRV                         |
| `Markers`    | Things at world positions: lights, probes, emitters                      | A lambda appending markers                         |
| `Panel`      | Tables, statistics, lists                                                | An ImGui draw function                             |
| `ScreenPass` | A per-pixel colour computed from depth, world position and your data     | A compute shader and a bind lambda                 |
| `Draw`       | Data that only exists while a draw runs, such as a per-instance LOD tier | A `DrawView` value and a branch in the game shader |

`Draw` is the only kind that changes the game's own output: while it is on, the shaders that check
for it draw debug colours instead of their usual albedo. Prefer the other kinds when the data
survives the frame. Overdraw and per-draw shader cost remain out of scope for every kind.

## Adding views

Override `GetViewModes()` in the feature's header, next to `DrawDebugSection()`:

```cpp
/** @brief <what the views show>, for View Modes. */
virtual std::vector<ViewMode::Definition> GetViewModes() override;
```

Define it in the feature's `.cpp`, inside the file's `I18N_KEY_PREFIX` block so `TKEY` works.
Build each definition in its own scope:

```cpp
std::vector<ViewMode::Definition> MyFeature::GetViewModes()
{
    std::vector<ViewMode::Definition> views;
    {
        ViewMode::Definition view;
        view.id = "thickness";
        view.name = T(TKEY("view_thickness"), "Thickness");
        view.description = T(TKEY("view_thickness_description"), "What the view shows and what to look for.");
        view.kind = ViewMode::Kind::Texture;
        // ...kind-specific fields...
        views.push_back(std::move(view));
    }
    return views;
}
```

Rules for every definition:

- **`id`** is saved in the user's settings as `<ShortName>/<id>`. Never rename an id once it has
  shipped, or users lose that view. Use lower snake case.
- **`name` and `description`** go through `T(TKEY(...))`. Prefix the keys with `view_` so they
  group together in `en.json`. The description is the tooltip: say what the colours mean and what
  a problem looks like.
- **`GetViewModes()` is called every frame** while the page or a view is open. Only build the
  list in it: no allocation of GPU resources, no file access and no expensive work. Create
  resources in `SetupResources()`.
- **Lambdas capture `this`.** A feature is a global that outlives View Modes, so this is safe.
- **Callbacks run on the render thread at present time.** Read GPU resources and render-thread
  members. Never read game-thread-only state, such as forms being edited or the player's
  inventory.
- **Return no texture or no markers when there is nothing to show** (the feature is off, or a
  buffer is missing). Never return a stale or partial resource. View Modes then tells the user the
  view has no data.

### Texture

Most views are one call to `ViewMode::MakeTextureView`:

```cpp
views.push_back(ViewMode::MakeTextureView("wetness", T(TKEY("view_wetness"), "Wetness"),
    T(TKEY("view_wetness_description"), "How wet each surface is. White is soaked."),
    [this]() { return loaded && texWetness ? texWetness->srv.get() : nullptr; }));
```

Pass `ViewMode::Extent::Whole` for a texture that isn't screen-shaped (a LUT, a shadow map, a
noise tile), and a translated group name to list it under a sub-heading. Change `texture` fields
on the returned definition for heatmaps and ranges. One-channel formats show as grey on their
own. Texture arrays, volumes, cubemaps and integer formats can't be shown full screen; give them a
Panel instead (`ViewMode::MakePanelView`) that draws thumbnails with their own controls, as
Physical Sky does.

Post Processing effects are not features: override `PostProcessFeature::GetViewModes()` in the
effect. Post Processing lists them under the effect's name.

The full form, for reference:

```cpp
view.kind = ViewMode::Kind::Texture;
view.texture.getSource = [this]() -> ViewMode::TextureSource {
    if (!loaded || !settings.Enabled || !texThickness)
        return {};
    return { texThickness->srv.get(), ViewMode::DynamicResolutionUV() };
};
view.texture.channels = ViewMode::Channels::R;           // RGB, R, G, B or A
view.texture.encoding = ViewMode::Encoding::Heatmap;     // Color (grey/RGB) or Heatmap (Turbo)
view.texture.rangeMin = 0.0f;                            // value drawn as the low end
view.texture.rangeMax = 100.0f;                          // value drawn as the high end
view.texture.valueLabel = T(TKEY("view_thickness_legend"), "Thickness (units)");
```

- **`uvMax`**: screen-sized buffers hold the image in the dynamic-resolution corner, so use
  `ViewMode::DynamicResolutionUV()`. A buffer that always covers its whole size (a lookup table,
  a fixed-size map) uses `{ 1, 1 }`.
- Half-resolution screen buffers work unchanged; the texture is sampled by UV.
- **Pick the range from the data's real values**, not 0..1 by habit. The user can drag the range
  in the page, but the default should already show something useful.
- **Use `invert`** when the buffer stores the opposite of what reads naturally. For example, SSGI
  stores occlusion but its view shows visibility.
- Use `Heatmap` for a single quantity whose magnitude matters, such as a count, distance or cost.
  Use `Color` for images (albedo, normals) and for 0..1 masks.
- The legend is generated from these fields. Texture views have no `drawLegend`.

### Markers

```cpp
view.kind = ViewMode::Kind::Markers;
view.onActive = [this]() { recordDebug = true; };   // only if the data is gathered on request
view.markers.collect = [this](std::vector<ViewMode::Marker>& a_markers) {
    for (const auto& probe : debugProbes) {
        a_markers.push_back({
            .position = probe.worldPosition,     // world space, NOT camera-relative
            .color = probe.valid ? Util::Colors::GetSuccess() : Util::Colors::GetError(),
            .shape = ViewMode::MarkerShape::Circle,
            .label = probe.name,                 // "\n" for extra lines
            .problem = !probe.valid,             // shown when the user picks "Problems only"
        });
    }
};
view.markers.legend = {
    { Util::Colors::GetSuccess(), T(TKEY("view_probe_valid"), "Valid") },
    { Util::Colors::GetError(), T(TKEY("view_probe_invalid"), "Invalid") },
};
```

- View Modes projects the markers and culls them by distance and screen bounds, so append every
  marker.
- Colour shows the most important property. A shape (`Diamond`) can show a second, yes/no
  property; say what it means in `description`.
- Every colour you use needs a legend entry. Take colours from `Util::Colors` / `ThemeManager`,
  as the rest of the UI does.
- **Positions must be world space.** CS shader data is often camera-relative (`positionWS` in LLF
  is world minus eye position). Add the eye position back, or keep the `RE::NiPoint3` the game
  gave you.

### Panel

```cpp
view.kind = ViewMode::Kind::Panel;
view.panel.draw = [this]() { DrawProbeTable(); };
```

The panel draws inside a tree node in the View Modes page, only while the menu is open and the
node is expanded. Follow the repo's ImGui rules: `T()` for every string, paired `BeginTable` /
`EndTable`, theme constants, and `ImGuiListClipper` for long lists. If the panel needs recorded
data, request it inside `draw` (for example `recordDebug = true;`): the panel is only drawn while
someone is looking at it.

### ScreenPass

Use this only when no buffer already holds the answer, and the answer can be computed per pixel
from the surface position plus your feature's GPU data.

C++:

```cpp
view.kind = ViewMode::Kind::ScreenPass;
view.pass.shaderPath = L"Data\\Shaders\\MyFeature\\ViewModes\\MyViewCS.hlsl";
view.pass.bind = [this](ID3D11DeviceContext* a_context) { return BindMyView(a_context); };
view.pass.drawLegend = [this]() { DrawMyViewLegend(); };
```

`BindMyView` fills your own constant buffer, created in `SetupResources()` and named with
`Util::SetResourceName` or the `ConstantBuffer` constructor. It binds your inputs at
**t1 and up, b1 and up, and s0 and up**, and returns `false` if the data isn't ready. View Modes
has already bound depth at t0, the output at u0 and the frame constants at b0. It saves and
restores all pipeline state around the call, so bind freely and don't unbind.

Shader, in `features/<Feature>/Shaders/<Feature>/ViewModes/MyViewCS.hlsl`:

```hlsl
#include "ViewModes/ScreenPass.hlsli"

StructuredBuffer<MyData> Data : register(t1);

// Mirrors MyFeature::MyViewCB.
cbuffer MyViewParams : register(b1)
{
    float ScaleMax;
    float3 pad0;
};

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID)
{
    ViewModes::Pixel pixel;
    if (!ViewModes::GetPixel(dispatchID.xy, pixel))
        return;  // off-image or sky; sky is already written

    // pixel.uv, pixel.depth, pixel.viewDepth, pixel.positionWS (camera-relative)
    float value = ...;

    float3 color = value <= 0 ? ViewModes::NoDataColor : ViewModes::Turbo(value / ScaleMax);
    ViewModes::Write(pixel.coord, color);
}
```

- **Every pixel `GetPixel` accepts must be written**, or it shows the previous view's colour.
- `pixel.positionWS` is camera-relative, the same space as CS's own GPU data such as LLF lights.
- Use `ViewModes::Turbo` for magnitudes, `NoDataColor` for "nothing here", and a saturated colour
  outside Turbo (magenta) for "over a limit". Mirror each special colour in the legend.
- Don't include `Common/SharedData.hlsli` or `Common/FrameBuffer.hlsli`: their buffers aren't bound
  at present time. Pass anything you need in your own constant buffer.
- The shader is compiled at runtime the first time the view is shown. A compile failure disables
  that view only, with a message in the page and in the log.

Legend: draw it with the helpers in `ViewModeDefinition.h`, so every view's key looks the same:

```cpp
void MyFeature::DrawMyViewLegend() const
{
    ViewMode::DrawGradientLegend(T(TKEY("view_my_legend"), "What the colours measure"), true, "0", "50", "100+");
    ViewMode::DrawLegendSwatch(ViewMode::kNoDataColor, T(TKEY("view_my_none"), "None"));
    ViewMode::DrawLegendSwatch(ViewMode::kSkyColor, T(TKEY("view_my_sky"), "Sky"));
}
```

### Draw

A per-draw view needs a value in `ViewMode::DrawView` (`src/ViewModeDefinition.h`; append only) and
a branch in the shader that draws the geometry. While the view is the active image view, View
Modes publishes its value as `SharedData::viewModesSettings.DrawView` in the shared feature buffer;
otherwise it is 0, so the branch costs one uniform test per pixel.

```cpp
view.kind = ViewMode::Kind::Draw;
view.draw.view = ViewMode::DrawView::GrassLODTiers;
view.draw.drawLegend = [this]() { /* swatches matching the shader's colours */ };
```

```hlsl
if (SharedData::viewModesSettings.DrawView == 1)  // ViewMode::DrawView::GrassLODTiers
	baseColor.xyz = TierColor(input.LodTier);
```

Replace the albedo rather than the final colour, so lighting still shows the shape and the deferred
and forward paths both pick it up. Reference: `GrassOptimizations::GetViewModes()` and
`ApplyLODTierView` in `package/Shaders/RunGrass.hlsl`. These shaders are compiled at runtime, so
validate every permutation the branch sits in.

## Options

`drawOptions` draws controls under the view's checkbox while it is on. Use it for things like
scale tops and thresholds. Store the values as plain members of the feature, not in its
`Settings`: they are debug state, and a `Settings` change would need an `.ini` version bump.
Texture views already get a Range control; don't add another.

## Checklist

1. `GetViewModes()` declared with a doc comment in the header and defined in the `.cpp`.
2. Each `id` is stable, unique within the feature, and in lower snake case.
3. Every string goes through `T(TKEY("view_..."))`. Afterwards, run
   `python tools/extract-i18n.py --write` and `python tools/sort-i18n.py --write --prune-extra`.
4. Texture views return `{}` when the feature is off, and use `DynamicResolutionUV()` for
   screen-sized buffers.
5. Marker positions are world space, and every colour has a legend entry.
6. A ScreenPass shader compiles: `python tools/validate-runtime-shaders.py --from-source`. Its
   constant buffer has a `// Mirrors` note on both sides, and its C++ struct has
   `STATIC_ASSERT_ALIGNAS_16`.
7. New D3D resources are named.
8. Build with `./BuildDevFast.bat`. Then in game, watch the feature in View Modes, turn each view
   on, close the menu, and check that the legend explains every colour on screen.
