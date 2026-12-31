# The Library and the viewer chrome (every leg)

The Splat Viewer opens scenes from an in-app **Library**: a full-window grid with
Samples, Recent and the user's folders, plus "Other files..." for the system file
dialog. The same HUD carries the **viewer chrome** (the shared DisplayXR UI kit,
`displayxr::ui`) while the Library is hidden. Both are ported from the Model Viewer's
`model_common/browser/` (same files, renamed to the `gsbrowser` namespace) and sit on
displayxr-common's `displayxr::browser` (the page) and `displayxr::ui` (the chrome).

## How it is drawn

One full-window `XR_DXR` window-space layer (x = y = 0, w = h = 1, disparity 0),
submitted last in `xrEndFrame`: the chrome and the page are 2D at the screen plane.
While the Library shows, the panel is asked for its 2D mode and handed back its
previous one on close (`gsbrowser::update_mode_borrow`); with the page's 2D | 3D switch
on, the panel stays in 3D and the grid's tiles are drawn into the projection atlas
instead of the scene (`gsbrowser::render_grid_3d`, `grid_3d_renderer.cpp`, shaders
`3dgs_common/shaders/grid_3d.{vert,frag}`), one view of each thumbnail per tile.

## Samples and thumbnails

`sample_splats.h` is the list (data: one row per sample). A sample's thumbnail is
`thumbs/<stem>_2x1.png`: 1024 x 512, two 512 px views side by side (left | right),
rendered through the viewer's own rig. The 2D page shows the left view; the 3D grid
shows both. A sample with no thumbnail shows the plain glyph. The files live once, in
`android/src/main/assets/thumbs/` (the APK ships them as assets); the desktop builds
copy them next to the executable (`browser.cmake`'s `gs_copy_browser_samples`), and the
Windows installer, the macOS `.app` (`Contents/Resources/thumbs/`) and the `.deb`
install them beside the binary.

## The viewer chrome

`browser_hud.cpp` builds the kit's `ChromeFrame` from the leg's `ViewerState`:

- **Top bar:** back to the Library (standalone only), the scene's file name, Open, More.
- **Dock:** 2D | 3D, auto-rotate (disabled on a photo scene, on either rig: no turntable), reset,
  and **View: Object / Scene** when the loaded scene can take either rig. A right-edge
  rail in a landscape window, a bottom bar in a portrait one.
- **More:** see-through (where the leg has it), the 3D depth stepper (on Android each rig keeps
  its own value; a photo's 100 % is the photo as authored; kept between runs in `depth.txt`,
  `gs_depth_memory.h`), Focus (`ViewerState::focus_available`:
  Android, camera rig only; steps the zero-parallax plane, `gs_photo_focus.h`), render quality (a
  stepper, where the leg fills `ViewerState::quality`: Android), ghost hands
  (where the leg tracks hands), info, keyboard shortcuts (desktop).
- **Chips:** a setting change (2D / 3D, auto-rotate, the rig, 3D depth, focus, render quality, hands, leaving
  see-through, a reset) shows a short chip, derived from the `ViewerState` diff.
- **Wait animation:** while a scene loads, a ring of dots with "Loading" in the middle of the
  canvas (`ViewerState::loading`, from `GsLoadQueue::UpdateWait`); the old scene is not drawn meanwhile.

In 3D the chrome fades after 4 s without input and the pointer brings it back; in 2D it
stays. In see-through mode there is no UI at all and no chip. A press on the chrome
(`gsbrowser::chrome_hit`) belongs to it and never orbits the scene. Capture aids:
`DXR_GS_CHROME=pin|hide|help|more`, `DXR_GS_BROWSER=0|open|scene`.

## Framing clear of the chrome

`common/splat_safe_area.h`: the display-rig fit runs on the rect the chrome leaves
(`gsbrowser::chrome_content_area`, the chrome as laid out, so auto-hide does not move
the scene), its vH is scaled back to the window, and the scene is centred in that rect
by a display-plane offset on the rig pose. Depth is untouched. The camera (photo) rig
keeps the whole window: its frustum comes from the capture intrinsics, and its rest
view is the photograph.

## Files

- `browser_hud.{h,cpp}`: the HUD (swapchain, ImGui, the page, the chrome, chips).
- `splat_provider.{h,cpp}`: a `dxr::browser::ContentProvider` over the catalog.
- `desktop_places.{h,cpp}`: samples beside the binary, Recent and folders, persisted
  under `%APPDATA%\DisplayXR\GaussianSplat`,
  `~/Library/Application Support/DisplayXR/GaussianSplat` or
  `$XDG_CONFIG_HOME/displayxr/gaussiansplat`; `FileSplatIo`. Android:
  `android/src/main/cpp/browser/asset_splat_io.{h,cpp}`.
- `splat_browser.{h,cpp}`: the page's view.
- `grid_3d_renderer.{h,cpp}`: the 3D grid.
- `from_mediaplayer/`: the thumbnail atlas and colour policy, shared with the player.
