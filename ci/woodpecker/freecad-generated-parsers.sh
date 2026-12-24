#!/bin/sh
# Regenerate the expression and quantity parsers and compare them with the
# committed files. check-generated-parsers.sh refuses any other tool version, so
# the packages are pinned to the upstream version. The Ubuntu revision is left
# open: the archive keeps only the newest one.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
# shellcheck disable=SC1091
. "$script_dir/apt-update.sh"
apt_update
DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
  "flex=2.6.4-*" "bison=2:3.8.2+dfsg-*" >/dev/null

sh "$script_dir/check-generated-parsers.sh"
python3 -B -m unittest discover -s "$script_dir" -p test_check_generated_parsers.py -v
