# SFM Plugins

Source code for SFM Keyframe Hitbox Patch

* Based off of [ficool2's plugins](https://github.com/ficool2/sfm_plugins)


## Building

Visual Studio 2022 or newer is required with MSVC build tools downloaded.

OptiFilm also needs the Win32 Source Filmmaker SDK for `VEngineCvar007`. Set the
`SfmSdkDir` environment variable or MSBuild property to the SDK's `src` directory.
The default is `external\sfm-sdk\src` under this repository. It should contain
`public\tier1\tier1.h` and the matching `tier1.lib`, `tier0.lib` and
`interfaces.lib` in `lib\public`. The SDK is a build dependency only.

Open the `sfm_plugins.sln` and build. 

I recommend changing the Output directories to your SFM's `addons` folder in `usermod`.
