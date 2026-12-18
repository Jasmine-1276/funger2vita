# Prepare a Vita asset folder

On Windows, run `prepare-vita-assets.exe` (double-click it, or from a command
prompt):

```bat
prepare-vita-assets.exe "D:\My Game\www" "D:\My Game\vita-www"
```

Run without arguments, it prompts for the source `www` folder first, then the
output location. It needs only the .NET Framework 4 included with Windows;
build it from source with `tools\build-prepare-vita-assets.cmd`.

The converter creates a new `termina` folder inside the selected output
location (for example, `D:\My Game\vita-www\termina`). The output location may
already exist, but an existing `termina` folder is never overwritten.
Copy that complete `termina` folder into `ux0:/data/` on the Vita, giving
`ux0:/data/termina/data/System.json`, `ux0:/data/termina/img/`, and
`ux0:/data/termina/dxt5.tsv`. Both Vita apps discover this layout automatically.
The older `ux0:/data/termina/www/` layout remains supported when no direct
`data/System.json` exists; an explicit `--root` overrides discovery.

Choose a location separate from the source; the source is never edited. The tool reads
the MV key from the supplied project's `data/System.json`, unwraps `.rpgmvp`,
`.rpgmvo`, and `.rpgmvm`, and prefers existing plaintext copies. It does not
copy the source save directory.

After decryption the Windows converter encodes eligible PNGs under `img` as
single-level DXT5 (BC3) DDS files and removes their PNG originals after the
conversion index is written. Excluded and unconverted PNGs remain for runtime
paths that still use them. Pass `--skip-dxt5` for the original PNG-only workflow.
Audio is unchanged and the output System.json has its encryption flags disabled.

[Texture selection](PrepareVitaAssets.cs) excludes system, faces, sv_actors,
SumRndmDde, HUD and UI folders, enemy battle sprites (`enemies`, `sv_enemies`),
both battle background folders (`battlebacks1`, `battlebacks2`), including archived
copies, recognized HUD picture names (including meters,
ammo and icons), and actor names and sheet variants derived from Actors.json
and Termina's playable classes. Unrelated NPC sheets remain eligible. These
are naming rules, not runtime usage tracking; custom aliases may need adding.

The [encoder](PrepareVitaAssets.cs) splits images larger than 2048 pixels per axis and
edge-pads each piece to powers of two (minimum 8) without scaling. Output
`dxt5.tsv` maps each source to its DDS pieces, source offsets, visible sizes
and padded sizes. Keep the index at the root beside `img`. The Vita renderer
automatically loads indexed DDS pieces into GPU-mapped memory instead of
decoding and uploading a PNG. Windows continues to use PNGs. In both normal
and test Vita builds, indexed textures never fall back to PNG, including for CPU-generated
effects, split tilesets and failed native uploads. Those paths decode BC3 into
RGBA. Missing or damaged indexed data is reported as an asset failure. Without
an index, adjacent standalone DDS files use their stored dimensions. Keep
all excluded and unconverted PNGs. Regenerate the directory when assets change.

Debug Vita builds accept `--dxt5-root host0:` to read just the manifest and
DDS files from a separate test directory. The normal game root still supplies
PNGs and data. `--dxt5-probe PATH` also tests repeated bind/destroy cycles.

Optionally, `prepare-vita-assets.exe --pack <termina-folder> <output-file>`
packs a converted folder into one file. Name the result `textures.bc3` and put it at
the external game root beside `data` and `img`. Both normal and test builds
prefer a valid pack over the loose manifest/DDS files. Keep the original
unconverted/excluded PNGs, JSON and audio; the pack contains only converted
textures. Do not bundle game assets with the application.

For compatibility, TRMNTEST1 additionally discovers the older test-only file at
`ux0:/data/termina/TRMNTEST1-<byte-count>.bc3` (decimal length). Keep one
legacy bundle there. It is used for the default game root when no production pack or converter index
or debug override is active. The bundle contains the original manifest and
DDS files, not PNGs or saves. The regular title ignores it.

Point the Vita runtime at the prepared folder with `--root` or use it as
your normal external game-data folder. Nothing from the game goes in the VPK.

Other local decryption implementations: [Petschko's Java converter](https://github.com/Petschko/Java-RPG-Maker-MV-Decrypter)
and [softashell's Go CLI](https://github.com/softashell/rpgmv-decrypter).
The bundled launcher is independent of both and leaves the input intact.
