# Third-party notices

## FFmpeg (LGPL v2.1+)

RTVirtualCamera's receive engine uses the FFmpeg libraries (`libavcodec`,
`libavformat`, `libavutil`, `libswscale`) to decode the RTSP stream in user
space. They are linked **dynamically** (separate DLLs shipped alongside the
application), under the terms of the **GNU Lesser General Public License,
version 2.1 or later**. The version actually loaded is shown in the app's
About dialog.

- FFmpeg project: https://ffmpeg.org
- Version: **FFmpeg 9.1**, built from source with the vcpkg `ffmpeg` port
  (9.1, port-version 3), features `avcodec`, `avformat`, `network`, `swscale`.
- Source code: https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz. The exact build
  recipe is in this repository: `vcpkg.json` pins the vcpkg baseline
  (`d07e37a8b507a250a09696253b41e1a82df0240e`), and the vcpkg submodule at
  `external/vcpkg` contains the port used at that baseline
  (`external/vcpkg/ports/ffmpeg`: build script, configure options and the
  port's own patches). Building the solution reproduces the shipped DLLs.
- The build enables only LGPL-compatible components (no `--enable-gpl`, no
  `--enable-nonfree`, no GPL-only libraries such as `libx264`/`libx265`).
- License text: installed next to this file as `ffmpeg-LICENSE.txt` (FFmpeg's
  own license file, from the vcpkg package's `share/ffmpeg/copyright`); also at
  https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html.

Because the FFmpeg libraries are shipped as separate DLLs, an end user may replace
them with a compatible build of their own, as required by the LGPL.
