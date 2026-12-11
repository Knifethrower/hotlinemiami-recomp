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

# First run: compile the game from the player's Linux files for this device, with a progress screen
if [ ! -x "$GAMEDIR/bin/hotline" ]; then
  bash "$GAMEDIR/tools/setup" "$GAMEDIR" "$controlfolder/7zzs.${DEVICE_ARCH}" > /dev/null 2>&1 &
  SETUP=$!
  nice -n 10 "$GAMEDIR/tools/hmsplash" "$GAMEDIR/gamedata" "$GAMEDIR/setup_log.txt" $SETUP
  wait $SETUP || { pm_finish; exit 1; }
fi

> "$GAMEDIR/log.txt" && exec > >(tee "$GAMEDIR/log.txt") 2>&1

export XDG_DATA_HOME="$GAMEDIR/conf"
export HOME="$GAMEDIR/conf"
mkdir -p "$XDG_DATA_HOME/HotlineMiami"
export HM_GAME="$GAMEDIR/gamedata/Hotline"
export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"

# No right stick: the player aims where they walk (d-pad or stick); hold L1 to keep the aim (strafe)
[ "${ANALOG_STICKS:-2}" -lt 2 ] && export HM_AIM_MOVE=1

# The game only reads a pad named in hotline.cfg (its original launcher wrote this file)
CFG="$XDG_DATA_HOME/HotlineMiami/hotline.cfg"
[ -f "$CFG" ] || printf '4\r\nwidth=%s\r\nheight=%s\r\nwindowed=0\r\nlanguage=0\r\nalienware=0\r\nrumble=1\r\nvsync=1\r\ntriggerswap=0\r\njoystick=0' \
  "$DISPLAY_WIDTH" "$DISPLAY_HEIGHT" > "$CFG"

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
