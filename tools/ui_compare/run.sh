#!/bin/sh
# run.sh HOST STEPS-FILE [MODES] [THEMES]: shoot.sh on the Linux host HOST (an ssh destination with
# this repo, built, at $REMOTE_REPO, default ~/unreal-rdp-client), fetch the shots, compare each pair.
# A mode's old shots are deleted when it is shot again: shoot both modes to compare.
# SSH_OPTS: extra ssh/scp options (a key, ...).
HOST=$1; STEPS=$(cat "$2") || exit 1
cd "$(dirname "$0")"
MODES=${3:-web native}; THEMES=${4:-light dark}
R=${REMOTE_REPO:-unreal-rdp-client}; T=$R/tools/ui_compare
COPYFILE_DISABLE=1 tar --no-xattrs -cf - shoot.sh profiles.json | ssh $SSH_OPTS "$HOST" "mkdir -p $T && cd $T && tar xf -"
mkdir -p shots
for m in $MODES; do
  ssh $SSH_OPTS "$HOST" "rm -f $T/shots/$m-*.png"; rm -f shots/$m-*.png
  for t in $THEMES; do
    ssh $SSH_OPTS "$HOST" "ARGS='${ARGS:-}' TITLE='${TITLE:-Remote desktops}' sh $T/shoot.sh $m $t '$STEPS'"
  done
  scp -q $SSH_OPTS "$HOST:$T/shots/$m-*.png" shots/
done
for f in shots/web-*.png; do n=${f#shots/web-}; n=${n%.png}; [ -f "shots/native-$n.png" ] && python3 compare.py "$n"; done
