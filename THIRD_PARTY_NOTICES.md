# License and third-party attributions

## funger2vita

Copyright (C) 2026 funger2vita contributors.

Unless a file or portion states otherwise, the original source code and
documentation of this project are free software: you may redistribute and/or
modify them under the GNU General Public License, version 3 or, at your option,
any later version. SPDX identifier: **GPL-3.0-or-later**.

This project is distributed without any warranty, including the implied
warranties of merchantability or fitness for a particular purpose. See
[LICENSE](LICENSE) for the complete GNU GPL version 3 text.

Third-party portions retain their original copyright notices and licenses.
This project does not claim authorship of those portions or relicense them
independently of their original terms.

## Engine and compatibility work

| Component | Attribution and scope | Retained license |
| --- | --- | --- |
| RPG Maker MV core scripts | Copyright (c) 2015 KADOKAWA CORPORATION./YOJI OJIMA. Includes the MV-compatible autotile layout tables used by the native renderer. Upstream: [rpgtkoolmv/corescript](https://github.com/rpgtkoolmv/corescript). The native C++ runtime is not the original JavaScript engine. | [MIT](LICENSES/RPG-Maker-MV-MIT.txt) |
| Ultra Mode 7 | Copyright (c) Boris "Blizzard" Mikić. Credit for the camera/projection conventions used by the native compatibility implementation. The license text supplied with Ultra Mode 7 v1.7.6 is preserved verbatim; its own label is "BSD License 2.0", but the supplied text contains three conditions. | [Supplied BSD-style notice](LICENSES/Ultra-Mode-7.txt) |

Compatibility with externally supplied plugins, including Yanfly, Fallen Angel
Olivia, HimeWorks, Galv, Victor Sant and SumRndmDde plugins, does not place those
plugins under this project's GPL license. Their original authors retain their
rights and their respective license conditions. A compatibility credit is not a
claim that an original implementation was independently authored, nor does it
grant permission to redistribute a restricted plugin.

## Libraries

Libraries are obtained separately through the build system, package manager or
SDK. The following notices cover the identified direct dependencies and common
linked dependencies. Copies of the installed dependency-package notices are
retained without removing their component-specific terms.

| Component | Copyright / attribution | License notice |
| --- | --- | --- |
| SDL2 | Sam Lantinga and SDL contributors | [zlib-style notice](LICENSES/sdl2.txt) |
| SDL2_image | SDL_image contributors; codec-specific terms also apply | [Package notice](LICENSES/sdl2-image.txt) |
| SDL2_mixer | SDL_mixer contributors; codec-specific terms also apply | [Package notice](LICENSES/sdl2-mixer.txt) |
| nlohmann/json | Niels Lohmann and contributors | [Installed package MIT notice](LICENSES/nlohmann-json.txt); [CMake fallback v3.11.3 MIT notice](LICENSES/nlohmann-json-3.11.3.txt) |
| FreeType | David Turner, Robert Wilhelm, Werner Lemberg and FreeType contributors. This software is based in part on the work of the FreeType Team. The FreeType License (FTL) option is used for this project. | [Package licenses, including FTL](LICENSES/freetype.txt) |
| libvorbis / libvorbisfile | Xiph.org Foundation and contributors | [BSD-style notice](LICENSES/libvorbis.txt) |
| libogg | Xiph.org Foundation and contributors | [BSD-style notice](LICENSES/libogg.txt) |
| libpng | The PNG Reference Library authors and contributors | [Package license](LICENSES/libpng.txt) |
| zlib | Jean-loup Gailly and Mark Adler | [zlib notice](LICENSES/zlib.txt) |
| bzip2, when linked | Julian Seward and contributors | [License](LICENSES/bzip2.txt) |

The exact versions and additional codec/runtime dependencies depend on the
toolchain and build configuration. These notices are a basic inventory, not a
substitute for retaining the notices of the components actually distributed.

## External tools and platform software

VitaSDK, PSP2Tooling, vcpkg, CMake, compilers and FFmpeg are external development
or asset-preparation tools, not vendored as part of this repository. Their
individual licenses still apply if they or their runtime components are
redistributed. VitaSDK is a collection of components, not a single license.
References to platform APIs do not grant rights to proprietary platform software.

Distributions of compiled applications must include applicable third-party
notices and satisfy the GPL's Corresponding Source requirements. Additional
licenses may apply to bundled DLLs, statically linked libraries, codecs and
compiler runtimes. This file does not replace those requirements.

## Original game and assets

Fear & Hunger 2: Termina, its original artwork, audio, fonts, text, maps,
databases and separately supplied plugins remain the property of their
respective rights holders. They are not licensed under this project's GPL
grant. Users must supply their own lawfully obtained game files.

Neither this license nor these credits grant permission to redistribute
original game content or imply endorsement by its creators or dependency authors.
