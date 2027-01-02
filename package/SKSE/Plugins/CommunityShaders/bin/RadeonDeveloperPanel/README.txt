Radeon Developer Panel command line tool, from AMD's Radeon Developer Tool Suite
(Radeon Developer Panel 3.5.1, Radeon GPU Detective 1.6.3).

Community Shaders starts RadeonDeveloperPanelCLI.exe at game start when the
"AMD GPU capture" setting on Settings > Diagnostic Capture is not Off. It records
an RGP profile or an RGD crash dump into
<SKSE log folder>\AmdGpuCapture\<date>-<time>\, and the diagnostic capture adds
it to its zip. rgd.exe writes the text and JSON summaries beside a crash dump.

The tools are MIT licensed: see ..\..\Licenses\LICENSE-RadeonDeveloperPanel-MIT.txt.
Third-party notices: ..\..\Licenses\NOTICES-RadeonDeveloperPanel.txt and
..\..\Licenses\NOTICES-RadeonGPUDetective.txt.
The MSVC runtime DLLs in this folder are Microsoft's redistributable files that
ship with the suite. They sit in their own folder so they do not replace the
ones other DLLs load.
