FFmpeg headers and import libraries for the frontend's preview clips
(aae/aae/gui/frontend_video.cpp).

Version: FFmpeg 7.1.2, as built by vcpkg (port ffmpeg 7.1.2#2, triplet
x64-windows). Copied from the vcpkg "installed" tree on 2026-11-23:

  include/libavcodec, libavformat, libavutil, libswscale, libswresample
  lib/avcodec.lib, avformat.lib, avutil.lib, swscale.lib   (import libraries)
  COPYRIGHT.txt                                              (vcpkg's copyright file)

Windows x64 only. The matching runtime DLLs are NOT in the repository
(*.dll is ignored); they have to sit beside aae.exe:

  avformat-61.dll  avcodec-61.dll  avutil-59.dll  swscale-8.dll  swresample-5.dll

They are optional. The emulator delay-loads them (DelayLoadDLLs in
aae.vcxproj), and without them it runs normally and shows no preview clips.

Headers, import libraries and DLLs must all be the same FFmpeg version. If
vcpkg's MSBuild integration is active on the build machine it also offers its
own avcodec.lib and friends to the linker, so keep this copy in step with the
vcpkg-installed version, or the two will disagree.

To update: copy the same folders and files from a newer build, change the DLL
names in aae.vcxproj (DelayLoadDLLs) and in fevid::available(), and rebuild.
