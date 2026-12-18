#!/bin/bash
# Lite Browser - PortMaster-style launcher for BananaOS (Anbernic RG DS / RG DS Plus), also runs on desktop Linux.
# Put this file in roms/ports/ next to the litebrowser/ folder. Everything it prints goes to litebrowser/log.txt.
#
# The two-panel setup is copied from Fmvoice.sh (FV_VIDEO=panels): on BananaOS one 2048x768 window over both
# panels via SDL_VIDEODRIVER=evdev + SDL_BANANA_PANELS=side. Top screen = page, bottom (touch) screen = keyboard.
#
# Knobs (environment):
#   BR_VIDEO=panels|auto   default panels on BananaOS, auto elsewhere
#   BR_PANELS=side|stack   SDL_BANANA_PANELS value (default side)
#   BR_SWAP=1              swap which panel shows the page (use if page and keyboard come out on the wrong screens)
#   BR_LAYOUT=side|stack   how the app splits the window (default: from the window shape)
#   BR_SWAP_AB=1           swap A/B buttons        BR_IMAGES=0   don't download images (faster)
#   BR_INSECURE=1          skip TLS certificate checks (only if the device clock is wrong and you accept the risk)
#   BR_HOME=<url>          start page (default: built-in home page with bookmarks)
#   BR_TOUCH=1|2|3         start in touch-browse / wide / book mode (default: normal)
#   BR_UA="..."            User-Agent string (default: a Firefox-like string + LiteBrowser)
#   BR_COOKIES=0           don't keep cookies / logins (default: saved in litebrowser/cookies.txt)
#   BR_UPLOAD_DIR=<dir>    where the file-upload picker starts (default: the browser folder)
#   BR_DEBUG=1             log input events and links

HERE="$(cd "$(dirname "$0")" && pwd)"
GAMEDIR="$HERE/litebrowser"
cd "$GAMEDIR" || exit 1
> "$GAMEDIR/log.txt" && exec > >(tee "$GAMEDIR/log.txt") 2>&1
echo "== Lite Browser launcher $(date) =="

BANANA=0
if [ -f /usr/libexec/banana/one-panel ] || grep -qis banana /etc/os-release 2>/dev/null; then BANANA=1; fi
ROCKNIX=0
if grep -qis rocknix /etc/os-release 2>/dev/null; then ROCKNIX=1; fi
echo "BananaOS: $BANANA   Rocknix: $ROCKNIX   machine: $(uname -m)   clock: $(date +%Y-%m-%d)"
for s in /sys/class/drm/card*-*/status; do [ -f "$s" ] && echo "drm $(basename "$(dirname "$s")"): $(cat "$s")"; done

# --- PortMaster (optional: only used for its pad mapping and pm_finish) ---
XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}
controlfolder=""
for d in /opt/system/Tools/PortMaster /opt/tools/PortMaster "$XDG_DATA_HOME/PortMaster" \
         "$HERE/PortMaster" /data/roms/ports/PortMaster /roms/ports/PortMaster \
         /storage/roms/ports/PortMaster /userdata/roms/ports/PortMaster; do
  [ -f "$d/control.txt" ] && { controlfolder="$d"; break; }
done
if [ -n "$controlfolder" ]; then
  echo "PortMaster: $controlfolder"
  source "$controlfolder/control.txt"
  [ -f "$controlfolder/mod_${CFW_NAME}.txt" ] && source "$controlfolder/mod_${CFW_NAME}.txt"
  type get_controls >/dev/null 2>&1 && get_controls
else
  echo "PortMaster: not found (fine, running standalone)"
fi

# --- controller mapping (same search as Fmvoice.sh) ---
for f in "$GAMEDIR/gamecontrollerdb.txt" "$HERE/gba-ds/gamecontrollerdb.txt" \
         "$HERE/super-metroid-ds/gamecontrollerdb.txt" "$HERE/fmvoice/gamecontrollerdb.txt" \
         "${controlfolder:+$controlfolder/gamecontrollerdb.txt}"; do
  [ -n "$f" ] && [ -f "$f" ] && { export BR_GCDB="$f"; break; }
done
echo "controller db: ${BR_GCDB:-none found}"
if [ -n "$sdl_controllerconfig" ] && [ "${#sdl_controllerconfig}" -lt 4096 ]; then
  export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
fi

# --- libraries: use the device's libcurl if it has one, else the bundled copy ---
export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}$GAMEDIR/libs.aarch64"

# --- video ---
if [ "$BANANA" = 1 ]; then BR_VIDEO=${BR_VIDEO:-panels}; else BR_VIDEO=${BR_VIDEO:-auto}; fi
if [ -n "$BR_RENDER" ]; then export SDL_RENDER_DRIVER="$BR_RENDER"
elif [ "$BANANA" = 1 ]; then export SDL_RENDER_DRIVER=software; fi

BR_ARGS=""
case "$BR_VIDEO" in
  panels) if [ "$BANANA" = 1 ]; then
            # CRITICAL (see Fmvoice.sh): evdev, not dummy and not unset. evdev reuses the dummy framebuffer that
            # honours SDL_BANANA_PANELS and enables SDL's evdev input scan. Unset -> kmsdrm ignores the panels.
            export SDL_VIDEODRIVER=evdev
            export SDL_BANANA_PANELS="${BR_PANELS:-side}"
            BR_ARGS="--native"
          else echo "BR_VIDEO=panels only works on BananaOS, using auto"; BR_ARGS="--fullscreen"; fi ;;
  *)      BR_ARGS="--fullscreen" ;;
esac
[ "${BR_FULLSCREEN:-1}" = 0 ] && BR_ARGS="${BR_ARGS/--fullscreen/}"
echo "video mode: $BR_VIDEO args: $BR_ARGS SDL_BANANA_PANELS=${SDL_BANANA_PANELS:-} SDL_VIDEODRIVER=${SDL_VIDEODRIVER:-unset} SDL_RENDER_DRIVER=${SDL_RENDER_DRIVER:-}"

# --- panels on BananaOS: make sure the bottom backlight is ON (dual-screen path of Fmvoice.sh) ---
if [ "$BANANA" = 1 ] && [ -f /usr/libexec/banana/one-panel ]; then
  . /usr/libexec/banana/one-panel
  one_panel_dark top     # locate the bottom backlight...
  one_panel_restore      # ...and immediately turn it back on (no trap!)
fi

# --- run ---
if [ ! -f ./litebrowser ]; then echo "litebrowser binary missing in $GAMEDIR"; exit 1; fi
${ESUDO:-} chmod +x ./litebrowser 2>/dev/null
./litebrowser $BR_ARGS "$@"
rc=$?
echo "litebrowser exited with $rc"
[ -n "$controlfolder" ] && type pm_finish >/dev/null 2>&1 && pm_finish
exit $rc
