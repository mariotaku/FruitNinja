# Flatpak

`com.halfbrick.fruitninja.yml` builds the game against the
`org.freedesktop.Platform` 25.08 runtime, using the
[`../linux/`](../linux/README.md) install layout (prefix `/app`).

The manifest builds from this checkout, and the checkout must hold
`FruitNinjaBada/Data` (the original game data, not in git) before you start.
The game data ends up inside the bundle, so do not redistribute it.

```
flatpak install --user flathub org.freedesktop.Platform//25.08 org.freedesktop.Sdk//25.08
flatpak-builder --user --force-clean --install build/flatpak deploy/flatpak/com.halfbrick.fruitninja.yml
flatpak run com.halfbrick.fruitninja
```

The build is offline. CMake's FetchContent dependencies (libwebp, tinyxml2)
and the Python asset-staging packages (Pillow, resvg-py, as wheels) are pinned
sources in the manifest; bump them there. SDL2 (sdl2-compat), FreeType and GL
come from the runtime.

CI (`.github/workflows/linux.yml`) builds x86_64 and aarch64 bundles on every
relevant push and attaches them to a published release.
