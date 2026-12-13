# Gaussian Splat: credits

## App icon and bundled sample scene

The Gaussian Splat icon shows a render of the bundled sample scene `butterfly.spz`.

- Known: it is the sample scene used by the open-source Spark renderer's examples, served at <https://sparkjs.dev/assets/splats/butterfly.spz>.
  The Spark code is MIT-licensed, (c) 2025 World Labs Technologies, Inc. (<https://github.com/sparkjsdev/spark>).
- The example asset list publishes no licence, author or source for the splat, and the code licence does not cover it.
- TODO (licence): obtain the splat's licence and author from the Spark maintainers (or written permission) and complete this entry.

## The Library's other samples

These four are not in git: they are assets of this repository's `sample-splats-v1`
pre-release, fetched and sha256-verified at build time (`assets/remote_samples.json`).
The Android build ships a thinned copy of the three large ones (the manifest's `android`
entries), made with adaptive decimation, under the same file name.

- **KAWS Family** (`kaws_family.spz`): a Gaussian splat capture of the sculpture
  *FAMILY* by the artist KAWS, as exhibited in a gallery. The capture's author and
  licence are unknown. TODO (licence): this is a 3D reproduction of a contemporary
  artwork; confirm the capture's licence and whether its distribution needs the
  artist's or the rights holder's permission before a public release, or replace it.
- **Venus de Milo** (`venus_de_milo.sog`, release assets `venus_cover.sog` and
  `venus_cover_mobile.sog`): a photograph of the statue (Louvre, public domain) lifted to
  splats and posted to the DisplayXR Gallery as the cover picture of post `366dfcf1`
  (image `08b53de9-ba61-4e60-81d1-9b141bf84092`), photographed by that post's author.
  Visitors in the gallery appear in the picture and are kept as photographed. The
  desktop file is the full scene; the Android copy keeps one third of the splats. Both
  keep the file's camera block, with `camera.device` (make and model) added from the
  gallery's record of the post. TODO (licence): record the photographer's licence grant.
- **Zafra Castle** (`zafra_castle.sog`) and **Stonehenge** (`stonehenge.sog`): Gaussian
  splat scans of the two heritage sites, from the F1000 project (the same scenes it
  serves). Converted to SOG v3 with an authored opening viewpoint (`camera.kind`
  `"authored"`) added; the splats are unchanged on desktop, and the Android copies keep
  about 400,000 splats each. Source and licence: to confirm.

## About-screen text

> Sample scene and icon: "butterfly" Gaussian splat, from the examples of the Spark renderer (sparkjs.dev). Author and licence: TODO.
