#!/bin/sh
# shoot.sh MODE THEME [STEPS]: urdpc's manager (MODE web: the WebKitGTK page, native: the drawn
# window) on a private Xvfb, the window captured after each step into shots/MODE-THEME-STEP.png.
# STEPS: name=xdotool-args;... ($W is the window; clicks in window coordinates).
# Runs on a Linux host with Xvfb, xdotool, xwd and ImageMagick; kills only its own PIDs.
# Env: ARGS (urdpc's arguments, e.g. a server for the login form), TITLE (the window's title),
# SETTLE (seconds before the first shot), URDPC (the binary, default build/urdpc).
MODE=$1; TH=$2; STEPS=${3:-}
D=$(cd "$(dirname "$0")" && pwd)
U=${URDPC:-$D/../../build/urdpc}
mkdir -p "$D/shots" "$D/cfg-$MODE-$TH"; cp "$D/profiles.json" "$D/cfg-$MODE-$TH/profiles.json"
N=; for n in 80 81 82 83 84 85 86 87 88 89; do [ -e /tmp/.X11-unix/X$n ] || [ -e /tmp/.X$n-lock ] || { N=$n; break; }; done
[ -n "$N" ] || { echo "no free display"; exit 1; }
timeout 120 Xvfb :$N -screen 0 1280x1024x24 -nolisten tcp >/dev/null 2>&1 &
XP=$!
for i in $(seq 40); do [ -e /tmp/.X11-unix/X$N ] && break; sleep 0.25; done
G=Adwaita; [ "$TH" = dark ] && G=Adwaita:dark
E="env -u WAYLAND_DISPLAY DISPLAY=:$N GDK_BACKEND=x11 NO_AT_BRIDGE=1 GTK_THEME=$G URDPC_AB_THEME=$TH URDPC_CONFIG_DIR=$D/cfg-$MODE-$TH"
[ "$MODE" = web ] && E="$E URDPC_NO_NATIVE_DIALOGS=1"
$E timeout 100 "$U" ${ARGS:-} > "$D/shots/$MODE-$TH.log" 2>&1 &
UP=$!
# visible and the exact title: a hidden window of the same name cannot be captured
W=; for i in $(seq 60); do W=$(DISPLAY=:$N xdotool search --onlyvisible --name "^${TITLE:-Remote desktops}$" 2>/dev/null | head -1); [ -n "$W" ] && break; sleep 0.25; done
[ -n "$W" ] || { echo "no window"; tail -3 "$D/shots/$MODE-$TH.log"; kill $UP $XP; exit 1; }
sleep ${SETTLE:-3}
shot() {
  OIFS=$IFS; IFS=' 
'
  eval $(DISPLAY=:$N xdotool getwindowgeometry --shell $W)
  WX=$X; WY=$Y; F=$D/shots/$MODE-$TH-$1.png
  DISPLAY=:$N xwd -silent -id $W | convert xwd:- "$F"
  # Xvfb's root image leaves popups (a select's list is its own window) black: each other
  # mapped window is composited from its own image
  for p in $(DISPLAY=:$N xwininfo -root -children | awk '/^ +0x/{print $1}'); do
    [ $((p)) -eq $((W)) ] && continue
    DISPLAY=:$N xwininfo -id $p | grep -q IsViewable || continue
    eval $(DISPLAY=:$N xdotool getwindowgeometry --shell $p)
    [ $WIDTH -gt 20 ] || continue
    DISPLAY=:$N xwd -silent -id $p | convert "$F" xwd:- -geometry +$((X-WX))+$((Y-WY)) -composite "$F"
  done
  IFS=$OIFS
}
shot start
IFS=';'; for s in $STEPS; do
  name=${s%%=*}; args=${s#*=}
  IFS=' '; eval "DISPLAY=:$N xdotool $args"; IFS=';'
  sleep 1.2; shot "$name"
done
kill $UP 2>/dev/null; sleep 0.5; kill $XP 2>/dev/null; wait 2>/dev/null
rm -rf "$D/cfg-$MODE-$TH"
