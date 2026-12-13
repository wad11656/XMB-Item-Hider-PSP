# XMB Item Hider PSP

<i>Continuation of Frostegater's project: <a href="https://www.gamebrew.org/wiki/XMB_Item_Hider_PSP" target="_blank">https://www.gamebrew.org/wiki/XMB_Item_Hider_PSP</a></i>

XMB Item Hider (aka XrossMediaBar™ Item Hider) plugin for PSP. Upgraded to include option to _completely_ hide XMB categories (not just the menu items _within_ categories). One of the biggest appeals is the ability to hide the largely unused `Network` and `PlayStation®Network` (PSN) categories.

Tested on:
- ARK-4
- ARK-5
- Epinephrine (Adrenaline) 7 & 8
- PRO
- LME

## Installation:
1\. Download & Extract the `.zip` from [the latest Release](https://github.com/wad11656/XMB-Item-Hider-PSP/releases/latest)<br>

2\. Move the included `xmbih.prx`, `xmbih.ini` and `translations` folder (the `.txt` files from this repo's `lang` folder) to `<MemoryStick>:/SEPLUGINS` _(non-PSP Go)_ or `<InternalStorage>:/SEPLUGINS` _(PSP Go)_.<br>
&nbsp;&nbsp;&nbsp;&nbsp;_The plugin reads `xmbih.ini` from the folder `xmbih.prx` was loaded from first, then falls back to the root of `/SEPLUGINS` on the same device, so `xmbih.prx` can live in a subfolder (e.g. `/SEPLUGINS/xmbih/`) while `xmbih.ini` stays in `/SEPLUGINS`._<br>

&nbsp;&nbsp;&nbsp;&nbsp;3a\. **ARK CFW:** Add `vsh, ms0:/SEPLUGINS/xmbih.prx, on` _(non-PSP Go)_ or `vsh, ef0:/SEPLUGINS/xmbih.prx, on` _(PSP Go)_ to your `<StorageDevice>:/SEPLUGINS/PLUGINS.txt`.<br>

&nbsp;&nbsp;&nbsp;&nbsp;3b\. **Non-ARK CFW:** Add `ms0:/SEPLUGINS/xmbih.prx 1` _(non-PSP Go)_ or `ef0:/SEPLUGINS/xmbih.prx 1` _(PSP Go)_ to your `<StorageDevice>:/SEPLUGINS/VSH.txt`.<br>

4\. **If using Categories Lite:** Replace your `category_lite.prx` with the one bundled in the `.zip`.

5\. Open `xmbih.ini` in a text editor and hide menu items by entering a `1` value, and completely hide Global XMB categories with a `2` value — or use the [on-screen settings menu](#on-screen-settings-menu) instead.<br>

6\. Boot your PSP/Reset the VSH (XMB).

## On-Screen Settings Menu

Hold **`L` + `R` + `START`** on the XMB for about a second to edit `xmbih.ini` without a PC. If that clashes with another plugin, change the combo and hold time under `[Global]` in `xmbih.ini` (`MENU_COMBO = L+R+START`, `MENU_HOLD_MS = 1000`; button names: `L R START SELECT UP DOWN LEFT RIGHT TRIANGLE CIRCLE CROSS SQUARE`). Once all but one of the combo buttons are held, the combo buttons are hidden from the XMB until released.

| Button | Action |
| --- | --- |
| `L` / `R` | Previous / next section (`Global`, `Settings`, `Extras`, `Photo`, `Music`, `Video`, `Game`, `Network`, `PlayStation®Network`) |
| `↑` / `↓` | Select an option |
| `←` / `→` (or the confirm button) | Change it: `Show` / `Hide`, `Show` / `Hide Items` / `Hide Category`, `Off` / `On` |
| `START` | Save `xmbih.ini` and close |
| Back button (`○`, or `✕` on Japanese consoles) | Close without saving |

If anything changed, the menu then asks whether to **restart the XMB now** so the changes take effect (or later, on your next VSH reset).

- The menu works even with `USE_PLUGIN = 0`, so the plugin can be switched back on from the XMB.
- It writes to the `xmbih.ini` shown at the bottom of the menu, changing only the lines you changed (comments and formatting are kept). If no `xmbih.ini` exists, one is created next to `xmbih.prx`.

#### <ins>Translations:</ins>
The menu follows the PSP's system language (`System Settings` > `Language`). Translations are plain text files, one string per line, kept in this repo's `lang` folder and installed in a `translations` folder on the PSP: `xmbih_<code>.txt` for `ja`, `en`, `fr`, `es`, `de`, `it`, `nl`, `pt`, `ru`, `ko`, `ch1` (Traditional Chinese), `ch2` (Simplified Chinese), the same codes as Game Categories Lite.

The plugin reads the file for the current language when the menu opens, from the first of these folders that has it:
  1. A `translations` folder next to `xmbih.prx`
  2. Directly next to `xmbih.prx`
  3. `<StorageDevice>:/seplugins/translations/`
  4. `<StorageDevice>:/seplugins/`

English is also built into the plugin, so the menu still works (in English) if the `translations` folder is missing. To fix a translation, edit its `.txt` file (UTF-8) on the Memory Stick; no rebuild needed.

The menu draws its text with the PSP's own fonts from `flash0:/font` (the XMB's typeface, including Japanese, Korean and Chinese), decoding just the characters it needs while it is open, so no font files ship with the plugin. A small [GNU Unifont](https://unifoundry.com/unifont/) subset (Latin, Cyrillic) built into the plugin covers anything those fonts lack.

## Bonus Features

#### <ins>Start XMB on Memory Stick:</ins>
Set `START_AT_MEMORY_STICK = 1` under `[Global]` in the `xmbih.ini` to make the XMB boot with the cursor on `Game` > `Memory Stick` instead of `Saved Data Utility` / `Game Sharing`.
<br><img width="480" height="272" alt="Image" src="https://github.com/user-attachments/assets/e25a053c-27b9-4be3-a5ac-837bf6f07c43" />

 - This setting **force-hides the UMD `PSP™ Update` item** (the equivalent of setting `UMD_UPDATE = 1` in `xmbih.ini`) to prevent crashes.
#### <ins>Relocate ARK's "Extras" items:</ins>
On ARK CFW, the `Extras` category holds three injected items: `Custom Firmware Settings`, `Plugins Manager`, and `Custom Launcher`. Using flags under `[Global]` in `xmbih.ini`, you can relocate these items:

- **`MOVE_ARK_EXTRAS = 1`**:
  - Moves `Custom Launcher` → `Game`
  - Moves  `Custom Firmware Settings` & `Plugins Manager` → `Settings` (with updated icons)!
  <img width="480" height="272" alt="Image" src="https://github.com/user-attachments/assets/1438e70e-cdcd-49c9-bf82-8bb1e8e2e983" />

## Known Bugs/Limitations:
- You must use the below custom build of `Game Categories Lite` to retain `Game Categories Lite` functionality when XMB categories left of `Game` are hidden through `XMB Item Hider`: 
  - <a href="https://github.com/wad11656/game-categories-lite/releases/latest" target="_blank">@wad11656/game-categories-lite</a> (bundled with the <a href="https://github.com/wad11656/XMB-Item-Hider-PSP/releases/latest" target="_blank">latest Release</a>)
- You can't completely hide the `Settings` or `Extras` categories with `HIDE_ALL_... = 2` in `xmbih.ini` — only their contents (i.e. `HIDE_ALL_... = 1`).
  - Safely hide the `Extras` category by changing your `Custom Firmware Settings` > `VSH Region` to one of the following:
<br>`Latin America` `Hong Kong` `Taiwan` `Russia` `China` `Debug I`
- Hiding `System Settings` with `SYSTEM = 1` or `HIDE_ALL_SETTINGS = 1` renders ARK menu items unresponsive.
- When certain combinations of XMB categories are hidden, static UMD preview icons are blank.
- `Game Categories Lite` looks for `xmbih.ini` only in the root of `/SEPLUGINS`. If your `xmbih.ini` lives next to `xmbih.prx` in a subfolder and you hide categories left of `Game`, keep a copy in `/SEPLUGINS` (or move it there — `XMB Item Hider` falls back to it).
