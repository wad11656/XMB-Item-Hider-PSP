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
1\. Download & Extract the `.zip` from [the latest Release](https://github.com/wad11656/XMB-Item-Hider-PSP/releases/latest).<br>

2\. Copy the `xmbih` folder to `<MemoryStick>:/SEPLUGINS` _(non-PSP Go)_ or `<InternalStorage>:/SEPLUGINS` _(PSP Go)_.<br>

&nbsp;&nbsp;&nbsp;&nbsp;3a\. **ARK CFW:** Add `vsh, ms0:/SEPLUGINS/xmbih/xmbih.prx, on` _(non-PSP Go)_ or `vsh, ef0:/SEPLUGINS/xmbih/xmbih.prx, on` _(PSP Go)_ to your `<StorageDevice>:/SEPLUGINS/PLUGINS.txt`.<br>

&nbsp;&nbsp;&nbsp;&nbsp;3b\. **Non-ARK CFW:** Add `ms0:/SEPLUGINS/xmbih/xmbih.prx 1` _(non-PSP Go)_ or `ef0:/SEPLUGINS/xmbih/xmbih.prx 1` _(PSP Go)_ to your `<StorageDevice>:/SEPLUGINS/VSH.txt`.<br>

4\. **If using Categories Lite:** Replace your `category_lite.prx` with the one bundled in the `.zip`.

5\. Restart the PSP/XMB and open the [on-screen settings menu](#on-screen-settings-menu) to edit the XMB layout configured in the `xmbih.ini` — or edit that file directly using a text editor.<br>

## On-Screen Settings Menu

Hold **`L` + `R` + `START`** on the XMB for ~1 second to change your settings. (You can change this button combo under `[Global]` in the `xmbih.ini`.)

#### <ins>Translations:</ins>
The menu follows the PSP's system language (`System Settings` > `Language`). Translations are `.txt` files that the plugin can find in any of the following 4 locations:

  1. Inside a `translations` folder next to `xmbih.prx`
  2. Directly next to `xmbih.prx`
  3. `<StorageDevice>:/seplugins/translations/`
  4. `<StorageDevice>:/seplugins/`

English is built into the plugin, so translation files can be omitted from plugin installation if not needed.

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
- You can't completely hide the `Extras` category with `HIDE_ALL_EXTRAS = 2` in `xmbih.ini` — only its items (i.e. `HIDE_ALL_EXTRAS = 1`).
  - Safely hide the `Extras` category by changing your `Custom Firmware Settings` > `VSH Region` to one of the following:
<br>`Latin America` `Hong Kong` `Taiwan` `Russia` `China` `Debug I`
- You can cosmetically hide the `Settings` category with `HIDE_ALL_SETTINGS = 2`, but it will still be navigable on the XMB—just invisible.
- Hiding `System Settings` with `SYSTEM = 1` or `HIDE_ALL_SETTINGS = 1` or `2` renders ARK menu items unresponsive.
- When certain combinations of XMB categories are hidden, static UMD preview icons are blank.
- `Game Categories Lite` looks for `xmbih.ini` only in the root of `/SEPLUGINS`. If your `xmbih.ini` lives next to `xmbih.prx` in a subfolder and you hide categories left of `Game`, keep a copy in `/SEPLUGINS` (or move it there — `XMB Item Hider` falls back to it).
