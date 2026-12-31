# Valkyria Chronicles Fix
![GitHub Downloads (all assets, all releases)](https://img.shields.io/github/downloads/PolarWizard/ValkyriaChroniclesFix/total)

Adds support for ultrawide resolutions and additional features.

***This project is designed exclusively for Windows due to its reliance on Windows-specific APIs. The build process requires the use of PowerShell.***

## Fixes
- Support for ultrawide resolutions
- Centered 16:9 HUD
- Borderless fullscreen
  - In the size of the monitor you chose in the launcher
- Runs at its original speed at every frame rate
  - No FPS cap: the game draws as many frames as your PC can. `cap` in the yml sets a limit
  - Movement and the camera are as smooth as your display allows
  - The letters of "Now Loading" are written once a second, however fast your PC loads
  - Water, the dashes on the path of a throw and those from enemies who fire at you move as fast as at 60 FPS
  - Gusts of wind in the trees do not come more often at high frame rates
  - Without the mod, many timers run faster above 30 FPS, and below 30 FPS the whole game slows down
  - Buttons react a little later than at 60 FPS without the mod. Turning and aiming do not
- Sharper picture: removes a slight blur the game puts over everything, text included
- Textures are as sharp on Intel Arc and newer Intel graphics, and with DXVK, as on NVIDIA cards
  - Without the mod they are softer there, and the striped curtain at the edge of the battlefield is missing
- Ink outlines are thicker at high resolutions, and their pencil grain is as large as at 1280x720
- The grain of the watercolor paper is as large at every resolution as at 1280x720
- Pencil strokes in shadows are no longer stretched sideways on ultrawide screens
- Clearer ground at a flat angle, most of all on paved streets
- No bright line at the bottom edge of the Objectives screen
- The "CLICK" of a mine, the emblem of a fallen soldier and similar effects have the right size and place above 1280x720
- Text on the save and load screen fits its boxes whatever the display scaling of Windows is
- Units evade shots at every resolution, not only at 1280x720
- Units that evade have as much time to get out of the way at every frame rate as at 30 FPS
  - Without the mod, the first bullet often still hits them above 30 FPS
- Shots spread as widely at every resolution as at 1280x720
  - Weapons are therefore less accurate at high resolutions than without the mod
- Very small aim movements no longer go right or up whatever the direction
- The mouse and a held direction key or the left stick aim together. Without the mod they can cancel each other out
- The mouse turns the view from cover (F1 or F2 held, L2 or R2 on a controller)
- Soldiers no longer fall through the ground at the end of some ladders
- Soldiers get up the fallen plate on Marmota's End at every frame rate
  - Without the mod they stop halfway, as if at an invisible wall. The higher the frame rate, the harder it is to get past
- Moving the mouse no longer steers or drives your tank
  - Without the mod it pulls a driving tank to one side, and moves a standing one, which uses up action points
- The command map cursor selects units as easily at high resolutions as at 1280x720
- The command map no longer scrolls past the edge of the drawn map on ultrawide screens
  - At 32:9, small maps have a lighter strip on both sides
- No long freeze when the book opens, or when a dialogue or a potential's cut-in starts
  - Only in a window or borderless
- Shorter waits on black screens: loading a save, opening the book and starting a movie or a battle take up to a second less
  - Music that still plays when the screen turns black fades out faster
  - What a battle loads while it runs is there sooner, so a turn starts earlier and you control the soldier you picked sooner
  - The book takes input half a second sooner when you come back to it
- Alt+Tab no longer crashes the game in exclusive full screen
- Play time in the save list is right at every frame rate
  - Without the mod it stands still above 63 FPS
- Plugging in or removing a USB stick no longer freezes the game
  - A controller still causes a very short pause
- Buttons you hold are no longer let go and pressed again when a controller or another device comes or goes
  - It can still happen with a few generic controllers
- Music and voices come back when you leave the game's window for only a moment
  - Without the mod they can stay silent, and the next unit may never start its turn
- Enemy turns run three times as fast while you hold RB, E or the right mouse button
  - Voices and talks keep their speed. `enemyTurnSpeed` in the yml changes it
- An enemy tank that gets stuck no longer holds up the enemy turn forever
- The mouse wheel moves through menus and lists
- Pushing the stick slightly at an angle no longer moves to another row in menus
- Holding the confirm button in the save list no longer overwrites or loads a save without a second press
- Controller buttons show when you use a controller with Steam Input on
  - Without the mod the keys can stay on screen
- Xbox controllers over Bluetooth without Steam Input no longer press two buttons at once
- Moving or clicking the mouse shows the keys again after you used a controller
- The pictures for left and right on the left stick of an Xbox controller are no longer swapped
- Texts show the buttons of the controller you use, also with two controllers
  - A controller that is not set up in the launcher gets Xbox prompts. Without the mod texts have a gap instead
- The view no longer turns further when you leave the game's window while you move the mouse
- Pedals, throttles and similar devices you do not touch no longer act as a stick that is held
- Diagonals on the d-pad work on controllers that are not Xbox ones
- F10 and Alt+Space no longer stop the game until you press another key
- Alt+Tab no longer changes the weapon, Alt+Enter no longer opens a menu, and Alt+Space no longer shoots
- The click that brings you back to the game's window no longer counts in the game
- Movies follow the volume settings: the higher one of music and effects counts
- The sound moves along when you switch the output device in Windows or plug in headphones
  - Needs Windows 10 or later, stereo output, and the default output device in the game's launcher
  - Needs an output device when the game starts
- PlayStation button prompts for DualShock 4 and DualSense
  - Turn Steam Input off and set up the controller in the game's launcher
  - Without that setup the buttons do the right things too, but most prompts are those of an Xbox controller
  - Share, Options, L3 and R3 still show as numbers
- The screen no longer turns off while you play with a controller
- Backs up your saves at start and after every save
  - Without the mod, a crash while the game saves can cost you that save
- Large Address Aware (4 GB patch, applied automatically)
- Optional: runs on Vulkan with DXVK, off by default
- Optional: goes straight to the title when the game starts, without the SEGA logo, the "Now Loading" screen and the opening movie (`skipLogo`)
  - The opening movie still plays when you wait on the title for a minute
- Optional: quieter voices in talks and battles (`voiceVolume`)
- Optional: a key that hides the HUD in battles while you hold it, for clean pictures (`hideHudKey`)
- Optional changes to battles, all off by default
  - Enemies with higher levels (`enemyLevelBonus`)
  - More turns to earn each rank (`rankExtraTurns`)
  - Areas on the command map where the enemies you can see fire at soldiers who move (`showEnemyRanges`)

## Build and Install
### Using CMake
1. Build and install:
```ps1
git clone https://github.com/PolarWizard/ValkyriaChroniclesFix.git
cd ValkyriaChroniclesFix; mkdir build; cd build
# If install is not needed you may omit -DCMAKE_INSTALL_PREFIX and cmake install step.
cmake -A Win32 -DCMAKE_INSTALL_PREFIX=<FULL-PATH-TO-GAME-FOLDER> ..
cmake --build . --config Release
cmake --install .
```
2. Download [dinput8.dll](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases) Win32 version
3. Extract to game folder: `Valkyria Chronicles`

### Using Release
Download and follow instructions in [latest release](https://github.com/PolarWizard/ValkyriaChroniclesFix/releases)

### Linux and Steam Deck
Others report that this works. The author has not tested it.
- Set the launch options of the game in Steam to `WINEDLLOVERRIDES="dinput8=n,b" %command%`

### DXVK (optional)
DXVK runs the game on Vulkan instead of on Direct3D 9. It comes with the mod and is off by default.
- To turn it on, set `dxvk: true` in `scripts/ValkyriaChroniclesFix.yml`
- It needs a graphics card and driver with Vulkan 1.4. Some older cards with Vulkan 1.3 work too
- If it cannot run, the game starts without it, and `scripts/ValkyriaChroniclesFix.log` says why
- With `dxvk: true` and `borderless: false`, Alt+Enter does nothing. Alt+Tab works
- If the game crashes or hangs with DXVK, set `dxvk: false`
- A damaged `scripts/dxvk/d3d9.dll` can also cause that. Installing the mod again replaces it
- The file `scripts/dxvk/d3d9.dll` is the unchanged 32-bit one of [DXVK 3.2.1](https://github.com/doitsujin/dxvk/releases/tag/v3.2.1)
- Do not replace it with an older version, some of them freeze RTX 50 cards
- Antivirus programs sometimes report this file by mistake. Without it the game runs on Direct3D 9
- If you already have DXVK's `d3d9.dll` next to `Valkyria.exe`, it keeps working. Leave `dxvk: false` then
- With `dxvk: true`, another `d3d9.dll` next to `Valkyria.exe`, for example ReShade, is not used

## Configuration
- Adjust settings in `Valkyria Chronicles/scripts/ValkyriaChroniclesFix.yml`

### More about some settings
- `cap`: the refresh rate and the frame limiter in the launcher no longer limit the frame rate
- `cap`: with V-Sync on in the launcher and `borderless: false`, the refresh rate of the display is still the limit
- `cap`: with less than 30, enemy turns can speed up less while you hold the button
- `hideHudKey`: menus, subtitles and black fades disappear too while you hold the key
- `hideHudKey`: in the book, in story scenes and while characters talk, the key does nothing
- `enemyLevelBonus`: counts from the start of a battle. A save made during a battle keeps the levels it was started with
- `rankExtraTurns`: achievements for A ranks become easier
- `showEnemyRanges`: an area ends at the first obstacle. For tanks it is that of the machine gun
- `showEnemyRanges`: two guns of the big tank in chapter 16 have no area

### Save backups
The copies are in `Valkyria Chronicles/savedata_backup`. Each name has the number of the save and the time it was made, in UTC.
- To get a save back, close the game and copy the file into the folder with the same number in `Valkyria Chronicles/savedata`
- Move the save it replaces somewhere else first, then shorten the name of the copy to `playdata001.dat`, with the number of the save
- The 60 newest copies are kept. The newest copy of each save is never deleted
- With less than 100 MB free on the disk no copies are made
- To turn this off, set `saveBackups: false`

## Screenshots
| ![Demo1](images/ValkyriaChroniclesFix_1.gif) |
| --- |
| <p align='center'> Fix disabled → Fix enabled with centered HUD → Fix enabled with spanned HUD </p> |

## License
Distributed under the MIT License. See [LICENSES](LICENSES) for more information.

## External Tools
- [DXVK](https://github.com/doitsujin/dxvk)
- [safetyhook](https://github.com/cursey/safetyhook)
- [spdlog](https://github.com/gabime/spdlog)
- [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader)
- [yaml-cpp](https://github.com/jbeder/yaml-cpp)
- [zydis](https://github.com/zyantific/zydis)

## Special Thanks
- Thank you czarman from wsgf for the [original fix](https://ko-fi.com/album/Valkyria-Chronicles-X8X15XA7F)!
