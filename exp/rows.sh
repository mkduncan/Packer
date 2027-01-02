#!/bin/bash
# rows.sh <run>: the result lines of the finished measure jobs of a run
for l in $(gh run view $1 --repo mkduncan/Packer --json jobs --jq '.jobs[]|select(.name|startswith("measure"))|select(.status=="completed")|[.name[8:],.databaseId]|@csv' 2>/dev/null | tr -d '"'); do
  echo "== ${l%,*}"; gh api --allow-escape-sequences repos/mkduncan/Packer/actions/jobs/${l#*,}/logs 2>/dev/null | grep -E "ROW|NOT |Model name: |OUT " | cut -c30-
done
