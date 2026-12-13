#!/bin/bash

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}

if [ -d "/opt/system/Tools/PortMaster/" ]; then
  controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then
  controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
else
  controlfolder="/roms/ports/PortMaster"
fi

source $controlfolder/control.txt
[ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR=/$directory/ports/hotlinemiami
cd $GAMEDIR

export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
CFG="$GAMEDIR/conf/HotlineMiami/hotline.cfg"
PICK="$GAMEDIR/conf/language.pick"

# First run: compile the game from the player's Linux files for this device, with a progress screen that ends
# with a language choice (the game reads its language only from hotline.cfg)
if [ ! -x "$GAMEDIR/bin/hotline" ]; then
  mkdir -p "$GAMEDIR/conf/HotlineMiami"
  CUR=$(grep -a -o 'language=[0-9]*' "$CFG" 2>/dev/null | cut -d= -f2)
  [ -f "$GAMEDIR/conf/korean" ] && CUR=8
  bash "$GAMEDIR/tools/setup" "$GAMEDIR" "$controlfolder/7zzs.${DEVICE_ARCH}" > /dev/null 2>&1 &
  SETUP=$!
  nice -n 10 "$GAMEDIR/tools/hmsplash" "$GAMEDIR/gamedata" "$GAMEDIR/setup_log.txt" $SETUP "$PICK" "${CUR:-0}"
  wait $SETUP || { pm_finish; exit 1; }
fi

> "$GAMEDIR/log.txt" && exec > >(tee "$GAMEDIR/log.txt") 2>&1

export XDG_DATA_HOME="$GAMEDIR/conf"
export HOME="$GAMEDIR/conf"
mkdir -p "$XDG_DATA_HOME/HotlineMiami"
export HM_GAME="$GAMEDIR/gamedata/Hotline"

# No right stick: the player aims where they walk (d-pad or stick); hold L1 to keep the aim (strafe)
[ "${ANALOG_STICKS:-2}" -lt 2 ] && export HM_AIM_MOVE=1

# The game only reads a pad named in hotline.cfg (its original launcher wrote this file)
LANGNO=$(cat "$PICK" 2>/dev/null | tr -dc 0-9); rm -f "$PICK"
# 8 = Korean: the fan patch's text sits in the English slot (language=0); conf/korean marks the choice
case "$LANGNO" in 8) touch "$GAMEDIR/conf/korean"; LANGNO=0 ;; ?*) rm -f "$GAMEDIR/conf/korean" ;; esac
# Korean: the fan patch's font + text entries (gamedata/ko.wad, made once from the player's wad with tools/ko.xdelta)
# are served by the runtime in place of the wad's own
if [ -f "$GAMEDIR/conf/korean" ] && [ ! -f "$GAMEDIR/gamedata/ko.wad" ]; then
  "$controlfolder/xdelta3" -d -s "$GAMEDIR/gamedata/HotlineMiami_GL.wad" "$GAMEDIR/tools/ko.xdelta" "$GAMEDIR/gamedata/ko.wad.tmp" \
    && mv "$GAMEDIR/gamedata/ko.wad.tmp" "$GAMEDIR/gamedata/ko.wad" || { rm -f "$GAMEDIR/gamedata/ko.wad.tmp"; echo "Korean patch failed: English"; }
fi
[ -f "$GAMEDIR/conf/korean" ] && [ -f "$GAMEDIR/gamedata/ko.wad" ] && export HM_WAD_OVERLAY="$GAMEDIR/gamedata/ko.wad"
[ -f "$CFG" ] || printf '4\r\nwidth=%s\r\nheight=%s\r\nwindowed=0\r\nlanguage=%s\r\nalienware=0\r\nrumble=1\r\nvsync=1\r\ntriggerswap=0\r\njoystick=0' \
  "$DISPLAY_WIDTH" "$DISPLAY_HEIGHT" "${LANGNO:-0}" > "$CFG"
[ -n "$LANGNO" ] && sed -i "s/language=[0-9]*/language=$LANGNO/" "$CFG"

# TrimUI Smart Pro / Brick: the rumble motor is a GPIO
case "$(cat /boot/boot/knulli.board 2>/dev/null)" in
  trimui-smart-pro|trimui-brick)
    [ -d /sys/class/gpio/gpio227 ] || { echo 227 > /sys/class/gpio/export; echo -n out > /sys/class/gpio/gpio227/direction; }
    export HM_RUMBLE_GPIO=/sys/class/gpio/gpio227/value ;;
esac

$GPTOKEYB2 "hotline" &
pm_platform_helper "$GAMEDIR/bin/hotline"
cd "$GAMEDIR/gamedata"
"$GAMEDIR/bin/hotline"

pm_finish
