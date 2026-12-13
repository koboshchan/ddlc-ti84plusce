![DDLC calculator icon](icon.png)

# ddlc-ti84plusce

An unofficial **Doki Doki Literature Club** fan port for the **TI-84 Plus CE**.

The engine runs dialogue, choices, poems and visual effects in C and eZ80 assembly. A Python pipeline converts the scripts and artwork from your own copy of the game into calculator AppVars.

> [!IMPORTANT]
> You need a legally obtained copy of the original DDLC. Game assets and calculator ROMs are not included. Emulation requires your own ROM.

## What's implemented

- Typewriter dialogue, player-name substitution and branching choices.
- Six save slots, plus persistent story progress across New Game.
- The poem minigame and scrollable poem viewer.
- Character animation, layered CGs, transitions and procedural glitch effects.
- Chunked scripts and compressed graphics to fit calculator memory.
- Optional full-resolution CG streaming from a FAT32 USB drive.
- Developer diagnostics, chapter jumps and a performance overlay.

This is a custom engine, not a Ren'Py runtime. Importing every script does not establish complete gameplay compatibility. Host tests, emulator checks and physical-calculator testing cover different things; see [verification notes](docs/OPTIMIZATION-VERIFICATION.md) for documented checks and limits.

## Build a playable bundle

Install the [CE C/C++ toolchain](https://github.com/CE-Programming/toolchain), Python 3 with venv support, and Make. The build uses `cedev-config`, `convbin`, `convimg` and `convfont` from CEdev.

The following commands use a POSIX shell. Adjust the CEdev location if you installed it elsewhere.

```sh
git clone https://github.com/koboshchan/ddlc-ti84plusce.git
cd ddlc-ti84plusce

python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r tools/requirements.txt
export PATH="$HOME/CEdev/bin:$PATH"

make bundle GAME_DIR="/path/to/DDLC-1.1.1-pc/game" IMPORT_FLAGS="--files=all"
```

Point `GAME_DIR` at the original game's `game` directory. The importer extracts its archives, compiles scripts and converts images and fonts before packaging the engine with the assets.

Choose the script selection through `IMPORT_FLAGS`.

| Selection | Imported scripts |
| --- | --- |
| No `--files` flag | `script` and `script-ch0` |
| `--files=act1` | Chapters 0 through 4 and supporting scripts |
| `--files=all` | All script files found by the importer |

The build produces these outputs.

| Path | Contents |
| --- | --- |
| `build/DDLC.b84` | Transfer bundle containing the program and converted AppVars |
| `build/transfer_files/` | Individual files from the bundle |
| `build/cgpack/` | Optional external full-resolution CG pack |
| `bin/DDLC.8xp` | Engine program |

`make` alone builds the engine and any required split code AppVars. It does not import the game assets, so the program alone is not a playable installation.

> [!NOTE]
> The bundler checks variable sizes and uncompressed on-calculator archive usage. The compressed `.b84` size is not the storage required on the calculator. Leave room for libraries, saves and other programs.

## Install and launch

Transfer `build/DDLC.b84`, the CE C libraries (`clibs.8xg`) and the arTIfiCE launcher to the calculator or CEmu. Run program `A`, then select `DDLC`.

If your transfer tool cannot open the bundle, send every file in `build/transfer_files/` instead. Keep files from the same build together. When present, `DDLC0` and `DDLC1` are executable code AppVars required by the split loader.

For a clean emulator test, reset RAM and reload your own ROM before transferring the bundle, libraries and launcher. If assets are missing or the loader reports mismatched code parts, resend the complete matching build.

Saves refer to positions in the compiled scripts. Reimporting with a different script selection changes that layout and invalidates old saves. Back up saves before replacing a build.

### Controls

| Key | Action |
| --- | --- |
| `2nd` or `enter` | Advance dialogue or confirm |
| `up` / `down` | Select menu items |
| `mode` | Open the pause menu or cancel a submenu |
| `clear` | Quit |

On first launch, enter a name using the keypad's printed ALPHA letter labels. `del` erases and `enter` confirms.

## Optional USB CG pack

Copy the contents of `build/cgpack/` into `/DDLC/` on a FAT32 USB drive and connect it through a compatible USB-OTG adapter. Use the pack from the same bundle build. Without a matching pack, the engine falls back to built-in half-resolution CGs.

Physical USB attachment, mounting and hotplug remain unverified in the documented emulator checks. See the [external CG pack format](docs/FORMAT.md#external-full-res-cg-pack) for file layout and build matching.

## Development

`src/` contains the VM, rendering, input, saves and USB reader. `tools/` contains the asset importer, script compiler, converters and packaging tools. Imported assets and build outputs stay in gitignored directories.

With the Python environment active and a host C compiler installed, run the regression suite with

```sh
python -m unittest discover -s tests -v
```

Some tests require extracted game scripts or local tools in addition to the Python dependencies. A fresh clone without those inputs cannot run every check.

The VM and text layer can also be compiled for the host without a calculator.

```sh
make -C tools/host_sim
./tools/host_sim/build/vnsim --trace
```

### Debug and performance builds

Build with `DEBUG_MENU=1` for diagnostics, or `PERF_OVERLAY=1` for diagnostics plus the performance overlay. Clean before changing build flags.

```sh
make clean
make bundle GAME_DIR="/path/to/DDLC-1.1.1-pc/game" IMPORT_FLAGS="--files=all" PERF_OVERLAY=1
```

At the title screen or during play, press `up up down down left left right right` to open the debug menu. The performance overlay starts off and can be enabled there. With the overlay enabled, `graph` switches its page.

`make ddebug` builds a separate `build/DDEBUG.8xv` diagnostic engine, with performance support by default. The split loader automatically loads it when present. Remove that AppVar to return to the normal bundled engine.

Debug actions can erase saves or change character state. Use a separate test save.

Further documentation is in [developer tools](tools/README.md), [asset and bytecode formats](docs/FORMAT.md), [performance measurements](docs/PERF-OVERLAY.md) and [on-target assembly tests](tools/asm_tests/README.md).

## License and credits

Original engine code, tools and build files are licensed under [MIT](LICENSE). The [IP notice](NOTICE) covers the separate status of DDLC assets.

Doki Doki Literature Club and its assets belong to Team Salvato. Obtain the game separately and follow [Team Salvato's IP Guidelines](https://teamsalvato.com). This is a non-commercial fan work, not affiliated with or endorsed by Team Salvato.
