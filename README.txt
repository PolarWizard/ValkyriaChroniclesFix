## Install
- Extract contents of the zip into game folder: `Valkyria Chronicles`
- Updating from 2.0.0 or older: delete the old `d3d9.dll` from the game folder, unless it is the one from DXVK
- The zip replaces your settings in `scripts/ValkyriaChroniclesFix.yml`. To keep them, copy that file first. Then enter your values in the new file, because it has new settings

## Configuration
- Adjust settings in `scripts/ValkyriaChroniclesFix.yml`
- Copies of your saves are in `savedata_backup`. To turn them off, set `saveBackups: false`

## Linux and Steam Deck
- Others report that it works with these launch options in Steam: `WINEDLLOVERRIDES="dinput8=n,b" %command%`
