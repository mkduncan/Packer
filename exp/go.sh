#!/bin/bash
# go.sh [feat] [exp "message"]: pushes the work branch and, or, the experiment branch with the repository's script. Run in the background through one.sh from the clone.
E=C:/Users/Mike/Desktop/MKDuncan_Portfolio_Website/agent-prompts/work/packer
P="pwsh -NoProfile -NonInteractive -File scripts/check-and-push.ps1"
if [ "$1" = feat ]; then shift; $P ${BASE:+-BaseRef $BASE} > $E/push.log 2>&1 || { echo "feat: NOT PUSHED"; grep -iE "error|failed" $E/push.log | head -20; exit 1; }; echo "feat pushed: $(git rev-parse HEAD)"; fi
if [ "$1" = exp ]; then
  B=$(git rev-parse --abbrev-ref HEAD); bash $E/exp/push.sh "$2" || exit 1
  git checkout -q exp/0.10.0; $P -BaseRef "$B" > $E/push-exp.log 2>&1; r=$?; git checkout -q "$B"
  [ $r = 0 ] && echo "exp pushed: $(git rev-parse exp/0.10.0)" || { echo "exp: NOT PUSHED"; grep -iE "error|failed|throw|refus" $E/push-exp.log | head; exit 1; }
fi
