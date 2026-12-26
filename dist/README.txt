OPWSUpscale - an upscaler for ONE PIECE WORLD SEEKER, through OptiScaler
===========================================================================

Replaces the game's TAA with the upscaler OptiScaler runs (DLSS, FSR 3.1, FSR 4,
XeSS...), as anti-aliasing at full resolution or with upscaling for more FPS.
Also: GPU queue, CPU savings and an on-screen hotkey panel.
Full documentation: https://github.com/h3xoff/OPWSUpscale

IMPORTANT: OptiScaler is NOT included. You download, install and configure it
yourself (https://github.com/optiscaler/OptiScaler). Without it the upscaler
stays off; the rest of the mod still works.

Install (close the game first)
------------------------------
1. Install OPWSFix (https://github.com/h3xoff/OPWSFix): it brings the
   Ultimate ASI Loader (winmm.dll) this mod needs.
2. Keep this package in a folder of its own, NOT in the game folder, scripts\
   or plugins\. The recommended place is a subfolder of the game folder.
   Double-click install.cmd: that works when this package folder is inside
   the game folder (directly or one folder below it), or when the game is in
   the default Steam library.
   Otherwise open a command prompt in this package folder and run:
       install.cmd "<game folder>"
   <game folder> is the folder that contains OPWS.exe. It copies
   OPWSUpscale.asi and OPWSUpscale.ini into <game folder>\scripts\. On an
   update your ini is kept and the new one is put next to it as
   OPWSUpscale.ini.new.
3. Install OptiScaler: extract all its files into the game folder, next to
   OPWS.exe, and rename OptiScaler.dll to dxgi.dll (or run its setup script
   and choose dxgi.dll; never winmm.dll). Pick the upscaler with Dx11Upscaler
   in OptiScaler.ini, or later in its in-game menu (Insert). Also set
   Dxgi=false in the [Spoofing] section of OptiScaler.ini (recommended):
   with OptiScaler's GPU spoofing on, the game sees another GPU vendor and
   may render differently from the tested setup. See the full README for the
   values and the other recommended OptiScaler settings.
4. In the game's options, keep anti-aliasing on TAA. The upscaler turns on
   about 3 s after the game starts.

Hotkeys
-------
F10     upscaler on/off (the upscaler or the game's TAA)
F11     next mode: Native AA, Quality, Balanced, Performance, Ultra Performance
Home    show/hide the hotkey panel
Insert  OptiScaler's menu (an OptiScaler key: shows and changes the upscaler)

What you choose with F10 and F11 is saved to StartOn and Mode in
OPWSUpscale.ini, so the game starts the way you left it. [Upscaler]
SaveState=0 turns that off.

Settings: <game folder>\scripts\OPWSUpscale.ini (every key is documented there)
Log:      <game folder>\scripts\OPWSUpscale.log

Uninstall
---------
Double-click uninstall.cmd (same cases as install.cmd) or run, from a command
prompt in this package folder: uninstall.cmd "<game folder>". It removes
OPWSUpscale.asi and its log and keeps your OPWSUpscale.ini. OPWSFix and
OptiScaler are not touched.

Licence: MIT (LICENSE). Third-party material: THIRD_PARTY.md.
OptiScaler (GPL-3.0) is a separate project, not distributed with this mod.
This is an unofficial mod, not affiliated with or endorsed by the game's rights
holders.
