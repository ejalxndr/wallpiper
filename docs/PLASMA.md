## KDE (Plasma) portal

Implemented as a Qt Quick/QML plugin, installed as a Plasma 6 Wallpaper KPackage.

### Dependencies

- cmake
- extra-cmake-modules
- qt6-base
- qt6-declarative
- qt6-multimedia, qt6-multimedia-ffmpeg (native video playback)
- mesa (for EGL)
- libx11

On Arch Linux:

```sh
$ pacman -S cmake extra-cmake-modules qt6-base qt6-declarative qt6-multimedia qt6-multimedia-ffmpeg mesa libx11
```

### Build

```sh
$ make build-kde
$ make install-kde
```

1. Open System Settings -> Wallpaper
2. Open the Wallpaper type dropdown at the top of the panel
3. Select Wallpiper

### Native video playback

Video wallpapers are played by the portal itself, decoded on the GPU (VA-API) through
Qt Multimedia, instead of through Wallpaper Engine under Wine, which decodes and copies
every frame on the CPU and can't keep up with 4K video. Wallpaper Engine is paused while
this is active. Set `WALLPIPER_NATIVE_VIDEO=0` to disable it.

[Jump back to README](../README.md#usage5)
