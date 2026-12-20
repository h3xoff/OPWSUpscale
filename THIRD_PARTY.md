# Third-party material

OPWSUpscale's own code is under the [MIT licence](LICENSE). This file lists everything else the project contains,
uses or relies on.

## Included in the source and in `OPWSUpscale.asi`

### font8x8 (public domain)

- What: the glyph data of `font8x8_basic` (printable ASCII), used by the on-screen HUD. File:
  [`src/upscale/font8x8.h`](src/upscale/font8x8.h).
- Source: "font8x8" by Daniel Hepper, <https://github.com/dhepper/font8x8>.
- Licence: public domain. The upstream header credits its origin, also public domain: an 8x8 font by Marcel Sondaar
  and International Business Machines (the public-domain VGA fonts).

## Not included: needed at run time, installed by the user

### OptiScaler (GPL-3.0)

- What: runs the upscaler (DLSS, FSR 3.1, FSR 4, XeSS...). <https://github.com/optiscaler/OptiScaler>
- OptiScaler is **not distributed** with OPWSUpscale and is **not linked at build time**. No OptiScaler code or header
  is copied into this project. You download and install OptiScaler yourself; at run time OPWSUpscale finds the loaded
  module that exports the NGX D3D11 entry points (`NVSDK_NGX_D3D11_*`) and calls them.
- The part of the NGX ABI the mod calls is declared in [`src/upscale/ngx_abi.h`](src/upscale/ngx_abi.h) from the
  public binary interface (values and the parameter-map interface layout), without NVIDIA or OptiScaler headers.
- OptiScaler's own licence and the licences of the components it ships are in its download.

### Ultimate ASI Loader (MIT)

- What: loads `OPWSUpscale.asi` into the game (`winmm.dll` in the game folder).
  <https://github.com/ThirteenAG/Ultimate-ASI-Loader>
- Not distributed with OPWSUpscale: it is installed by the companion mod OPWSFix
  (<https://github.com/h3xoff/OPWSFix>).

## Trademarks

- DLSS is NVIDIA's, FSR (FidelityFX Super Resolution) is AMD's and XeSS is Intel's. They are run by OptiScaler;
  OPWSUpscale contains no code from any of them.
- ONE PIECE WORLD SEEKER belongs to its rights holders. OPWSUpscale is an unofficial mod, not affiliated with or
  endorsed by them.
