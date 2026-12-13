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

- **Handbag** (`handbag.spz`) and **Boot** (`boot.spz`): AI-generated 3D assets, made
  for the DisplayXR project from product photographs with an image-to-3D service, then
  converted to splats. TODO (licence): record the generating service's output terms and
  the source photographs' rights.
- **KAWS Family** (`kaws_family.spz`): a Gaussian splat capture of the sculpture
  *FAMILY* by the artist KAWS, as exhibited in a gallery. The capture's author and
  licence are unknown. TODO (licence): this is a 3D reproduction of a contemporary
  artwork; confirm the capture's licence and whether its distribution needs the
  artist's or the rights holder's permission before a public release, or replace it.
- **Venus de Milo** (`venus_de_milo.sog`): a photograph of the statue (Louvre, public
  domain) lifted to splats and posted to the DisplayXR Gallery (post `366dfcf1`, image
  `f3fe4c13-02bb-49d3-8cd5-2e9032fa5b24`), photographed by that post's author. The
  shipped copy keeps one third of the splats (adaptive decimation, for the frame rate)
  and the file's camera block, with `camera.device` (make and model) added from the
  gallery's record of the post. TODO (licence): record the photographer's licence grant.

## About-screen text

> Sample scene and icon: "butterfly" Gaussian splat, from the examples of the Spark renderer (sparkjs.dev). Author and licence: TODO.
