# Pinned NVENC API header

The `ffnvcodec/nvEncodeAPI.h` file in this directory is copied from
[FFmpeg/nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers),
tag `n13.1.15.0` (Video Codec SDK 13.1.15).

- Upstream tag: `n13.1.15.0`
- Upstream file blob: `f059ac07ae25107beb855aa7f38b63872835c80a`
- API version declared by the header: 13.1

OBS's current prebuilt `obs-deps` package contains the 13.0.19 headers. This
pinned 13.1 header is placed before the package include directory for the
NVENC plugin and its capability-test executable. The installed `obs-deps`
package continues to provide the CUDA and dynamic-loader headers.

The header retains its original NVIDIA copyright and permission notice.
Do not modify the vendored header independently; update it from a reviewed
upstream tag and update the provenance above.

**Runtime requirement:** The NVIDIA driver must expose NVENC API 13.1 or newer.
NVIDIA's nv-codec-headers 13.1.15.0 release notes list driver 610.0 or newer on both Linux and Windows.
