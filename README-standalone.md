# Standalone Flip 3D

Windows 11 x64, MSVC 2022 and Windows SDK are required. Open this folder in
Visual Studio as a CMake project, or run:

```powershell
cmake -S . -B D:\Build\Flip3D -G "Visual Studio 17 2022" -A x64
cmake --build D:\Build\Flip3D --config Release
```

The executable and `config.ini` will be in `D:\Build\Flip3D\Release`.
Launch the executable. Use the tray icon to reload config or exit.
F1, F2, F3 choose Windows, AMOLED and Glass themes while the switcher is open.
Mouse wheel over a window card adjusts that process's default output audio
sessions, if any. The wheel elsewhere moves selection.

This port preserves the original capture, layout and DirectComposition
renderer. Unlike the Windhawk mod, it has no explorer injection. A standard
desktop process cannot intercept secure desktop input or input from higher
integrity applications. Running elevated may improve coverage, but those
Windows boundaries still apply.

Original Windhawk mod: Alt+Tab Flip 3D by caliberda, version 1.8.0, MIT.
