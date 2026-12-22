# Engine ports

One page per engine subsystem that Community Shaders took over: what the game does (with SE and AE addresses), and how the port replaces it.
Use these pages when you change a port or need to know how the engine behaves. They are not needed to write a feature.

Read them with this in mind:

- **Every port runs in every graph mode.** There are no switches per port. Where a page still says "with `CS_ORG_BINK=1`",
  `CS_ORG_SCALEFORM`, `CS_ORG_IMAGESPACE`, `CS_ORG_LOADING_THREAD`, `CS_ORG_VOLUMETRIC_LIGHTING` or a similar name, read
  "in a graph mode". The switches that exist are in [render-graph.md](../render-graph.md#switches).
- **The addresses and engine behaviour are the lasting part.** Status notes, run names and frame numbers describe the port when it was
  written. Where a page and the code disagree, the code is right.
- **The code is in `src/EnginePorts/`**, except sky, water, blood and shadow masks, which are DCLF families in
  `src/Features/DrawcallLimitFix/`, and Volumetric Lighting, in `src/Features/VolumetricLighting/`.
