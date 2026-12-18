Native port of fear and hunger 2 for the ps vita. The port has some minor enhancements like widescreen, and targets 960x544@30fps with no overclock and 60fps with overclocking. Ai was used heavily in the development process (a fact which I am not proud of) as I did not want to go by hand translating several thousand lines of javascript to c++. The port is also in beta right now, the main content should be fully playable but as you stray from the content required for the 3 endings there may be bugs, please report them.

## Installation
grab prepare-vita-assets.exe from releases, it will ask you to provide the path of the www folder in your installation of fear and hunger 2. It will then ask you to input a destination folder, where it will create a "termina" folder. that folder can then be placed into ux0:/data on your ps vita. The vpk can be downloaded from releases or built from source. 

## Building from source

Requires Linux or WSL with Git, CMake 3.20+, and [VitaSDK](https://vitasdk.org).
The `VITASDK` environment variable must point to your VitaSDK installation, as
set up by the VitaSDK installer.

1. Install the VitaSDK packages the build uses:

   ```sh
   export PATH="$VITASDK/bin:$PATH"
   vdpm install sdl2 sdl2_image sdl2_mixer libvorbis freetype
   ```

2. Clone the repository:

   ```sh
   git clone https://github.com/Jasmine-1276/funger2vita.git
   cd funger2vita
   ```

3. Configure (the first run downloads the JSON library, so it needs internet
   access):

   ```sh
   cmake --preset vita-release
   ```

4. Build:

   ```sh
   cmake --build --preset vita-release
   ```

The package is written to `build-vita-funger2vita/funger2vita.vpk`.

## License

GPL-3.0-or-later. See [LICENSE](LICENSE) and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). The license does not cover the
original game or its assets.
