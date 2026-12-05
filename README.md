<h1 align=center>qView</h1>

<p align=center>qView is an image viewer designed with minimalism and usability in mind.</p>

<h3 align=center>
    <a href="https://interversehq.com/qview/">Visit the website</a>
</h3>

<h4 align=center>
    <a href="https://interversehq.com/qview/download">Downloads</a> |
    <a href="https://interversehq.com/qview/changelog">Changelog</a> | <a href="https://interversehq.com/discord">Discord</a>
</h4>

<p align=center>
    <a href="https://interversehq.com/qview/download">
        <img alt="Downloads shield" src="https://img.shields.io/github/downloads/jurplel/qview/total?color=blue&style=flat-square">
    </a>
    <a href="https://aur.archlinux.org/packages/qview/">
        <img alt="AUR shield" src="https://img.shields.io/aur/version/qview?style=flat-square">
    </a>
    <a href="https://formulae.brew.sh/cask/qview">
        <img alt="Homebrew cask shield" src="https://img.shields.io/homebrew/cask/v/qview?style=flat-square">
    </a>
</p>

<p align=center>
    <img alt="Screenshot" src="https://interversehq.com/qview/assets/img/screenshot3.png">
</p>

## Changes in this fork

This fork adds a few features on top of upstream qView, focused on opening large
images quickly, a more configurable titlebar, and optional GPU rendering.

### Faster opening of large images

- Large images are first decoded at a reduced preview size (JPEG DCT scaling), so
  the image appears almost immediately; the full-size decode finishes in the
  background and seamlessly replaces the preview without resetting zoom or pan.
- Redundant `ARGB32_Premultiplied` conversions are skipped when the decoded image
  already matches.

### Directional preloading

- The old preloading presets were replaced by a distance (0-10 images) plus a
  "only preload in the browsing direction" toggle. When enabled, pressing
  next/previous preloads the next two (or N) images ahead in that direction only;
  otherwise both sides are preloaded.
- Files too large for the image cache are preloaded as downscaled previews instead
  of being skipped, so paging through folders of huge images stays fast.
- Existing `preloadingmode` settings are migrated automatically.

### Configurable titlebar text

- The titlebar presets were replaced by per-component checkboxes: index (i/N),
  file name, dimensions, file size, aspect ratio, zoom percentage, and the
  "qView" suffix, in any combination.
- Aspect ratio shows as a reduced integer ratio (e.g. `3:2`) or a decimal form
  (e.g. `2.19:1`) for awkward values.
- The zoom percentage updates live while zooming and always refers to the
  original image's pixels, so 100% means 1:1.
- Existing `titlebarmode` settings are migrated automatically.

### Zoom shortcuts

- `1` zooms to 100%, `2` zooms to 200%, `0` fits the window. All are rebindable
  in Settings → Shortcuts.

### Optional GPU rendering (experimental, off by default)

- Settings → Window → "GPU rendering (experimental)" switches the view to a
  `QOpenGLWidget` viewport, with automatic fallback to the raster viewport when
  the OpenGL context cannot be created.
- Display textures are capped at the driver's maximum texture size (max 8192 px)
  while the full-size image remains the decode source; under the GPU path, CPU
  rescaling only runs when shrinking below 0.5× since the GPU handles the rest.
- Applies to new windows. If the image area renders blank, disable it — the
  feature has only been verified to build, not on every driver/platform
  combination.

### Building

The GitHub Actions workflow builds all supported targets on every push and
publishes the packaged artifacts to the rolling `nightly` prerelease. Pushing a
tag starting with `v` (e.g. `v7.0.1`) builds the same matrix and creates a
formal GitHub Release with the artifacts attached.
