# Changelog

Changes to the patched `openslide-bin` wheel. The changes in OpenSlide itself
are in the `CHANGELOG.md` at the root of the repository.

## 4.0.1+vmic.mds.mdsx

- Motic (`.mdsx` and `.mds`) support.
- Fixed: opening a PreciPoint VMIC file could read past the end of a buffer.

## 4.0.1+vmic.2

- The Docker image is also published to GitHub Packages, as
  `ghcr.io/twpkevin06222/patched_openslide`. The library is unchanged from
  4.0.1+vmic.1.

## 4.0.1+vmic.1

- Based on OpenSlide 4.0.1: new ARGOS AVS, Huron TIFF and Zeiss CZI support, and
  the fix for a memory write with crafted Ventana BIF files (CVE-2026-48977).
- DICOM: use OpenSlide 4.0.1's support for levels split into multiple files
  instead of this fork's. Slides with missing parts are now rejected.
- DICOM: JPEG 2000 colors now follow the slide's metadata. Slides that declare
  the wrong color space, such as the `JP2K-33003-1` sample, show wrong colors.
- Fixed: a crafted Ventana BIF file could overflow the stack.

## 4.0.0+vmic.1

- PreciPoint VMIC (`.vmic`) support.
- Fixes for Ventana BIF (DP 200 slides, tile placement) and DICOM.
