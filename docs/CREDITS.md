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

## The reveal of a scene that has just loaded

The motion is the DisplayXR web SDK's "assemble" effect. Its hash and noise functions
(`3dgs_common/shaders/reveal.glsl`, mirrored in `3dgs_common/gs_reveal.h`) are adapted from
the PlayCanvas engine, `scripts/esm/gsplat/shader-effect-dissolve.mjs` (v2.22.3), under the
MIT licence:

> Copyright (c) 2011-2026 PlayCanvas Ltd.
>
> Permission is hereby granted, free of charge, to any person obtaining a copy
> of this software and associated documentation files (the "Software"), to deal
> in the Software without restriction, including without limitation the rights
> to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
> copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in
> all copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
> OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
> THE SOFTWARE.

## About-screen text

> Sample scene and icon: "butterfly" Gaussian splat, from the examples of the Spark renderer (sparkjs.dev). Author and licence: TODO.
