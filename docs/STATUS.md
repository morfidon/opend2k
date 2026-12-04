# d2k-mac — status

Native macOS (Apple Silicon) rebuild of Dune 2000, reimplemented from the original
DUNE2000.DAT (decompiled with Ghidra via REA) and run on SDL3/Metal. The game logic follows the
original code closely, down to RNG call order and known vanilla quirks. See `re/notes/*.md` for
each subsystem.

## Run
```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
open "build/Dune 2000.app"          # the macOS app (double-click works too)
./build/d2k                         # same, from the terminal: opens the main menu
./build/d2k --map A1V1.MAP          # straight into Atreides mission 1 (any map in data/maps or data/Missions)
./build/d2k --map 4PLAY1.MAP --skirmish   # straight into a skirmish (lobby values from the settings)
./build/d2k --map H5V1.MAP --graphics enhanced   # Enhanced graphics (default: Original)
```
Options: `--data DIR`, `--mute`, `--no-music`, `--graphics original|enhanced|3d` (`--hq` = enhanced,
`--camera-tilt DEG` / `--camera-yaw DEG` set the 3D camera,
`--classic-ui` = original), `--art-pack original|upscaled|NAME` and `--effects classic|modern` (Enhanced only,
see `docs/enhanced-graphics.md`), `--effects-intensity clean|balanced|cinematic` (Modern effects: how much a busy
screen gets; docs/enhanced-graphics.md "Effects intensity"), `--time-of-day day|dawn|dusk|night|cycle` and `--lighting classic|modern` (Enhanced / 3D;
docs/enhanced-graphics.md "Lighting"; one-frame runs default to Day + Classic = the old look), `--skirmish-ai N` (with `--skirmish`:
N computer players, this run), `--frames N` (one-frame modes run N real-time frames, screenshot the last,
log frame times; one-frame, recording and `--simtest` runs use a hidden window and take no input), `--at X Y` (centre on a tile), `--zoom Z`,
`--ticks N` (pre-simulate), `--battle` (demo: all armed units attack), `--select` (select all own units and buildings),
`--screenshot out.bmp` / `--smoke` (render one frame and exit), `--simtest` (headless self-test),
`--balance-probe` (headless: runs the `--map` mission for `--ticks N` and prints a balance report - per 1000 ticks the
player's seat, its enemies and allies with buildings, armed units and their cost, credits and losses, then every scripted
delivery, the first attack on the player, the first losses and the result; `--pilot idle|ai|rush|hold`, `--pilot-from T`,
`--assault-from T`, `--strike-side S --strike-from T`, `--difficulty easy|normal|hard`, `--seed N`; used to compare our own missions with the originals),
`--record DIR --frames N [--record-fps F]` (deterministic recording: every frame advances the game clock by exactly
1/F s, default 30, independent of the real frame time, and is saved as `DIR/frame_00000.bmp`...; same map / ticks /
camera / options give bit-identical frames, so a Classic and a Modern run of the same battle line up frame for frame;
`ffmpeg -framerate 30 -i DIR/frame_%05d.bmp -vf crop=1040:800:0:0 -c:v libx264 -pix_fmt yuv420p out.mp4`;
`--record-fps F` with `--screenshot` and `--frames N` instead: the same fixed steps, only the last frame saved -
e.g. a `--vfx-demo` scene N/F game seconds in; for trailers: `D2K_CAMERA_MOVE="secs=12,yaw=-30:30,tilt=48:40,zoom=3:3.3,at=11:10:12:11"` eases
the camera (each key optional; `at` = view centre in cells, zoom ignored by Graphics: Original) and `D2K_CYCLE_START=S`
starts the day / night cycle S game seconds in (with `--time-of-day cycle`, `D2K_CYCLE_SECONDS`)),
`--vfx-demo` (with `--at X Y`: a weapon effects gallery - rows of shots of every weapon kind and repeating
vehicle-death / Death Hand / devastator explosions around the tile; changes the world, render checks only),
`--menu-screenshot out.bmp --menu-page NAME` (render one menu page and exit; pages: main, campaign, house-confirm,
campaign-map[-a|-h|-o], campaign-map-save, campaign-map-load (Save.uil / Load.uil over the map), briefing-original, quit-campaign, score, score-lost, score-counting,
missions[-a|-h|-o], briefing, custom, emperor, emperor-briefing-N, skirmish, options, graphics[-original|-enhanced|-3d|-custom|-custom-end], datadir, load, and the original pages credits,
skirmish-score, difficulty, select-mission, custom-missions, mptype, settings, game-options, sound, no-saves; pause, pause-options,
pause-save, pause-load, pause-delete, pause-abort, pause-restart, pause-briefing, pause-replay — the pause pages
need `--map` or `--load`; with `--graphics original` main/skirmish/options/load and the pause pages are the
original ones), `--load N` (start straight into save slot N; with
`--ticks M` M more ticks; a campaign-map save opens its territory map), `--save N` (write the `--map` game,
after `--ticks`, to slot N; with `--menu-page campaign-map[-a|-h|-o]` a campaign-map save of that map),
`--saves-dir DIR` (use DIR for the save slots instead of the settings folder), `--user-dir DIR` (ALL user data in DIR; or a `portable.txt` file / empty `portable` folder next to the exe = `UserData\` beside it; README "Troubleshooting: saves, art packs, data folder"), `--window WxH` (initial window
size in points), `--resolution auto|native|WxH` (Original game resolution for this run),
`--cursor-at X Y` (with `--screenshot`: the mouse rests there, so hover tooltips show),
`--sidebar-page starport|upgrade|select-upgradable` (open that sidebar page / select an upgradable
building, for screenshots), `--classic-peek` (Enhanced / 3D: the classic view key held, for before/after shots),
`--tactical-pause` (turns the Tactical pause setting on and starts the game tactically paused, for screenshots).

### Game data
The app never ships game files; it uses your own copy. The `Dune 2000/data` folder is looked up in
this order: `--data DIR`, the folder saved in the settings, next to the executable / the folder that
contains `Dune 2000.app` (and up to a few parent folders; `Dune 2000/data`, `data` or
`game/Dune 2000/data` inside them), then `game/Dune 2000/data` under the current directory. If
nothing is found, a screen asks for the folder (macOS folder picker) and remembers it.
Every data subfolder is matched ignoring case (`formats::dataSubdir`, `formats::missionsDir`: `Missions` / `MISSIONS`,
`maps` / `MAPS`, `UI_DATA`, `bin`, `Music`, `GAMESFX`, a `Missions` folder next to `data/`), so the original CD /
Westwood installer layout (`Westwood/Dune2000/Data`, also looked for under Wine) works on case-sensitive file systems
(Linux). Without the Gruntmods `Missions/<stem>.ini` files the campaign is built from the `[AHO]nVm.MAP` + `.MIS`
files (house by the letter, `<H>M<n>Text2` briefing, the house's side). A campaign mission that cannot start shows a
message box over the page (`Menu::showNotice`), as does any failed game start. Test hook: `D2K_TEST_CLICK=X,Y,F[;...]`
clicks the menu of a one-frame run at output pixel X,Y in frame F (e.g. Start on `--menu-page briefing-original`:
`1045,717,2` at 1280x800).

**From the Gruntmods installer.** Gruntmods ships the game only as an installer
(`Dune 2000 Gruntmods Edition 1.6.7.exe`, NSIS). The data-folder screen (shown when nothing is
found; reachable from Options → *Change…* in Enhanced and Settings → *Data Folder* in Original) also
offers **Choose installer (.exe)…**: the app unpacks the installer itself (no Windows, no Wine;
`src/formats/nsis.*`; LZMA decoding by Igor Pavlov's public-domain LZMA SDK in `third_party/lzma`) with a progress bar and Cancel into
`~/Library/Application Support/OpenD2K/Dune 2000/GameData/<installer name>/Dune 2000/` (the D2K+
Windows editors are skipped) and uses its `data` folder. A finished copy has a `.d2k-extracted`
marker and is reused when the same installer is chosen again; an interrupted one (`*.partial`) is
redone. Data discovery also falls back to the newest finished copy there. The Gruntmods **cutscene
installers** (`Dune_2000_<Language>_Cutscene_Installer_1.1_Silent.exe` from files.gruntmods.com,
433–557 MB, 43 VQA movies) can be chosen the same way, whatever the data source: their movies go
into `~/Library/Application Support/OpenD2K/Dune 2000/Movies/`.
**Get the free Gruntmods Edition** (desktop data-folder page, 0.0.4; `platform/downloads_watch.*`): opens
gruntmods.com/dune_2000_gruntmods_edition/ in the browser (Gruntmods' rule: link to their page, no in-app download,
no mirrors - OpenD2K has no HTTP code for game files). Without game data, or after that button was pressed, the page
lists the Downloads folder every 2 s (macOS ~/Downloads; Windows the Downloads known folder; Linux XDG_DOWNLOAD_DIR /
user-dirs.dirs, else ~/Downloads; none on iOS / Android) for `Dune 2000 Gruntmods Edition*.exe` (also with `_`)
and shows **Found: <name> - Unpack** for the newest finished one (no `.crdownload` / `.part` / `.download` sibling,
untouched for 2 s, size unchanged since the last check). `D2K_DOWNLOADS_DIR=<folder>` overrides the folder and
always enables the check (tests; `-` = none). macOS may ask once for access to the Downloads folder.
**Original CD / ISO…** (data-folder page, 0.0.4; `platform/cd_import.*`, `formats/iso9660.*`, `formats/is3.*`):
"if you own the original CD" - the 1998 PC CD as an image (`.iso`, or a raw `.bin` / its `.cue`), or on desktop the
mounted CD or a copy of its files (pick its `SETUP.EXE`; **Choose folder…** on a CD folder does the same). Its
`SETUP/SETUP.Z` (InstallShield 3, DCL-compressed) is unpacked as a full install - `DUNE` → `Dune 2000/`,
`DUNE\Data` → `Dune 2000/data` (the `API` online files are left out) - and the disc's `MISSIONS` → `data/Missions`,
`MUSIC` → `data/Music`, `MOVIES` → `Dune 2000/movies` (the cutscenes) are copied, into
`<pref>/GameData/Dune 2000 CD (<volume>)/` with the same `.d2k-extracted` marker and reuse as the installer import
(free space checked first; ~740 MB). No Windows / InstallShield needed, on every platform: iOS lists `.iso` files
(and CD folders) put into the app's Documents, Android picks the `.iso` with the system picker (copied first, like
the installer). The 1.0 data runs: campaign (catalog from the `.MAP`/`.MIS`, no `Missions/*.ini`), skirmish
(`_PRAC.MIS`, the map list from the file names) and cutscenes. Command line: `--install-from-cd PATH` (a CD image or
CD folder given to `--install-from` is recognised too). Only the US English CD was tested; see docs/formats.md.
Command line: `--install-from INSTALLER.exe` (then continues with that data; `--install-only` exits
after unpacking; `--game-data-root DIR` unpacks under DIR instead, and then the settings are not
changed). Timing (M-series Mac, chunks decoded on all cores): 1.6.7 installer → 14003 files /
662 MB in ~6 s; English cutscenes → 518 MB in ~2 s.

Gruntmods 1.6.7 installer vs. the installed `game/Dune 2000` (checked byte for byte): identical
game content — no campaign/mission/map/UI/bin differences. Only in the installed copy: files the
launcher/MissionLauncher generate (`data/UIBB_<res>.R16/R8`, `*.bak`, `MissionLauncherBackups/`,
`spawn.ini`, logs); changed: `ddraw.dll`, `ddraw.ini`, `dune2000.ini` (cnc-ddraw/user settings);
only in the installer: `dotnetfx35setup.exe`. The installer's `movies/*.VQA` are 0-byte placeholders
like the installed ones; the real cutscenes come only from the separate cutscene installers
(`Dune2000Cutscenes.exe` is an NSIS downloader for them).
Settings (data folder, graphics mode, fullscreen, volumes, scroll speed, last skirmish lobby) live in
`~/Library/Application Support/OpenD2K/Dune 2000/settings.ini`; save games next to it in
`saves/SAVE0.SAV` … `SAVE9.SAV`. Windows: `%APPDATA%\OpenD2K\Dune 2000\settings.ini`; Linux:
`~/.local/share/OpenD2K/Dune 2000/settings.ini`; portable builds: `OpenD2K Data/settings.ini` next to the exe.

**Safe start mode** (GitHub issue #7; `App::decideSafeMode`): `starting.marker` is written in the pref folder before the
window / GPU device is created and removed after ~5 s of drawn frames or a clean exit. Found at the next start (crash /
kill during start), or Shift held at start, or `--safe-mode`: that run starts windowed, Graphics API auto, 3D -> Enhanced,
HDR output off, fullscreen render scale 100 %; a notice names it after a failed start (en/fr/de/es/ru). The overrides are
in memory only: settings.ini is not rewritten until the player changes a setting. **Fullscreen** also has
Options → Graphics → Display "Resolution (fullscreen)" (Desktop / 75 / 67 / 50 %, settings.ini `fullscreenScale`): the
whole drawing is made at that share of the desktop pixels (SDL logical presentation, `App::applyRenderScale`) and scaled
up linearly; the UI is laid out for the smaller size and every internal target (3D scene, haze, bloom, HDR canvas)
follows it. `D2K_FORCE_RENDER_SCALE=NN` applies a scale in a window (tests). Windowed edge scrolling: the pointer in the
3 px inner band of the focused window scrolls (not outside it); with Original controls a right click deselects on
button RELEASE only when it was not a drag (a right-drag pan keeps the selection). The "Drag keeps selection" option (Options and the in-game options, shown with Original controls only; settings.ini `rightDragKeepsSelection`, default On, On in every preset) turns that off: Off deselects on the PRESS as in the 1998 game. Large render targets are logged
(`Target <what> WxH (MB)`, failures once) next to `Window: ... drawable WxH` lines in opend2k.log.

**Updating (the user data folder).** Everything the app writes lives in the per-user folder
`SDL_GetPrefPath("OpenD2K", "Dune 2000")` (`platform/user_data.hpp`: `prefPath()`, fixed strings — not the app name,
so development builds ("Dune 2000") and release builds ("OpenD2K", `-DD2K_APP_NAME`) share it): `settings.ini`,
`saves/`, `highscores.txt`, `community_progress.ini`, `GameData/` (installer copies), `Movies/` (imported cutscenes),
`Voices/`, `previews/`, `artpacks/` (downloaded art pack). Nothing is written into the .app or next to the
executable, so replacing the app keeps all of it. The data-folder page (and the Enhanced Options page) shows the
folder and an **Open data folder** button (`openUserDataFolder`: `SDL_OpenURL` on a percent-encoded `file://` URL;
desktop only). **Log file** (0.0.4, `platform/log_file.*`): every normal run writes its log lines to `opend2k.log` in this folder (the previous run's as `opend2k.prev.log`): a header with version / platform / SDL / command line, timestamped lines flushed one by one, and a last `CRASH:` line on a fatal signal or an unhandled Windows exception. One-frame, test and recording runs (and `D2K_NO_LOG_FILE=1`) never write it; the GitHub bug form asks for it. Paths: macOS `~/Library/Application Support/OpenD2K/Dune 2000/`,
Windows `%APPDATA%\OpenD2K\Dune 2000\`, Linux `$XDG_DATA_HOME/OpenD2K/Dune 2000/` (`~/.local/share/...`), iOS the
app sandbox's `Library/Application Support/OpenD2K/Dune 2000/`, Android the app's internal storage (both survive
app updates). A saved data folder that no longer exists (the game folder was next to an old app that was
deleted) is skipped and discovery continues (next to the app, the cwd, usual installs, Documents, the newest
`GameData/` copy); the folder found is saved again.

**Options → Updates** (Enhanced front end, `platform/app_update.*`, `menu_update.cpp`): when Options opens (once per
run; never at startup; the shared switch "Check for updates when Options opens") the game asks GitHub's API for the
latest release (`api.github.com/repos/OpenD2K/opend2k/releases/latest`, only the generic `User-Agent`), compares
its tag with the compiled version (semver) and, if newer, shows "OpenD2K vX.Y.Z is available" with **Download**
(opens this platform's release file in the browser: macOS zip, Windows zip, Linux tar.gz, Android apk; iOS → the
release page) and **Release notes**. The Options row reads "Updates: OpenD2K vX available / art pack update
available / up to date". The art pack's state sits on the same page (its own page downloads it; an update is
offered only for a newer pack version or the same version republished with a different SHA-256). No self-update.
Test: `--update-url URL` / `D2K_UPDATE_URL` / settings.ini `appUpdateUrl` (plain http only to localhost),
`--update-check` (headless), `--menu-page updates[-available|-uptodate|-checking|-failed|-disabled|-live]`.

### App bundle
`cmake --build build` also produces `build/Dune 2000.app` (target `d2k_app`, option `D2K_APP_BUNDLE`,
bundle id `com.d2kmac.dune2000`, high-DPI capable). libSDL3 is copied into `Contents/Frameworks` and
linked via `@rpath` (`@executable_path/../Frameworks`), then the bundle is ad-hoc signed, so the app
runs outside the build tree. `LSMinimumSystemVersion` is `CMAKE_OSX_DEPLOYMENT_TARGET` (default: the
SDK version, because Homebrew's SDL3 is built for the current macOS); for older macOS build SDL3
from source with a lower deployment target and pass `-DCMAKE_OSX_DEPLOYMENT_TARGET=…`.

## Menus
In **Graphics: Original** the whole front end and the in-game Esc menu are the game's own page
scripts (`UI_DATA/*.uil`, re/notes/campaign-flow.md §6): main menu (Start New Game → difficulty →
house selection, Load Mission, Select Mission = the original mission select page (54 campaign
mission buttons; its top-left button slot holds our **Community** page: tabs Campaigns / Maps &
Missions in original-style lists — a campaign opens its mission list with progress (won / locked /
choice / bonus) and the briefing, Start / Cancel; see docs/community-campaigns.md), Multiplayer Game →
game type → Practice = the original skirmish page with name, house, colour, map list, difficulty,
unit count, tech level, credits, AI players, crates and worms; Game Options = the settings box
(fullscreen, smooth motion, mouse controls, cutscenes, *Graphics:* preset button cycling Original → Enhanced → 3D → 3D Classic —
Enhanced / 3D / 3D Classic apply the preset and open the modern Graphics page; Custom is shown when the values are mixed —, resolution, Game Settings = game speed /
scroll rate / music / SFX volume + our Extended queue, Cheats, Modern effects, HD art, Rally points, Unlimited orders and
Unlimited units check boxes → music selection, data
folder — our rows are additions), Exit
Game, the Westwood logo → scrolling credits); after a skirmish the original result table (score.uil)
→ the lobby, a lost skirmish first asks "Replay mission?". In game, Esc opens the original Options
box: Load / Save (description + slot, overwrite question) / Delete Mission, Game Settings, Abort
Mission (Abort / Restart / Cancel), Briefing (campaign: the in-game briefing list), Resume, and our
Cheats button (when the Cheats option is on).
**Enhanced** keeps the modern menus below.
- **Main menu** (Enhanced; original title art): Campaign, Skirmish, Load game, Options, Quit. The version ("OpenD2K v0.0.x",
  the CMake project version) sits in the bottom-right corner of the main menu in both front ends (Original: above the
  page's "V 1.06"; phone layout: bottom-right of the safe area).
- **Load game**: the 10 save slots (name = mission title / description, "Campaign map" or "Battle", date/time
  of the save) with details (battle: campaign/skirmish, map, game time; campaign map: house, mission number,
  difficulty); Load restores the saved game or the territory map. In the original Load/Save lists battle saves
  are white, campaign-map saves in the list colour (as in the original).
- **Campaign** — the original flow, drawn from the game's own page scripts (`UI_DATA/*.uil`,
  re/notes/campaign-flow.md): house selection (HouseSel) → "Do you want to play House X?" →
  the **territory map** (DUNEMAP + the house-coloured territories of `campaign.uib`; the map and
  the newly won territories fade in one by one with their announcements, then the animated
  pointers on the two territories to attack; Prev/Next/Load/Save/Cancel as in the original — **Save**
  writes a *campaign-map save* (house, mission number, difficulty; Save.uil with description and slot,
  over the map), **Load** opens Load.uil over the map (Enhanced: the modern load page; Cancel/Back return
  to the map); loading a campaign-map save — from the menus or from a battle — returns to that territory
  map) → the
  **picture-book briefing** (`L<h><n>MIS`: Mission title + Text.UIB briefing, arrows to the unit
  pages, Start) → battle → **score page** (units / buildings destroyed and spice harvested as
  150/100/50-point shares times the mission's multiplier, counted up with S_SCORETICK, house bars,
  totals, rank and the high-score table with name entry; score.aud) → the territory map with the
  next mission (after a loss: the same mission again, numbers halved) … after mission 9 → main
  menu. The cutscenes play where the original plays them (see **Cutscenes**). Same pages in
  Enhanced mode (art smoothly upscaled).
- **Community campaigns & maps** (Enhanced main menu "Community"; Original: Select Mission → the
  top-left "Community" button; the house screen's "Mercenaries" button opens its Maps tab): the 24
  community campaigns of Gruntmods 1.6.7 (Summers' Solstice from its SplashArtData arcs; Coalition
  of Nobles + New Enemies, Butlerian Jihad trilogy, War of the Landsraad A/H/O/S, War of Assassins
  A/H/O, WoA Sandstorm A/H/O, AntiFremen, Fremen Warriors, Smugglers, Spacing Guild, New House,
  Ixian, Mercenary, Rise of the Mercenaries — grouped from the mission names) with progress saved
  in `community_progress.ini` next to settings.ini: a win opens the next step; "Option"/version
  steps offer a choice, bonus missions are optional. Maps & missions lists all 275 custom missions.
  Per-mission data swaps like the Gruntmods launcher: the mods folder's replacement files (DATA.R16,
  tilesets, Templates/TILEATR/ARMOUR/SPEED/BUILEXP.BIN, UI_ENG/UIBB, samples + GAMESFX sounds), the
  campaign's COLOURS.BIN, the mission's TextUib, `[Text]` message strings, `[Vars]` rules (VARS.BIN
  set + InfiniteSpice, cost/build-speed percentages, guardModeRadius,
  buildingsAlwaysNeedPrerequisites, returnCreditsToSpiceStorage, infantryReleaseLimit/Chance,
  uncloakRemainingStealthUnit), intel texts in the briefing. All 275 missions load. The 1.06p+
  **extended event system** runs extended .MIS files (Summers' Solstice, 11 New Enemies missions):
  up to 1024 events / 256 conditions, run-once / blocked / OR flags, object filters, the new
  event and condition types the shipped missions use, extended-map unit/building/crate specials,
  `Music=*` (docs/extended-events.md; a few unused types are not implemented).
- **Emperor campaign "The Hidden Hand"** (not original; OpenD2K's own, **work in progress: two prototype missions**):
  the house-selection page has an **Emperor** button (top left, the mirror of Gruntmods' Mercenaries button; both
  looks, always shown). It opens the campaign's page - the community campaign page of the current look - with
  *Mission 2a: No Witnesses* (no base: Sardaukar squads come down by carryall, eight minutes on the clock) and
  *Mission 5: Port of Call* (no yard and no refinery: Sardaukar, infantry and tanks are bought at a Guild starport
  with a stipend; hold the port for twenty minutes, then attack). Both missions are open while the campaign is
  being play-tested. They run on two original maps of your game data (A2V1 and H5V1), unmodified -
  OpenD2K ships only its own mission scripts and text (`campaigns/`, next to the program); stock rules, no changed
  units. Without those files, or without the maps, the button opens the community campaigns list. The Emperor has
  no advisor voice yet. `--map E2V1.MAP` / `--map E5V1.MAP` start them directly.
- **Play as any side** (not original; docs/play-as.md): the Enhanced briefing page (campaign mission list, custom
  and community missions) has a "Play as" choice — the mission's own side (default) or any other side that starts
  with units or buildings (e.g. the Emperor in Atreides 9a); Graphics: Original's custom / community pages have an
  "As: <house>" button between Cancel and Start (the original 54-button mission select page starts as written).
  The chosen side is human, the mission's side gets a computer player from its .MIS AI block; Mission Win / Fail
  events count inverted when the two are enemies (the same when allied/neutral); you also lose with nothing left
  and win when no hostile side is left. Chosen per start (nothing saved in settings), kept in save games; such a
  game does not advance campaign / community progress. `--map X --play-as N` starts as side N.
- **Skirmish**: map list (`maps/MultiplayerMaps.ini`) with a map preview, your house, 1–7 computer
  opponents (limited by the map), starting credits, tech level 1–7, AI difficulty, starting units, your colour (the
  original Practice page's six: Settings::skirmishColour = gNetPlayerColour, a COLOURS.BIN row; the AIs draw theirs
  with the original's colour loop, and units / buildings / radar / 3D models are drawn in the side's colour -
  `render/side_colour.hpp`, the original's side -> colour table 0x5175d8).
  Stock MP maps with a forced tileset use it (2Play11 BLOXTREE, 2Play12 BLOXBASE, 6Play3 BLOXWAST,
  the Christmas maps BLOXXMAS — converted from the 8-bit .R8 through bin/Palette.bin like LoadTileset 0x462d10).
- **Options**: Graphics (opens the Graphics page; the button names the active preset), cutscenes, music/sound volume,
  language, game speed (original GameSpeed 0..100, default 75 = 20 ticks/s; 95+ = 60 ticks/s), scroll speed (original
  ScrollRate 4..40, default 20), mouse controls (Original / Modern) | attack-move (On / Off; on in the Enhanced / 3D
  presets, off in Original — see Controls), smooth unit motion | frame time, production queue
  (Original / Extended, default Extended — see Controls), cheats (On / Off, default On) | factory rally points (On /
  Off, default On), order limit (Original = a group order reaches the first 64 selected units like the original /
  Unlimited, applies at once) | unit limit (Original = 1000 objects per side / Unlimited = up to 10000, for new games;
  both default Original, re/notes/limits.md), unit movement (new games), tactical pause (On / Off; on in the
  Enhanced / 3D presets, off in Original — see Controls), game data folder. The rows scroll inside the panel (mouse wheel, draggable scroll bar, the keyboard
  focus is scrolled into view); Back stays fixed below it.
- **Graphics page** (Options → Graphics; `--menu-page graphics|graphics-original|graphics-enhanced|graphics-3d|graphics-3d-classic|graphics-custom[-end]`):
  tabs Original / Enhanced / 3D / 3D Classic / Custom at the top (big enough to tap; owner decision 2026-11-18). The first four are one-tap presets — a tap
  applies it; the tab shows a preview (shipped pre-rendered in `assets/previews` for the default setups and every
  Custom row value; other combinations rendered offscreen and cached in `<pref>/previews`; docs/enhanced-graphics.md
  "Presets"), one line on the look and its main values.
  **Original** = graphics Original (the exact 1998 look); **Enhanced** (the default for new players) = graphics Enhanced,
  terrain Faithful (Designed (faithful), terrain v3; until 2026-11-11: Designed), Modern effects, soft shroud, health
  bars Selected, panel opaque, classic view Hold, art = the
  chosen redesign pack (pack.ini `kind=rendered`) or the original sprites — never an upscale; **3D** = the Enhanced
  values + graphics 3D, 3D terrain Faithful, sun shadows on, 3D models New (the OpenD2K 3D art pack; never the
original sprites — without the pack the 3D tabs only show "needs the OpenD2K 3D art pack" and `--graphics 3d` runs as
Enhanced, docs/3d-mode.md "Objects: models only") and the Reimagined look ("3D (Reimagined)"; the lite iPads: off);
  **3D Classic** = the same with 3D terrain Original tiles (the 1998 tile art on the heightfield) and Reimagined off.
  The Designed 3D terrain and plain (non-Reimagined) Faithful are legacy modes: Custom only, no new upgrades. **Custom** lists every graphics
  value grouped: Mode, Terrain, Art, Effects, Shroud, Interface (panel transparency, health bars, group numbers, infantry size), 3D (terrain,
  shadows, models), Display, Classic view; changing any of them (here or in the pause menu) makes the setup Custom.
  Display (resolution in Original / UI scale in Enhanced and 3D, fullscreen, render resolution) is not part of a
  preset and shows under every tab. The active preset is underlined; settings.ini `graphicsPreset`
  (original|enhanced|3d|3d-classic|custom; values that no longer match read as the preset they match, else Custom; a
  stored `custom` stays Custom). `--graphics-preset original|enhanced|3d|3d-classic` applies a preset for one run (before
  the single-value flags). The page
  stays modern while Original is picked; Back returns to Options (the original SETTINGS page in Original).
- **In game**: Esc (or P) opens the pause menu (Resume / Options / Mission briefing / Save game / Load game / Restart
  mission / Quit to main menu / Quit game / Cheats when enabled; on short windows such as phones the buttons below
  Resume sit in two columns). Mission briefing (campaign and custom missions; none in skirmish, like the original's
  INGAME_SKIRMISH) is the original RECAP page's text in our style: the IG<h><n>MIS list box's EnterText keys
  (Text.UIB, current language) or the custom mission's own briefing, wrapped, scrolling by wheel / drag / scroll
  bar / Up-Down; Back or Esc returns (screenshot names `pause-briefing`, `pause-briefing-end`). Save game / Load game show the 10 slots (saving picks the
  first empty slot, else the oldest; "Overwrite" replaces a used one); Options has the gameplay rows plus the graphics values switchable in battle (resolution / UI scale, render, art, effects, health bars, shroud, sun shadows, panel transparency, terrain, classic view key — not the graphics mode, chosen in the main menu only) and the volumes; they scroll when the window is too small, Back stays fixed. After the MISSION ACCOMPLISHED / FAILED banner, a click or Enter returns to the menu (campaign missions: the score page, then the territory map).
- Keyboard: arrows/Tab move the focus, Left/Right change values, Enter activates, Esc goes back.

## Cutscenes
The original's VQA movies play where the original plays them (re/notes/campaign-flow.md §7): the
intro at startup (the full intro the first time, the title movie afterwards), before house
selection (Campaign), the house movie, the map-unfolding movie, the briefing movie before each
briefing page, the defeat movie after a lost mission, the house ending after mission 9, and the
original main menu's "Replay intro". Esc, Space, Enter or a click skips one. Settings: Enhanced
Options → *Cutscenes* Off / On / On + intro; Original Settings → *Cutscenes*. The Enhanced main
menu has **Movies** to rewatch any of them.
- Decoders are our own: `src/formats/vqa.*` (PC hicolor VQA: Format80 codebooks, RGB555 vector
  pointers, IMA ADPCM sound) and `src/formats/ps1_str.*` (PS1 STR: MDEC v2 video, XA ADPCM).
  Player: `src/platform/movie_player.*` (frames streamed into a texture, synced to the audio clock;
  nearest scaling in Original graphics, linear in Enhanced, letterboxed). docs/formats.md.
- Where the movies come from, first match: `<data>/../movies/*.VQA` (0-byte placeholders are
  skipped), `~/Library/Application Support/OpenD2K/Dune 2000/Movies/*.VQA` (the data-folder page's
  *Choose installer* takes a Gruntmods cutscene installer and unpacks it there), then a **PS1 disc
  image** (data-folder page → *PS1 disc image…*, a `.cue` or `.bin` of Dune 2000 for the
  PlayStation; settings.ini `ps1Image`; `--ps1 IMAGE` for one run). The PS1 disc has 38 of the 41
  movies (intro, 27 briefings, endings, defeats, house montages) at 320x208; it has no title,
  map-unfolding or Tiberian Sun clip.
- Command line: `--movie NAME|FILE.VQA` plays one at startup (e.g. `--movie mve_briefing_ordos2`;
  with `--menu-screenshot` it captures the movie after `--frames` frames), `--movie-house H`
  for `mve_lost`.

## Languages
English / Français / Deutsch / Español / Русский (PS1) / Русский (перевод) / Русский (AI) — one pick switches text, fonts, the
sidebar art (ui_<lng>.r16), speech and cutscenes (docs/languages.md). Enhanced Options → *Language* plus the
Advanced rows *Text | Voices* and *Cutscenes* (each from any language); Original Settings → *Language* (our
page D2K_LANGUAGE, `--menu-page language`). A change reloads the front end; a running battle keeps its language.
- English/French/German/Spanish come from the Gruntmods data (Text<Lng>.UIB, FONT<Lng>, GAMESFX<Lng>,
  ui_<LNG>.r16, `*_F/_G/_S.VQA` from that language's cutscene installer, else the English movies).
- Русский (перевод): a Russian PC translation folder: the Fargus CP1251 text + Cyrillic fonts, the Stream dub
  and its Russian-dubbed VQAs. It is found at `<Dune 2000>/../ru-pc` or set on the data-folder page
  (*Translation folder…*, settings.ini `translationDir`, `--translation DIR`). The 96 Gruntmods-only keys stay English.
- Русский (PS1): speech and movies from the Russian PS1 disc image (`ps1Image`). 201 PC speech files map to PS1
  slots (docs/ps1-assets.md). Lines the disc lacks come from the Stream dub, else English. Text as Русский (перевод).
- Русский (AI, оригинальные голоса): the Russian text as Русский (перевод) (Fargus + fixes), speech from OpenD2K's
  AI voice set (251 lines; Russian voices created with AI, similar to the original — an unofficial fan work), the
  Stream dub's Russian cutscenes. How to get it (0.0.3+): **Options → Art pack → Extras → Russian AI voices →
  Download** (about 4 MB, CC BY-NC-SA 4.0 from 0.0.4); it installs into `<pref path>/Voices/ru-ai/GAMESFX/*.AUD` (macOS:
  `~/Library/Application Support/OpenD2K/Dune 2000/`), then pick the language. The pack has voices only: without
  the Russian translation folder the text stays English. Without the voices the entry is dimmed with the hint. Lines the set lacks play in
  English (never the Stream dub); SFX stay the game's. Other folder: settings.ini `aiVoicesDir`, `--ai-voices DIR`.
- Command line: `--language en|fr|de|es|ru-ps1|ru-pc|ru-ai`, `--text-language` / `--voices-language` /
  `--movies-language CODE`, `--translation DIR`, `--ai-voices DIR`. `--sound-test` logs where each speech sample comes from.
- Code pages per source: the language's string table is drawn in its code page (CP1251 Russian / CP1252); text
  from community files (mission .ini names / briefings / [Text], their own TextUib, intel .txt, MultiplayerMaps.ini,
  Players/*.ini) is Latin unless the file is UTF-8 or Russian, and is converted where it is loaded (the catalog keeps
  UTF-8; in-game strings are recoded to the active code page). The Play font draws accents as they are; the
  Cyrillic bitmap font gets the bare letter ("Coup de Grâce" → "Grace", not "Grвce").

## Graphics: Original / Enhanced
Options → Graphics in the main menu (the Graphics page's presets / Custom "Graphics mode"; the original SETTINGS page's
Graphics button; a running game keeps its mode), `--graphics` on the command line. New players (no settings.ini) start
with the Enhanced preset; one-frame / screenshot / simtest runs keep the built-in defaults (Original).
- **Original** (default of the one-frame runs): the 1998 presentation. Sprites and tiles pixel-exact (nearest scaling),
  the original selection brackets / health bars / pips / group digits, the original placement
  markers, and the original in-game frame (UIBB.R16 + UI_ENG.R16, `src/render/classic_sidebar.*`,
  re/notes/ui.md): OPTIONS button and credits counter on top, the radar (minimap, or the house
  logo fading in without an outpost / below 100 % power), repair / sell / guard / retreat buttons,
  UPGRADE (upgrade page) and STARPORT (starport page: left click picks a unit, right click puts it
  back, the picked count on the icon, PURCHASE sends the order, MAIN cancels it) buttons, the
  power bar, the building (left) and unit (right)
  strips with scroll arrows, the grey icons + build "clock", Ready / Hold in the cycling green, the
  mission timer and message lines in FONTCOL. **Resolution** (Options → Resolution, like the
  Gruntmods/CnCNet high-res patch's GameWidth/GameHeight): Auto (default: the largest integer scale
  with at least 640x400 game pixels, filling the window), 640x400 … 1920x1080, or Native (the window's
  pixel size at scale 1). The frame is drawn at that game resolution into an offscreen target and
  scaled to the window (whole multiples: nearest; other factors: pixel-art filtering; letterboxed).
  Above 640x400 the battlefield grows, the sidebar keeps its size at the right edge and gets more
  icon rows, and UIBB.R16 is extended the way the high-res patch builds UIBB_<w>x<h>.R16 (options bar
  tiled, sidebar build block tiled, power bar anchored to the bottom).
  Mouse: left click an icon builds / picks up a ready building, right click holds then cancels;
  arrows scroll by one (right click: a page; the wheel works too); repair / sell toggle a click
  mode for your buildings (repair also sends a damaged vehicle to a repair pad); guard / retreat act
  on the selected units; radar click centres the view (with units selected: moves them there),
  right click deselects (Modern controls: left = camera, right = order there - also on the Enhanced /
  3D minimap); OPTIONS opens the pause menu. The view has the fixed original scale.
  **Order feedback** as in the original (re/notes/ui.md "Order feedback"): the EX_PUFF ring at a
  move / attack-ground click, the attacked unit / building blinks grey twice; Enhanced / 3D: green /
  red ground rings at the target and a red ring pulsing around the attacked object.
  **Tooltips** as in the original (FUN_0044b5c0): over the build strips / starport / upgrade
  pages at once (name + price, yellow boxes left of the icon column); after the mouse rests ~18
  frames over repair / sell / guard / retreat (and the radar button's MapToggle in skirmish), the
  power bar ("Power 155%") and the battlefield ("Unrevealed Terrain", own unit / building names,
  "Enemy Unit" / "Enemy Structure", grey tile tooltips such as "Spice").
- **Mouse cursors** (both modes): the original animated MOUSE.R16 cursors replace the system
  cursor — move / attack / can't move / select / enter (dock, repair pad, capture) / deploy /
  sabotage / infantry-only, sell / repair (and their "can't" variants) in the click modes, air strike
  and death hand targets, the radar-move ring, scroll arrows (crossed out at the map edge); menus
  show the arrow. Chosen like the original every frame (`src/render/cursor.*`, re/notes/ui.md
  "Cursors"); with Modern controls they describe the right-click order. Original: UI scale,
  pixel-exact (one game pixel per cursor pixel); Enhanced: Scale2x frames at the original size in
screen points (like a system cursor; not scaled by the window or the zoom). On the desktop the chosen
  cursor is handed to the OS as an animated system cursor (`CursorRenderer::showSystem`), so the pointer
  keeps moving when a frame is late; the iPad, one-frame runs and the fullscreen notch band draw it.
  The radar-move ring also shows over the Enhanced / 3D minimap while units are selected. `--cursor-at X Y` /
  `--cursor-mode N` place a virtual cursor for `--screenshot` runs.
- **Enhanced**: Scale2x-upscaled sprites/tiles with smooth filtering, free zoom (wheel), and the
  Enhanced in-game UI, a modern procedural skin (docs/enhanced-graphics.md "In-game UI"; scales with
  the window: 1.5x at 1280x800, 2x at 1920x1080, or the UI scale setting):
  - right-hand column: the minimap in a modern frame ("radar offline" screen while the radar is off -
    outpost + 100 % power rule, original object rules), repair / sell / guard / retreat buttons and
    UPGRADE / STARPORT (enabled under the original's conditions); below it the production panel: a
    power meter (the original percent rule and colours), four tabs (Buildings / Infantry / Vehicles /
    Special) as a segmented control with a ready badge and a progress line, auto-selecting a tab that
    has items; a 2-column grid of large icons in bezels with empty bezels below, the original clock
    wedge, pulsing READY / HOLD, costs, extended-queue counts / infinity, greyed icons exactly like the
    original sidebar. Special = palace weapons / air strike, upgrades (left click upgrades / resumes,
    right click holds then cancels) and the starport (PURCHASE / CANCEL, prices, stock, picks; leaving
    the tab with picks cancels them). Two scroll buttons (and the wheel) scroll the grid.
  - top: OPTIONS (pause menu), power readout with a lamp, credits readout, the mission timer when one runs.
  - no selection panel: health bars above selected units and buildings (a selected building: brackets
    around its whole footprint, the bar centred above it, the PRIMARY "1"); deploy / self-destruct /
    thump / stealth with D or a second click, primary with a second click on a factory, upgrades on
    the Special tab, control groups on the keys (Ctrl+1..0 / 1..0); an own unit's group number as a
    small badge left of its health bar (Interface → Group numbers: Off / Selected / Always, default
    Always; also in 3D; not part of a preset; Original keeps the original digit on selected units).
  - Options "Infantry size" (Interface; Original / 1.25x default / 1.5x, settings.ini `infantryScale` 100|125|150,
    `--infantry-scale 1|1.25|1.5`, also in the in-game options; not original, not part of a preset): infantry drawn
    bigger, render only - 2D sprites (and their sun / silhouette shadows), 3D infantry models (their shadows, model
    picking, anchors), the PS1 mode's original-sprite billboards and their ground shadows, all grown about the soldier's
    feet (`MapRenderer::kInfantryFootY`, 4 px under the unit position). Selection boxes (2D) / rings (3D), health bars,
    group badges and picking (2D: `Session::snapToDrawnInfantry`; 3D: the model box / a wider radius) follow. Graphics:
    Original and the classic view always draw 1x. At 1.5x a full sub-cell group (five soldiers in one cell) reads as a
    tight crowd: neighbours overlap by about a third of a figure, still readable (`D2K_INFANTRY_DEMO=1` spawns such
    groups at `--at` for screenshots; `D2K_INFANTRY_SCALE` overrides the setting).
  - modern procedural chrome at native resolution (no original UI bitmaps) in Dune 2000's palette: a
    dark brushed-bronze / leather column with a sand-amber edge (a faint house-colour glow), volumetric buttons with vector icons (hover / pressed / active / disabled), a
    segmented tab control, modern credits / power / timer readouts, a power meter, icon bezels with the
    AI-upscaled icons when an art pack is installed, "radar offline" screen; text in the embedded Play
    font (OFL; Cyrillic) with our labels translated (EN/FR/DE/ES/RU); Settings "UI scale" (Auto /
    100..300 %, `--ui-scale`). Spice pips: harvester load (green / black), refinery / silo storage.
  Hover tooltips on everything (icons, tabs, buttons, plates).
  - Options "Panel transparency" (Off default / Light / Medium, settings.ini `panelTransparency`,
    `--panel-transparency off|light|medium`; not original): the column's background becomes translucent
    over a dark veil and the battlefield is drawn under it (icons, text, buttons stay opaque; clicks on
    the column still never reach the map; the camera limits use the visible part).
  - The modern front end (main menu, missions, skirmish lobby, options, data folder, load, movies,
    community pages), the Enhanced pause menu / in-game options / save-load slots, the cheat menu and
    the end-of-game prompt use the same Play font and are translated too (EN/FR/DE/ES/RU, our strings
    only; game texts stay the game's). The original .uil pages keep the original bitmap fonts.
- **Art packs and modern effects** (Enhanced only; `docs/enhanced-graphics.md`): replacement images at any
  resolution from `artpacks/<pack>/` (frames by DATA.R16 index, terrain tiles per tileset, optional
  house-colour and shadow masks, falling back to the upscaled original; mip-mapped), and render-side
  effects: particle fireballs / smoke plumes / sparks / debris, muzzle flashes, rocket smoke and sonic
  rings, dust trails and tread marks (3D: lit track / tyre imprints in the sand), burning buildings and vehicles, spice sparkle, light glows,
  screen shake, smooth vehicle and turret turning, a vignette. They hold 120 Hz on a
  ProMotion display. The Original mode ignores both settings. **Effects intensity** (Options → Graphics → Custom →
  Effects, next to "Effects"; `effectsIntensity`, `--effects-intensity`): *Clean* is the default (owner 2026-11-16); *Balanced* keeps a single
  explosion's full look but scales the effects down as the view gets busy (hit smoke clears in 1-3 s, smaller /
  thinner / fewer puffs, nearby wreck columns merge, a few columns per screen), and smoke turns see-through over
  units (more over the player's selected ones); *Cinematic* = the full look of before (only a light see-through);
  *Clean* = short effects, minimal smoke. Enhanced 2D, plain 3D and Reimagined.
- **Art pack download** (Options → **Art pack**; `platform/artpack_download.*`, `menu_artpack.cpp`, docs/release.md
  "Art pack"): shows the installed version / not installed / "update vX available", Download with a progress bar
  (MB, MB/s), Cancel (the next Download resumes), errors with Retry and "Open download page". The Graphics page's
  3D tab offers "OpenD2K 3D art pack, NNN MB — Download / Later" while the pack is missing; its Enhanced tab says
  "Art: Original sprites (no art pack)" with **Get the art pack**, the Custom tab's Art header has the same button, and
  the Original front end's SETTINGS page has an **Art pack** button (half of the Resolution row).
  **First-run welcome page** (`Menu::pageWelcome`, once per install, settings.ini `firstRunArtPackAsked`; both front
  ends): right after the game data is set up - what OpenD2K is, "Choose your look" (Original / Enhanced / 3D / 3D Classic cards with
  the preset previews; a tap applies the preset; the 3D cards disabled until the pack is installed, a tap marks one "after the
  download" and that preset is applied once the pack installs), and the art pack offer (size from the manifest fetched
  when the page opens, else "about 600 MB"; Wi-Fi note on phones/tablets; Download with progress, it continues in the
  background) with Not now / Continue. Older settings.ini files without the key never show it. `--menu-page
  welcome[-downloading|-installed|-failed|-nomanifest|-graphics|-graphics-custom]`; `D2K_PREF_DIR=<folder>` runs with a
  temporary settings folder (a new one = a new player). The manifest
  (`artpack-manifest.json` of the latest GitHub release of OpenD2K/opend2k) is fetched only when Options opens
  (toggle "Check for updates when Options opens") or on "Check now"; nothing downloads before Download is pressed.
  Size + SHA-256 checked, unpacked with a path-traversal guard into `<settings folder>/artpacks/<name>` (temp
  folder, then swapped in), then selected as Art + 3D models: New without a restart. HTTPS via NSURLSession
  (macOS/iOS), WinHTTP (Windows, untested on hardware), libcurl loaded at run time (Linux, tested on macOS via
  `D2K_HTTP_BACKEND=curl`). Headless: `--artpack-check`, `--artpack-install`, `--artpack-manifest URL`,
  `--artpack-dir DIR`, `--http-get URL FILE`.
- **Terrain** (Enhanced; its own switch, independent of Art and Effects; `docs/enhanced-graphics.md`
  "Designed terrain", "Designed (faithful)"): Options / in-game options → Terrain: Original tiles / Upscaled
  (built-in or the art pack's tiles) / **Designed** (terrain v2): the 3D mode's designed terrain - CC0
  materials, rock-scan crags along the cliffs, sun shadows - baked from straight above into 16x16-cell chunks
  at map start (~0.6 s), exactly on the tile grid; harvested / regrown spice and concrete re-bake small
  regions / **Faithful** (terrain v3, the Enhanced preset's terrain): the same bake laid out after the
  original tiles - the original's rock outlines, cliffs as shaded relief in its own colours (lit tops, dark
  faces, rim, soft shadows), non-buildable rock visibly broken, the original's 32x16 concrete slabs (the same
  with and without a building on them); sand and buildable rock as in Designed. The look follows the game's
  passability: dark raised cliffs only where no vehicle can go, rock vehicles can use always light and level,
  blocked rock that the original paints pale marked by boulders. Spice lies in organic patches in both. 3D has the same choice ("3D
  terrain": Original tiles / Designed / Faithful). `--terrain2d original|upscaled|designed|faithful`,
  `--terrain3d tiles|designed|faithful`.
- **Vehicle animation** (Enhanced and 3D; not original; render-only; docs/enhanced-graphics.md "Vehicle animation"):
  Options → Graphics → Custom → Effects: "Vehicle animation" Original / Modern (the presets: Modern) - hulls squat
  when setting off, dip their nose when stopping, roll in turns, bounce once over a ground change and
  recoil on firing (nothing else moves a standing vehicle) (dust at the start with Modern effects); `--vehicle-animation original|modern`. With Modern
  effects, muzzle flashes, tracers and projectiles start at the real barrel tip (models' / pack's `fx_muzzle`
  anchors, or measured on the original turret sprites; "Barrel tips").
- **Lighting** (Enhanced and 3D; not original; docs/enhanced-graphics.md "Lighting"): Options → Graphics → Custom →
  Lighting and the in-game options: **Time of day** Day / Dawn (low pink-orange sun) / Dusk (red-gold, long shadows) /
  Night (cool blue moonlight, still readable) / Cycle (a 16-minute day over a long battle, from the game clock) and
  **Lighting** Classic (the old light) / Modern (warm sun against a cooler sky, more contrast, bloom on highlights,
  stronger glints on 3D metal; the Enhanced / 3D presets). Lamps at dusk / night (faint by day with Modern):
  vehicle headlight beams and red tail lights, harvester beacons and work lamps, flyer navigation lights, building
  lamps (lit doors / bays, floodlights, beacons, refinery glow, starport landing lights, repair pad lights; dimmed
  and flickering on low power); 3D models' `fx_light*` anchors. Redesigned buildings (3D models / the redesign pack)
  glow from inside instead: emissive lamps, wind trap energy cores (pulsing), cyan strips, the refinery's windows
  (3D: glTF emission; 2D: the pack's `.glow.png` layers), off without power / when destroyed, no more lamps floating
  beside them (docs/enhanced-graphics.md "Emission"). 2D: the terrain bake follows the light (one
  re-bake on a change), a grade over the map; 3D: the sun moves, spot / point lights - every lamp in view lit (clustered light grid, budget 768; docs/3d-mode.md "Dynamic lights"). `--time-of-day`, `--lighting`.
- **Quality** (Enhanced and 3D; not original; docs/enhanced-graphics.md "Quality"): Options → Graphics → Custom →
  Quality: **Quality** Low / Medium / High (a shortcut: HDR off/on/on, MSAA 1x/2x/4x, anisotropy off/4x/16x; the
  Enhanced / 3D presets set High), **HDR rendering** (with Modern lighting: half-float battlefield, bloom of the
  unclamped values, filmic tone map), **Anti-aliasing (3D)** Off / 2x / 4x, **Texture filtering (3D)** Off / 4x / 16x,
  **HDR display** Off / On (EDR on Mac XDR screens / Windows HDR: highlights above the UI's white; read at start -
  "Restart to apply"; only when the game starts in Enhanced / 3D; SDR silently where the display has none).
  Display: **VSync** On / Off / Adaptive (Adaptive falls back to On on the GPU renderer) and **Frame limit**
  Unlimited / 30 / 60 / 120. `--quality low|medium|high`, `--hdr on|off`, `--hdr-output on|off`, `--msaa 1|2|4`,
  `--aniso 1|4|16`, `--vsync on|off|adaptive`, `--fps-limit 0|30|60|120|144|240` (0 = unlimited; default: display refresh) (one-frame runs: struct defaults - no HDR,
  MSAA 4x, anisotropy 16x - unless given).
- **Display adjustments** (Enhanced and 3D; not original; docs/enhanced-graphics.md "SDR output and the display
  adjustments"): Options → Graphics → Display (every tab) and the in-game options: **Brightness**, **Contrast**,
  **Saturation** -50..+50, **Gamma** 0.80 - 1.40, **Reset picture** and a grey-step / colour test pattern; the
  last colour step of the frame, live; defaults = unchanged. Original: never applied (byte-identical).
  `--display B,C,G,S` (e.g. `--display 0,-25,110,0`). The SDR tone map's highlight shoulder is softer (knee 0.6).
- **Adjust on the battlefield** (live adjust mode; not original; 0.0.4): the in-game options (Enhanced and 3D) have a
  button beside Back that hides the menu and shows the paused battlefield undimmed with a compact bar at the bottom:
  Brightness, Contrast, Gamma, Saturation (hidden on Direct3D 12, where the adjustment pass is unavailable), the
  **Colour grade** Vivid / Realistic (3D) and **Effects intensity**, **Reset** (back to the values when the mode was
  opened) and **Done** (or Esc: back to the options page). Changes apply live; mouse, keyboard and touch; one row on
  very wide screens, else two or three (phones: the sliders in a 2 x 2 grid inside the safe area). Graphics:
  Original has no display adjustments, so no button there. Screenshot page: `--menu-page pause-adjust` (needs --map).
- **Classic view** (Enhanced and 3D; not original, like the C&C Remastered swap key): hold **Tab** and the
  battlefield shows the original 1998 graphics - original tiles, pixel-exact sprites, Classic effects, the
  original shroud edge and selection overlay - instantly, mid-game and while paused; a small "Original 1998
  graphics" caption sits at the top centre. Only the battlefield swaps (the Enhanced panel, radar and top bar
  stay); simulation, camera, selection and orders are untouched (3D: the 2D original view of the same spot,
  input follows the 2D view while it shows). Options / in-game options → *Classic view key (Tab)*: Off /
  **Hold** (default) / Toggle (a press switches it on / off); settings.ini `classicView`. Touch: the **1998**
  button. The Original mode ignores it. Tab, not Space: the original opens its in-game menu on Space (like Esc;
  Game__MainLoopFrame 0x448550) and binds nothing to Tab. `--classic-peek` captures it (`docs/enhanced-graphics.md`
  "Classic view").
- **Fullscreen edge scrolling** works against the display edges: also with the pointer in the
  menu-bar band around a MacBook notch (the game cursor stays clamped to the content area).
- Carryalls show their cargo: a carried harvester hangs under the carryall, and a delivery carryall
  bringing one unit (the free harvester) draws it below itself (0x42a5d0).

## Graphics: 3D (2.5D prototype)
Options → Graphics → **3D** (main menu) or `--graphics 3d`: the Enhanced UI over a 3D battlefield
(docs/3d-mode.md) — heightfield terrain from the map (rock plateaus, cliff slopes, rolling dunes,
outcrops) with the original tiles, sun light and soft terrain shadows, soft shroud, units /
buildings / projectiles / explosions as billboards using the existing sprites (facing frames turn
with the camera). Camera: pan as usual, wheel / pinch zoom (up to 6x, closer than the 2D looks' 4x), **Q/E** (Modern controls; **, / .** with any controls - Original controls use E for "select all") or middle drag rotate, **Ctrl+wheel**,
Page Up/Down or middle drag tilt, **Home** resets. All mouse input (selection, orders, placement,
minimap) works through 3D picking. Needs the SDL GPU renderer (Metal); otherwise the game shows the
Enhanced map and logs why. Modern effects, the rally flag, health bars and the cheat spawn preview are drawn in 3D
too; the PS1 disc's building/vehicle models or the built-in "new" model pack can replace the billboards
(Options → *3D models*, docs/3d-models.md). **Infantry** (Options → Graphics → 3D, and the in-game options: Models /
Original sprites; settings.ini `infantry3d`, `--infantry3d models|sprites`; GitHub issue #6, render only): Original
sprites draws the soldiers as the original sprites standing in the 3D scene (as the PS1 models do), vehicles and
buildings staying models; rings, bars, picking and Infantry size follow (docs/3d-models.md "Infantry: original sprites").
**Ground detail** (Reimagined only; Options → Graphics → 3D: Off / Sparse / Dense, default Dense; settings.ini
`groundDetail`, `--ground-detail`): render-only ground clutter from the ground clutter pack
(`artpacks/ground-clutter/clutter`, Poly Haven CC0 scans + procedural pieces, `tools/models/clutter_kit.py`) - boulders,
talus rubble, dry shrubs, dead wood and rare old scrap on cells no unit uses (cliff feet, ledges), only pebbles, gravel,
flat slabs and tufts under 3 px on cells units use; never on buildings / footprints / concrete / spice (also ones
appearing later), shrouded, casting sun shadows, not pickable. docs/3d-mode.md "Ground clutter".
**Dust haze** and **Ground dust** (Reimagined only, render only, both on by default; Options → Graphics → 3D and the
in-game options in 3D; settings.ini `dustHaze` / `groundDust` on|off, `--dust-haze` / `--ground-dust`, env
`D2K_HAZE_OFF=1` / `D2K_GROUND_DUST_OFF=1`): Dust haze = broad wind-blown dust veils drifting slowly across the map
with the wind, dimming (up to ~14 %) and warming the light on the terrain, buildings, units and billboards (it
replaced the old cloud shadows: Arrakis has no clouds). Ground dust (needs Modern effects, scaled by Effects
intensity) = dust plumes behind moving ground vehicles (bigger and denser with speed; full on sand / dunes / spice,
faint on rock, none on concrete; drifting with the same wind) and a short dust ring billowing out of a new
building's footprint when it appears (placed or an MCV deployed; not with Building placement: Drop-in, which raises
its own landing dust). The dust takes the ground's colour (spice orange-rust, sand warm sand, rock grey-brown grit),
is lit by the sun (bright warm top / sun side, cooler shaded underside), casts a faint soft shadow on the ground and
settles over ~2.5-4 s. **Aerial haze** (Reimagined only, render only, on by default; Options → Graphics → 3D and the
in-game options in 3D; settings.ini `aerialHaze` on|off, `--aerial-haze`, env `D2K_AERIAL_OFF=1`): aerial perspective
by view distance - the far part of a tilted view fades towards a pale warm desert-sky haze (none at the near edge, ~15 %
at the far edge of the default view, at most 50 % far away; weaker at night) - plus a gentle day bloom on the brightest
sand. docs/3d-mode.md "Atmosphere". **Sand drift** (Reimagined terrain only, render only, on by default; Options →
Graphics → 3D next to Aerial haze and the in-game options in 3D; settings.ini `sandDrift` on|off, `--sand-drift`, env
`D2K_SAND_DRIFT_OFF=1`): now and then (rare gusts, long lulls) a gust passes: thin soft pale ribbons of sand skim low
over the open sand along the wind and the ground's own sand streams downwind in a broken veil, then settle - no storm,
no darkening (`D2K_SAND_DRIFT_MODE=ribbons|ground|both` to compare, default both); never on rock / concrete / thick
spice, under the shroud or over units. docs/3d-mode.md "Sand drift". **Sandstorm shroud** (Enhanced 2D with Shroud: Soft, and 3D; render
only; the default of the Enhanced / 3D presets; Options → Graphics → Shroud → Shroud look: Black / Sandstorm and the
in-game options; settings.ini `shroudLook` black|sandstorm, `--shroud-look`, env `D2K_SANDSTORM_OFF=1`): the unexplored
ground under an opaque dust storm seen from above instead of black - layers of billowing dust lit from the sun's /
moon's side (lit tops, shadowed folds), wind streaks, blowing sand, gusts sweeping through, now and then a darker
wall of dust; ochre by day, orange-brown at dusk, dark blue-grey with moonlit tops at night. It ends over the explored
ground like the tail end of a storm, in stages (the body thinning out, separate clumps, veils, loose sand; small
gusts drift a few cells in), and in Enhanced 2D it goes on beyond the map's edges. **Storm lightning: On / Off**
(default On; next to the Shroud look; settings.ini `stormLightning`, `--storm-lightning`): rare soft flashes deep
inside the storm, sometimes with a thin bolt - at most one every 8-20 s, one smooth pulse under half a second, never
within 6 cells of explored ground. Hides exactly what the black hides (in 3D also the relief); Original, minimap and
radar stay black. Without the GPU renderer's custom shaders (Direct3D 12 in 2D, OpenGL, software) a texture-based
twin draws the look. docs/enhanced-graphics.md "Sandstorm shroud". **Wildlife** (Enhanced and 3D, render only; on in the Enhanced / 3D presets and for every Enhanced / 3D setup of an older
settings.ini, off in Original; Options → Graphics → Effects and the in-game options; settings.ini `wildlife` on|off,
`--wildlife on|off`, env `D2K_WILDLIFE_DEBUG=1|2|3`): hopping desert mice (they sit up at a unit, bound away from it
and dig themselves in, sand flying), one or two hawks soaring in thermals and leaving at night, bats out of the rock
edges at dusk / night, scorpions that square up and slip into cracks - our own designs as smooth, animated meshes
built in code, lit by the time of day with real shadows (3D: the model shaders; 2D: sprites rasterised from the same
meshes), in real time at every game speed, never on shrouded cells, a handful on screen. docs/enhanced-graphics.md
"Wildlife". **World beyond the map** (Reimagined only, render only, on by default; Options →
Graphics → 3D and the in-game options in 3D; settings.ini `mapSurroundings` on|off, `--map-surroundings`, env
`D2K_SURROUND_OFF=1`): instead of ending in a black void the map sits inside a larger desert - a decorative,
non-playable ring of land (20 cells, then flat sand to the horizon) that continues the map's own edge (mirrored
terrain: rock goes on as rock, sand as sand, cliffs keep going, an edge base stands on a larger plateau; no seam)
and blends into procedural plateaus, mesas, outcrops and dunes with the same light, shadows, haze and a sparse
ground clutter. The land beyond is a little darker and greyer with a faint line along the edge, takes the shroud of
the nearest edge cell (black until explored) and never hides the battlefield. The 3D camera may scroll 5 cells past
each edge (2D and 3D without it: the old clamp). A click or the moving pointer out there shows a small red cross
briefly; orders, picking and the game logic are unchanged. Off = the old black void. docs/3d-mode.md "World beyond
the map". **Realistic grade** (Reimagined only, render only, off by default since 2026-11-21 - vivid is the default look; optional;
Options → Graphics → 3D and the in-game options in 3D; settings.ini `naturalGrade` on|off, `--natural-grade`, env
`D2K_GRADE_OFF=1`): batch 1 of the audit against the Defcon Zero trailers (docs/reimagined-audit.md) - dark, worn
objects on a pale, calm ground instead of cream models on orange sand. A colour grade of the 3D picture (saturation
-22 %, a filmic toe, cooler shadows; the Modern day's orange sun a pale straw yellow); the ground palette pale ochre
sand, rust / cinnamon spice (thick darker than thin), buildable rock with 40 % less contrast, calmer cliffs, grey
concrete; models a third darker with their house colours kept as accents and fine sand dust on up-facing surfaces
and over their foot; ground occlusion round buildings and walls (in the terrain's splat, rebuilt only when buildings
change) and a soft blot under every ground unit; sand lying raggedly over the edges of concrete slabs. No new
assets, no measurable frame cost. Off = the vivid look from before, unchanged. docs/3d-mode.md "Realistic grade".
**Photo terrain** (Reimagined only, render only, on by default; Options → Graphics → 3D and the in-game options in
3D; settings.ini `photoTerrain` on|off, `--photo-terrain`, env `D2K_PHOTO_OFF=1`): the ground's detail is real
photographed ground - seven CC0 Poly Haven scans (fine sand, wind-rippled sand, stony sand, cracked sandstone,
fractured rock, layered sandstone on the cliff faces, weathered concrete) instead of the procedural ripples, pebble
dots, cracks and brick-like strata. The palette, the layout and the spice (still procedural, thick darker than thin)
stay; no visible repeat at any zoom; not slower. Needs the photo terrain pack (`artpacks/photo-terrain`, 78 MB, not
in git: `.venv/bin/python -I tools/fetch_photo_terrain.py`); without it the procedural ground is drawn.
docs/3d-mode.md "Photo terrain". **Ambient occlusion** (Reimagined only, render only, on by default; same pages;
settings.ini `ambientOcclusion` on|off, `--ambient-occlusion`, env `D2K_SSAO_OFF=1`): screen-space ambient occlusion
at half resolution - soft dark creases where buildings meet the ground and between their parts, under hulls, in
cliff crevices and between rocks - on the sky light only (the sun's light is untouched), combined with the Realistic
grade's building occlusion rather than added to it; +0.35 ms at 1280 x 800. docs/3d-mode.md "Ambient occlusion".
**Headlights** (the Warm / Natural option is hidden in 0.0.4, Natural comes back in 0.0.5: always Warm; Enhanced 2D with Modern effects and Reimagined 3D, render only; Options → Graphics →
Lighting and the in-game options; settings.ini `headlights` warm|natural, `--headlights`; not part of a preset): Warm
(default) = the warm cones on the ground, Natural = soft cool-white beams with light shafts at dusk / night. Both start
at the vehicle models' own lamps and follow the hull's pose; 3D Classic and Original keep the warm cones.
docs/3d-mode.md "Headlight beams".
**Vehicle wrecks** (Reimagined with Modern effects and 3D models, render only, on by default; Options → Graphics →
Effects (since 0.0.4; it covers Enhanced 2D too) and the in-game options; settings.ini `vehicleWrecks` on|off,
`--vehicle-wrecks`, env `D2K_WRECKS_OFF=1`):
a destroyed ground vehicle no longer just vanishes in its explosion. The fireball is half as big again and cooks
off, hot debris flies in arcs, and the vehicle's own model stays 7-10 s as a charred hulk with ember veins, small
flames and a thin smoke column - a tank's turret is blown off and lands beside it - then sinks and crumbles away,
leaving the scorch mark and a little debris. The unit itself is removed and its cell freed exactly as in the
original (no game-logic change); a hulk a live unit drives into crumbles at once. Timed in real seconds (the same
at any GameSpeed), at most 24 hulks. Off = the old death. Infantry: unchanged. docs/3d-mode.md "Vehicle wrecks".
**Vehicle wrecks in Enhanced 2D** (0.0.4; the same setting, with Modern effects): the dead vehicle's own sprite
(body + turret at its last drawn facings) stays 7-10 s as a charred hulk under the live units - darkened, an ember
glow dying down, the old wreck fire and smoke on top - then fades out; a unit driving into it makes it fade at once.
Effect seconds (frozen when paused), at most 24. Infantry and flyers: unchanged (no 2D crash).
docs/enhanced-graphics.md "Vehicle wrecks".
**Aircraft crashes** (the same setting, 2026-11-18): a destroyed ornithopter or carryall no longer vanishes in
mid-air. It takes a fire burst on the hull, loses control and falls for 0.7-1.6 s along its heading - the
ornithopter in a winding flat spin, banking over; the carryall nose down, rolling slowly - dragging fire and a
black-to-grey smoke trail, its shadow running in to the impact point; it hits the ground 1-2 tiles on (always
inside the map, not on a building when there is room) with an explosion, a dust ring, debris and a scorch mark and
lies there 4.5-5.5 s as a small burning hulk that crumbles away. What a carryall carried falls with it; a vehicle
gets its own hulk beside the carrier's. Render only: the original removes the flyer and its cargo at the hit, and
that is unchanged (no damage where it falls). Checks: `D2K_VFX_DEMO=crash`. docs/3d-mode.md "Aircraft crashes".

## Render resolution, iPad
Options → *Render*: **Auto** / Full / Half (settings.ini `renderResolution`, `--render-resolution`; applies at the
next start, the row says "Restart to apply" until then). Full creates the window with
`SDL_WINDOW_HIGH_PIXEL_DENSITY`: a Retina Mac or iPad draws at its real pixels (2560x1600 output for a
1280x800-point window). Half draws at point resolution (a quarter of the pixels). Auto = Full, except Half on the
A10/A12-class iPads (`platform_info` DeviceTier::Low). Mouse/touch positions are converted from points to output
pixels as they arrive (`platform/pointer.hpp`); the Original game resolution, the Enhanced UI scale, the map zoom,
the touch targets and the scroll speed are chosen in points, so both look the same size, Full is sharper.
One-frame runs (`--screenshot`, `--menu-screenshot`, `--simtest`) use Half unless told otherwise, so screenshots keep
the `--window` size. The iPad build (iPadOS 17+, touch controls, data import from the Files app): docs/ios.md.

## Phone layout (iPhone)
Enhanced / 3D on a phone-sized screen (Options → *Touch UI* **Auto** / Phone / Tablet, settings.ini `touchLayout`;
Auto = Phone on an iPhone or a short side under 500 points, `--phone-layout` forces it on the Mac): the battlefield
fills the screen; a slim semi-transparent top bar (menu, click-mode chip, credits, power bar, mission timer, a
quick-build strip of the 5-6 most-built units with pins, the palace / air-strike slot, radar and hide-UI buttons),
a small see-through radar top-left (only with a working radar), the full sidebar as a right-edge drawer, small
command buttons bottom-left (with the Pause / Resume button when Tactical pause is on); the HUD fades when idle. *HUD size* Tiny / Small / Normal (`phoneUiSize`).
Details, gestures and screenshot flags: docs/ios.md "Phone layout".

## Controls
Mouse scheme: **Original** (default, as in Dune 2000) or **Modern** (Options → Mouse controls).

Original controls: a right click on the battlefield deselects. With **Drag keeps selection** On (default) it happens on release and only if the mouse did not move past ~6 px, so a right-drag pan keeps the selection; Off = deselect on press, as the original.

| Input | Original | Modern |
|---|---|---|
| Left click own unit | select it (Shift: add/remove); click a selected MCV (Devastator, thumper, saboteur) again: deploy (cursor: deploy / can't deploy) | select it; click a selected MCV / Devastator / thumper / saboteur again: deploy (same cursors; issue #4) |
| Left drag | box-select own units (replaces the selection; Shift adds) | box-select (Shift adds) |
| Left click with units selected | ground: move; enemy unit/building: attack; own refinery (harvesters): dock; repair pad (vehicles): repair | select |
| Left click own building | select it; again on a selected factory: make primary. With harvesters selected a click on an own refinery docks them (Enter cursor), with a vehicle selected a click on an own repair pad sends it to be repaired | select it (the right click below docks / repairs) |
| Ctrl + left click | force attack (any unit or building, else the ground) | — |
| Alt + left click on enemy infantry | force move: crushers drive over it (move order, no attack). Alt + click on an own soldier (not selected) moves onto his cell (not original; plain Move cursor) | — |
| Left click with a turret selected (no units) | enemy unit/building in reach: the turret fires at it (Ctrl: also own/allied ones); no attack-ground | select |
| Right click | deselect all | smart order for units or a selected turret: attack enemy under cursor, else move; own refinery (harvesters) / repair pad (vehicles): dock / repair (Enter cursor); Ctrl force attack, Alt force move (plain Move cursor over friendly units) |

**Battlefield keys** (one table: `src/platform/keybindings.cpp`; physical keys, so they work on any layout; not while typing a chat line or on the Cheats page; Ctrl / Cmd / Alt + key is never a hotkey). The "1998" keys are the original game's own (the community patch's hotkeys-func.c lists the same defaults; main loop 0x445e90). The planned Controls menu (ROADMAP 0.0.5) rebinds this table.

| Key | Action | 1998 | Notes |
|---|---|---|---|
| S | stop the selected units | yes | |
| D | deploy the selected MCV / Devastator / thumper / saboteur | no | the original deploys by a second click (D was "propose draw" in online tournaments) |
| A | attack-move (arm, then click) | no | the original's A = alliance request (network games) |
| W | patrol (arm, then click the far end) | no | with Attack-move on; multiplayer: the lobby's Patrol rule too |
| X | scatter | yes | GenerateUnitScatterOrder |
| G | guard (armed units, "Guarding") | yes | same as the GUARD button |
| R | retreat to the base position ("Retreat") | yes | same as the RETREAT button |
| T | repair mode (then click a building / a vehicle) | yes | sets the mode; the button toggles |
| Y | sell mode | yes | |
| P | make the selected building primary | yes | **Original controls** only; silent (the click says "Primary") |
| Shift+P | make the selected building primary | no | **Modern controls** (there P keeps opening the in-game menu) |
| P | in-game menu | no | **Modern controls** only (Esc always) |
| H | centre on the base (primary construction yard; with no building the MCV, which is selected) | yes | |
| N | select the next unit (wraps) and centre on it | yes | |
| B / Shift+B | select the next / previous production building (construction yard, barracks, factories, starport) and glide to it | no | Tab is taken (classic view, network board) |
| E | select all your units on the visible map | yes | Original controls; Modern controls in 2D. Modern + 3D: E turns the camera |
| Home | centre on the selected units (else buildings) | yes | Original controls; Modern controls in 2D. Modern + 3D: Home resets the camera |
| Q / E | 3D: turn the camera left / right | no | **Modern controls** (3D) |
| , / . | 3D: turn the camera left / right | no | all controls (the only turn keys with Original controls: E is "select all") |
| End | 3D: reset the camera (north up, default tilt) | no | all controls; Home does it with Modern controls |
| Page Up / Page Down | 3D: tilt | no | |
| 1..9, 0 / Ctrl+1..9, 0 | recall / assign control group (the same key twice: centre, Smooth camera) | yes | |
| Esc | cancel (attack-move, placement) / in-game menu | yes | |
| Space / Pause | tactical pause (Options → Tactical pause; network game: pause request) | no | |
| Arrow keys | scroll the map | yes | |
| Mouse wheel over the minimap | zoom the minimap x1 / x2 / x4 around the camera (Enhanced / 3D, not the phone layout) | no | the window holds still while dragging on it |
| Tab (hold) | classic view (Enhanced / 3D); network game: the player board | no | |
| Enter | network game: chat line (Enter sends, Esc cancels; every key goes into the line) | no | |
| Ctrl+Shift+C | cheats page (Cheats on) | no | |
| F9 | hot-seat multiplayer: next player's view | no | |

Not done yet: the original's F9 - F12 view bookmarks (taken by hot-seat F9 here), A = ally request (online games), +/- music. Conflict decisions (issue #4): with **Original controls** the original's keys win (E, P, Home) and the 3D camera moves to , . End; **Modern controls** keep Q / E, Home and P (menu) and add the original keys that do not clash (primary = Shift+P).

Both schemes:

| Input | Action |
|---|---|
| Right drag, arrow keys (screen edges in fullscreen) | scroll the map |
| Mouse wheel | zoom (over the map; Enhanced 2D 0.25x - 4x, 3D 0.3x - 6x) / scroll the build lists (over the sidebar) |
| Two-finger scroll (trackpad) | **Options → Scroll wheel / trackpad** (Auto default / Trackpad / Mouse; settings.ini `scrollDevice`). Trackpad (or Auto when the events look like a trackpad's): scrolling **pans** the map smoothly (precise fractional deltas, the OS "natural scrolling" direction as SDL reports it, scaled by Scroll speed), also with Graphics: Original; **pinch** zooms around the cursor (SDL_EVENT_PINCH_*); **hold the right button and scroll vertically** to zoom (counts as a drag: no deselect / order on release). Mouse: the wheel zooms as before. Auto classifies each wheel event (`src/render/scroll_input.*`, game_test `testScrollClassifier`): a fractional x / y is strong trackpad evidence, a horizontal component weak evidence, whole steps spaced apart strong mouse evidence (whole numbers inside a running trackpad gesture are ignored); a score with hysteresis (flips at +2 / -2), pinch always means trackpad; changes are logged at debug level. Touch devices are unaffected. |
| **Alt+Enter** (macOS also **Ctrl+Cmd+F**) | fullscreen on / off (not original; desktop only; in menus, in game and during movies; the same setting as Options → Graphics → Display "Fullscreen", saved; the shortcut never reaches a game hotkey) |
| Minimap click/drag | jump the camera |
| Sidebar left click | build; when READY, pick up the building to place it |
| Sidebar right click | pause, then cancel (refund) |
| Unit icons, Production queue **Extended** (default; not original) | left click +1, Shift+left +10; right click: build forever (∞); right click on an ∞ type: cancel it (refund like the original cancel); Ctrl+right (or Cmd+right): one fewer (an ∞ type finishes its current unit and stops; the last one in production is cancelled with refund). Per factory the types are built in the order chosen; finite counts are completed in place, ∞ types alternate round-robin (re/notes/economy.md §10). Icons show the count / ∞. Palace weapons keep the original clicks. **Original**: the original pick / hold / cancel |
| Placement | left click places (green = valid), right click / Esc cancels |
| Ctrl+1..9 / 1..9 | assign / recall control groups |
| (Cheats → Toggles) | debug markers, hide the shroud (view only) — no longer on the M / F keys |
| Esc | cancel placement / pause menu (with in-game options); P also opens it with Modern controls (below) |
| Tab (Enhanced / 3D) | classic view: the battlefield in the original 1998 graphics while held (Options → Classic view key: Off / Hold / Toggle) |
| Ctrl+Shift+C | cheats page (again: close); only with the Cheats option on |
| **Attack-move** (not original; Options → Attack-move (A): On in the Enhanced / 3D presets, Off in Original; Graphics: Original players set `attackMove=1` in settings.ini — the original option pages have no free row) | **Both schemes**: press **A** once (the attack cursor shows the armed mode), then left click; press **A** again, Esc, a right click, deselecting all units or opening a menu cancels it; or hold **A** + left click (Modern also: hold **A** + right click). Also on the minimap / radar. The cursor shows the attack ring while A is active; the order ring is orange (Enhanced / 3D; Original: the usual puff). The selected units (Order limit applies) walk to the cell; every check tick (each 8th tick per unit) an armed ground unit looks for the nearest enemy unit in weapon range (the original FindNearestEnemy), else whoever just shot it (within 8 tiles), else an enemy turret / building in range, and attacks it with the original attack states (chasing at most 8 tiles from where the fight began); when it is dead or out of reach the unit walks on; at the cell it guards. An enemy under the cursor is simply attacked. Unarmed units (harvesters, MCV, engineers) and aircraft just move. The original has nothing like it: its moving units only fire while waiting for a blocked cell (re/notes/combat.md §1). `src/game/attack_move.cpp` (queued orders, saved state) |
| **Patrol** (not original; on with Attack-move; multiplayer: the lobby rule **Patrol**, which needs Attack-move) | Press **W** (the attack cursor shows the armed mode), then left click the far end (also on the minimap); W again, A, Esc or a right click cancels. Each selected armed ground unit attack-moves there and, instead of guarding on arrival, turns round and attack-moves back to where the order found it, for ever; any other order to the unit ends it. Unarmed units and aircraft just move. Saved in the v14 QOL tail (only games with patrols have it), protocol 13. `src/game/attack_move.cpp` |
| **Veterancy** (not original; a rule of the game: single player Options → Veterancy (new games), off by default, settings.ini `veterancy`; multiplayer: the lobby rule **Veterancy**) | A ground unit that destroys enemy units or buildings (not walls) gains rank 1 at 3 kills, 2 at 6, elite at 10. Each rank: +10 % damage dealt and −10 % damage taken (integer percent on the original damage); an elite unit repairs itself up to half its hit points (1 % every 30 ticks). Gold chevrons over ranked units in sight (Enhanced / 3D). Records only for units with a kill, saved in the QOL tail from v15; with the rule off nothing changes. Protocol 14. `src/game/veterancy.cpp` |
| **Build plans** (not original; single player with Options → Production queue: Extended; multiplayer: the lobby rule **Build plans**) | Left click the icon of the building the yard is making (not ready, not on hold) and then the ground: the footprint shows as a pale blue plan and the building is placed there by itself when it is ready (the original placement rule, checked then; a blocked plan waits and is tried every tick; placing the type by hand or cancelling it drops the plan). The same queue holds wall lines (see the wall drag). Saved in the QOL tail from v16, protocol 15. `src/game/build_plans.cpp` |
| **Wall lines** (not original; with Build plans) | With a wall ready, press the left button on the ground and drag: the line runs straight along the longer side (32 segments at most), the cell the wall fits now shows green and the rest pale blue. On release the ready wall is placed on the first cell that fits and every other cell becomes a plan the yard builds next, one after another (an idle yard starts the next wall itself); segments too far from the base wait until the line reaches them. Cancelling the wall drops the rest. `src/platform/session.cpp` (input), `src/game/build_plans.cpp` |
| **Smooth camera** (not original; Options → Smooth camera: On in the Enhanced / 3D presets, Off in Original — the original scrolling stays exact; settings.ini `smoothCamera`, `--smooth-camera on/off`) | Render / input only (`src/render/camera_smooth.*`, `Session::applyCameraSmoothing`; the simulation never sees it). **Scrolling**: arrow keys / screen edges speed up and slow down over ~0.18 s (exponential, same top speed as Scroll speed). **Right drag** (iPad: one-finger pan) moves the map 1:1; let go while moving and it coasts (70 % of the speed, 0.15 s time constant, capped), let go after resting (>60 ms) and it stops. Momentum stops at the map edges (no push / overshoot). **Wheel zoom** (2D): the wanted zoom changes at once, the shown zoom glides there in ~0.14 s, re-anchored at the cursor every frame so the ground point under it stays put; a pinch still follows the fingers 1:1. **Minimap click / drag** (2D): a ~0.2 s glide when the target is within 1.5 views, else a cut. **Control group key pressed twice** (within 0.4 s): centres the view on the group (glide when near). **3D**: Q/E turn and Page Up/Down tilt rates ease in / out; zoom, jumps and turns were already eased by the 3D camera (`render3d::Camera3D`, ~0.06-0.09 s). **Units** (Enhanced / 3D, with Smooth unit motion): the drawn positions of ground units follow the tick interpolation through a 0.04 s exponential, so vehicles ease into and out of motion instead of starting / stopping at full speed in one tick (they trail the simulation by speed × 0.04 s, never lead it; jumps > 1.5 tiles snap). Turning is eased by the Modern effects (32 facings → continuous, shortest arc; `Effects::UnitVisual`). Clicks / box selection / 3D picking use the drawn positions (`MotionInterpolator::applyDrawn` / `toSim`), so what is on screen is what gets picked. Every step is the exact exponential for its dt: the same motion at 60 / 120 / 144 Hz (game_test `testCameraSmooth`). Debug: `D2K_DEMO_INPUT` (scripted wheel / keys / drags / minimap clicks) and `D2K_CAMERA_LOG=file.csv` (per-frame camera). |
| **Smooth driving** (not original; Options → Graphics, next to Vehicle animation: On in the Enhanced / 3D presets, Off in Original; needs Smooth unit motion; ignored with Graphics: Original; settings.ini `smoothDriving`, `--smooth-driving on/off`) | Render only (`src/render/smooth_drive.*`, called from `MotionInterpolator::apply`; the simulation never sees it - world hash and Original screenshots identical). The original drives tile centre to tile centre in 8 directions, stops and turns in place at corners of 90° or more, and its facings / turrets jump between 32 steps. **Path**: corners of a route (45 / 90 / 135°) are drawn as a quadratic Bezier through the corner tile's centre (radius ≤ 14 px, ≤ ~6 px from the corner; the drawn position stays ≤ 8 px from the simulated one, game_test `testSmoothDrive`). The corner ahead comes from the unit's own route (`Route[RouteSteps-1]`, `BlockTo` while turning); one only learned after the vehicle already drove up to the corner (a new move order at a waypoint, a new 13-cell route chunk) is not curved - it pivots there as the original. **Turning in place**: the turn's progress (its facing, interpolated between steps with the turn delay counter) moves the vehicle along the middle of the curve, so it creeps round while pivoting instead of stop-turn-go. **Speed**: eases down into a corner and up out of it (Hermite time warps of the curve), on top of the Smooth camera start / stop ease. **Body**: faces the curve's tangent / the leg it drives (not the sim's lagging facing when it turns while driving), else the sim facing between its steps; never faster than 1.5x the sim's turn rate. **Turret**: the sim's turret facing interpolated between its 32 steps at exactly the sim's rate (`TurretTurnDelay`), independent of the drawn body; fixed barrels follow the drawn body. **Lean**: Vehicle animation: Modern rolls the hull out of the curves it now really drives (~3° in a tile-radius corner) and dips the nose as it brakes into a corner. **3D**: wheel / sprocket / idler nodes turn with the distance driven, a low bob over rock (docs/3d-mode.md "Smooth driving in 3D"). A prediction that turns out wrong (re-planned route) is blended out over ~0.1 s. Picking uses the drawn positions (as Smooth camera). Not done: infantry (sub-cell spots, 8-frame sprites). Recordings: `d2k-compare/smooth-tanks/` (private review notes); demo `D2K_VFX_DEMO=route --vfx-demo --at 30 40` on H5V1; debug `D2K_DRIVE_LOG=file.csv` (per frame drawn position / facings of side 0's first units), `D2K_DRIVE_DEBUG=<unit index>` (path state on stderr). **Wheels and tracks** (3D, both model packs): the wheels turn and the track links run by the distance driven, the two sides counter-running in turns (docs/3d-models.md "Wheels and tracks"; recordings `d2k-compare/wheels-tracks/` (private review notes)). |
| **Unit movement: Modern** (not original; a game rule chosen per game: skirmish lobby row, Options → Unit movement (new games) for campaign / custom missions; the Enhanced / 3D presets set Modern, the Original preset Original (owner 2026-11-16); saved with the game; settings.ini `unitMovement`, `--movement original|modern`) | Ground vehicles drive free-angle string-pulled A* paths (straight lines at any angle), turn while driving at the original turn rate (tracked pivot for sharp turns, wheeled arc), accelerate / brake towards the original terrain speed (same time per tile of Chebyshev distance as the original at any heading), stop exactly on the goal tile's centre. No tile reservation: a vehicle owns the cell under its centre with the original cell bits, brakes for / follows the vehicle ahead, slides past clipped corners, asks idle friends to make room, re-plans round blockers. A group move order spreads the vehicles over their own tiles round the target; a taken goal tile near the end becomes the nearest free one. Attack states chase, brake to a stop when in range and fire with the original rules; the turret aims at the target while the hull drives. Harvester cycles, repair pads, carryalls, deploy, rally points, attack-move, AI orders unchanged. Infantry / aircraft / worms: original movement. Original stays bit-exact (simtest hash unchanged). `src/game/modern_move.cpp`, docs/modern-movement.md; recordings `d2k-compare/modern-movement/` (private review notes). |
| **Building placement: Assemble** (not original; Options → Graphics → 3D: Rise from rock / Drop-in / Assemble; Assemble in the Enhanced / 3D presets since 2026-11-16 - an old settings.ini with the preset's `dropin` moves to it; settings.ini `buildingPlacement` rise\|dropin\|assemble, `--building-placement`) | Graphics: 3D with building models (also the Reimagined models): during the original build-up time (same counter, render only) a placed building is built up from the ground part by part, after the Defcon Zero reference: a glowing survey outline + dust on the footprint, then the model's pieces (6-22 parts found from its connected triangle islands) bottom-up - the foundation and big blocks extrude behind a glowing cut, roof units are lowered in, side modules slide out of the core, masts swing up on a hinge, small units telescope out of the roof; sparks along the cuts, a weld flash + spark burst + dust where each part seats, the lamps come on at the end; selling plays it backwards. Buildings standing at the start / in a loaded save are drawn finished. docs/3d-mode.md "Assemble build-up". |
| **Building placement: Drop-in** (Options → Graphics → 3D; `--building-placement dropin`) | Graphics: 3D with building models: during the original build-up time (same counter, render only) a placed building comes down folded, lands with a dust ring, pebbles and a thud (S_BUILDCONC), unfolds bottom-up and switches its lamps on; the construction yard unfolds from the ground; selling plays it backwards. docs/3d-mode.md "Drop-in build-up". |
| **Tactical pause** (not original; Options → Tactical pause (Space): On in the Enhanced / 3D presets, Off in Original; settings.ini `tacticalPause`; Graphics: Original players set `tacticalPause=1` — the original option pages have no free row) | **Space** (or the **Pause** key; both mouse schemes) stops the battle; again resumes. Touch: a **Pause / Resume** button next to the command buttons (tablet: labelled; phone: a pause / play glyph). While paused nothing ticks (the game clock, the interpolation and the effect / day-night clocks hold; the camera, zoom, 3D turn / tilt and minimap still move), but every normal input works: select, box select, move / attack / smart orders, attack-move, rally points, sidebar build / queue / cancel, building placement, sell / repair, upgrades, starport. The orders wait in the world's order queue (`World::orders_`, saved with the game) and run on the first tick after the resume, exactly as if given at that tick (game_test `testTacticalPauseOrders`); the sidebar shows their effect after the resume. A "PAUSED" plate at the top of the battlefield (all looks). The Esc / P menu opens over it and closing the menu returns to the tactical pause. Single-player only (all games today); it ends by itself when the setting is turned off or the game ends. With the setting off nothing changes (Space stays unbound). `Session::toggleTacticalPause` (`src/platform/session.cpp`) |
| **Announcer** (not original; Options / in-game options → Announcer: Original / Modern; Modern in the Enhanced / 3D presets, Original in Original; settings.ini `announcer=original|modern`; Graphics: Original players set it in settings.ini — the original option pages have no free row) | Original = the 1998 speech queue exactly (4 waiting lines per ring; a full ring drops the NEW line, so a BUILDREADY can be lost in a fight). Modern: BUILDREADY / UNITREADY / DEATHREADY / NEWOPTIONS are never dropped (they replace the newest waiting repeated warning - UNDERATTACK, HARVATTACK, UNITLOST, BUILDINGLOST, WORMATTACK, LOWPOWER, LOWMONEY, SILOSNEEDED - or wait for a free slot) and a line already waiting is not queued twice; throttles and lines are the original's. Presentation only (per viewer, no effect on the simulation or the lockstep hash). `game::SoundSystem` (re/notes/audio.md §8, game_test `testSpeechPolicy`) |
| **Minimap without radar** (not original; Options / in-game options → Minimap without radar: Auto / Original / Navigate; default **Auto** = Navigate in Enhanced / 3D graphics or on touch platforms, Original when Graphics is Original on desktop (live: switching graphics applies at once; `Settings::minimapNavigates()`, `Session::minimapNavigate()`); not part of the graphics presets; settings.ini `minimapWithoutRadar=auto|original|navigate` (+ `minimapRev=1`: a saved "original" from before the marker became Auto once), `--minimap-without-radar auto|original|navigate`) | What the radar box does while the radar is off (no outpost or power < 100 %, `World::radarActive`). **Original**: the 1998 behaviour — the house logo (Enhanced: "RADAR OFFLINE") fades in and clicks there do nothing. **Navigate** (like the PS1 version): the box stays **black with only the camera rectangle** — no terrain, buildings or units, nothing revealed — and a left click / drag (touch: tap / drag) moves the camera (Enhanced / 3D minimap, the classic sidebar's radar (black instead of the logo), the phone HUD radar, which stays shown). Radar **orders** stay radar-only: with units selected a left click (Original controls / attack-move) only moves the camera, a Modern right click does nothing (Original controls: right = deselect, as before), and the cursor stays the arrow (no radar-move ring). Camera / UI only: the simulation never sees it. `Session::minimapLive` / `radarOn`, `Minimap::rebuild(blank)`, `ClassicSidebar::navigateWithoutRadar`, `PhoneHud::Params::radarNavigate` |
| Rally point (not original; Options → Factory rally points, default On) | select one own factory (barracks, light/heavy factory, high-tech, WOR, starport) with no units selected, then **Original**: Alt+left click on the ground (plain left/right clicks keep their original meaning — right click still deselects); **Modern**: right click on the ground. The same click on the factory itself clears it. The selected factory shows a flag and a dashed line. Units leaving it (and frigate deliveries to that starport) drive there once out; harvesters only follow a point on spice (`src/game/rally.cpp`, orders + saved state) |

## Cheats
Not part of the original. Open with **Ctrl+Shift+C** during a game or the **Cheats** button of the
pause menu (both graphics modes); the Options row **Cheats: On/Off** (default On) removes both; the page uses the modern widgets in both graphics modes. Everything is a
queued order (`World::orderCheat*`, `src/game/cheats.cpp`) executed at the next tick, so it is
deterministic and saved; `World::cheatsUsed()` records that cheats were used (saved; for the score
screen later). The page acts on the side picked at the top (any side, AI and neutral included).

| Section | What it does |
|---|---|
| Money | +1000 … +100000, Zero, or an exact amount (credits = cash + stored spice; pending payouts dropped) |
| Tech level | 1..9 (9 also unlocks construction yards); the sidebar is rebuilt at once |
| Build list | per building/unit template: Default (original rules) / Allowed (listed regardless of prerequisites, tech, house) / Blocked. An allowed unit without a factory it can leave from is still built and arrives by carryall |
| Free delivery | any unit types in any counts, free: by starport frigate when the side has a starport (no stock/price/6-unit limit; 39 units per trip, one frigate at a time), otherwise by carryall to a free tile near the base. Flyers/worms appear directly |
| Reinforce | carryall reinforcements like the missions' Reinforcement events (same code path, `World::startReinforcement`): pick unit types/counts, **When** (Now, or in 5 s … 30 min of game time at the current game speed), **From edge** (nearest / north / east / south / west), then "Order - drop at the base" (a free tile near the side's base when they are due) or "Order - pick the drop point..." (left click on the map; Shift keeps the mode). 25 units per carryall, up to the side's 10 delivery slots (the rest follow). Pending reinforcements of all sides are listed with a countdown; "Cancel selected" removes one. Scheduled and saved in the world (`ScheduledReinforcement`, save version 5) |
| Spawn | unit (count per click) or building (optionally on concrete) for the chosen side: "Place on map", then left click spawns (Shift keeps the mode), right click / Esc stops. Units take the nearest free tiles; buildings need a free on-map footprint (adjacency and terrain ignored) |
| Toggles | reveal the map; instant build (production finishes in one tick, still paid) |

Layout: labels, values and switches are placed from measured text widths (one value text per toggle, the switch right-aligned); sections without a grid (Money, Tech level, Toggles) scroll when the window is too small.
Screenshots: `--menu-page pause-cheats[-money|-tech|-build|-deliver|-reinforce|-spawn|-spawn-buildings|-toggles]` (needs `--map`).

## What works (from the original code)
- All data formats: tilesets, sprites, UI graphics, maps, missions, Templates.bin and other rules
  tables, fonts, string tables, all audio (AUD + SOUND.RS).
- Mission setup in original order (concrete under buildings, initial states, object pool).
- Ground movement and the original pathfinder; infantry sub-cells and animation; crushing.
- Combat: targeting, weapons, bullets (homing/arcs/debris), explosions, warhead×armour damage,
  terrain damage, deaths, turrets.
- Economy: harvesting, refineries/silos, spice→credits, power, production queues with
  progressive payment, placement, sell/repair/primary, MCV deploy, carryall harvester delivery,
  the starport (fluctuating prices, stock, picks paid up front, PURCHASE -> the frigate flies in
  after starportFrigateDelay ticks, lands on the starport and unloads; FRIGATEIN countdown speech;
  refund when the starport is lost) and ornithopter air strikes (three ornithopters from the map
  edge nearest to the base, 12 shots each, then they leave). re/notes/starport.md
- Rendering per the original draw code (display list order, base/damaged frames, building
  animations, shadows, house colours, explosions/projectiles/flyers, terrain craters, sandworm sand
  spray particles + wormsign, repair icon), minimap, sidebar, HUD.
- Sound per the original sample manager (re/notes/audio.md): 5 effect channels with PlaySoundAt's
  pan/volume (audible off screen, quieter, never silent) and the quietest-replaced rule; one speech
  channel with the two-priority speech queue (mentat lines by house, unit voices, sidebar clicks,
  money ticks) and the per-sample repeat guards (UNDERATTACK / HARVATTACK 300 ticks, LOWPOWER /
  SILOSNEEDED / WORMSIGN 2000, FRIGATEINn); every simulation call site plus the UI ones (GUARDING,
  RETREAT, PRIMARY, CANTBUILD, GAMESAVED / GAMELOADED, menu "BUTTON" clicks). Music as the original
  picks it: options.aud on the main menu (other menu pages silent), the mission's track from
  campaign.uib (campaign: then random tracks of the house's list; skirmish: arakatak looped, or with *Skirmish music:
  Shuffle* - not original, the default, settings.ini `musicShuffle` - then random tracks of your house's list).
  `D2K_SOUND_LOG=1` logs every started sample.
- Shroud with the original edge pieces; mission events/triggers, messages, timer, win/lose.
- Computer AI (production, base building/rebuild, attack/protect/defend groups, starport purchases,
  palace weapons / air strikes) and skirmish setup.
- Save / load (our own format, `src/game/savegame.*`): a versioned binary snapshot ("D2KSAVE",
  version, metadata, world section, FNV-1a checksum) of the complete mutable World state — every
  field of units/buildings/bullets/explosions and their pools/free lists/links, cells (flags, spice,
  damage, shroud), sides (economy, queues, carryall pickups, deliveries, starport), AI state, mission
  events/conditions/timer, crates/blooms, particles, pending orders, RNG, pathfinder buffers — plus
  the session metadata (map, mission/skirmish setup, player side, camera). Loading rebuilds the
  static data from the game files and overwrites the state; a loaded game continues bit-identically
  (checked by save→load→continue round trips in `game_test` and `--simtest`). The mission message
  log on screen and the sounds of the current tick are not saved.

## Not done yet
- Original UI: the multiplayer score view (radar orb); strip and radar clicks act on press instead
  of release. Sound: no in-game music track picker, no MP taunts.
- Community missions: extended events not used by the shipped missions (IF/loops/expressions,
  most variable queries, template/memory edits, UI queries, building attack orders; per-type kill
  statistics), the NeutralBecomeHostile message; MissionNumber custom IG*MIS.UIL briefing pages; side names from PlayersFile (parsed, not shown);
  splash art / tactical-map images (docs/community-campaigns.md §6).
- Multiplayer. Cutscenes: no subtitles; PS1 music (song22.xa) not used.
- Emperor campaign: two prototype missions of nine; no territory map / picture-book briefing / score page for it yet
  (it runs on the community campaign pages), no Imperial advisor voice or radar logo, English text only; its files
  are not packed into the Android app yet.

## Graphics direction
Enhanced mode takes art packs (`docs/enhanced-graphics.md`): AI-upscaled sprites (e.g. Real-ESRGAN,
offline pipeline in `tools/`) or hand-made replacements, at any scale, with the built-in Scale2x look as
the fallback. Pipeline v2 (`tools/upscale_art_v2.py`, pack folder `upscaled-v2`: HAT for sprites/icons,
SwinIR-L for terrain, AI-upscaled alpha/house masks, spice-aware tile context; docs/art-pipeline.md) is the
better pack; v1 (`upscale_art.py`, `upscaled-sample`) stays for comparison. The modern effects layer (particles, lights, shake, smooth turning) is independent of the art.
