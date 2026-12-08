# LibretroDroid
LibretroDroid is a simple C++ LibRetro frontend library for Android. It's powering [Lemuroid](https://github.com/Swordfish90/Lemuroid).

### Supported features:
* 2D Cores
* GL Cores
* Audio
* Gamepad events
* Serialization and Deserialization of game states
* Serialization and Deserialization of SaveRAM
* Shader effects (`Default`, `CRT`, `LCD`, `Sharp`, `CUT`/`CUT2`/`CUT3`, `AANN`, `Pixel_AA`, `Smuberstep`, `Pixellate`, `Sharp-Bilinear`, `ZFastCRT`, `Fake-CRT-Geom`, `CRT-Geom`, `DOT`, `LCD-Grid-V2`, `Retro-V2`, `SuperEagle`, `SABR`, `xBRZ-Freescale`, `3xBRZ`, `ScaleFX`, `ScaleFX-Hybrid`, `ScaleFX+rAA`, `FidelityFX-CAS` post-sharpening, and composable `Mix-Frames` temporal motion blur)
* Aspect ratio modes (`Original`, `Stretch`, `4:3`, `16:9`) & universal overscan cropping
* RetroAchievements (`rcheevos`) & live gameplay rewind buffer
* Touchscreen
* Multiple disk support
* Core variables

### Tested working cores:
* Stella
* Gambatte
* mGBA
* Mupen64Plus
* Snes9x
* QuickNES
* fceumm
* nestopia
* PPSSPP
* fbneo
* picodrive
* Genesis Plus GX
* DeSmuME
* PCSXReARMed

### Setup
LibretroDroid can be added to a standard build.gradle file.
```
[app/build.gradle]
dependencies {
    ...
    implementation 'com.github.swordfish90:libretrodroid:<version>'
    ...
}
```
