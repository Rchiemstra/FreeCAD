# SPDX-License-Identifier: LGPL-2.1-or-later
"""Generate .woodpecker/ci-dell.yml from .woodpecker/ci.yml.

    python3 ci/woodpecker/gen-ci-dell.py          # rewrite ci-dell.yml
    python3 ci/woodpecker/gen-ci-dell.py --check  # exit 1 if it is stale

Pull requests from cez/* branches (the Cezar workflow) must build on the Dell
B6G9WM3 agent, not on the ThinkCentre NVMe agent. Woodpecker picks an agent by
workflow labels only, and one workflow file has one fixed set of labels, so
the routing needs two workflows with the same steps:
  * ci.yml skips cez/* pull requests (evaluate: !startsWith "cez/");
  * ci-dell.yml runs only for them and adds the label host=b6g9wm3, which
    only the Dell agent has.
ci-dell.yml is a text copy of ci.yml with exactly those changes, so comments,
anchors and image keys stay identical. Edit ci.yml, then run this script.
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / ".woodpecker/ci.yml"
TARGET = ROOT / ".woodpecker/ci-dell.yml"
DELL_LABEL = "host: b6g9wm3"
NOT_CEZ = '!(CI_COMMIT_SOURCE_BRANCH startsWith "cez/")'
CEZ = 'CI_COMMIT_SOURCE_BRANCH startsWith "cez/"'

BANNER = f"""\
# =============================================================================
# GENERATED FILE -- DO NOT EDIT. Edit .woodpecker/ci.yml, then run:
#   python3 ci/woodpecker/gen-ci-dell.py
# =============================================================================
# The same Linux pipeline as ci.yml, but ONLY for pull requests from cez/*
# branches (the Cezar workflow), and only on the Dell B6G9WM3 agent: the
# label `{DELL_LABEL}` matches no other agent. ci.yml skips those pull
# requests. No manual or tag runs here. Statuses report as
# ci/woodpecker/<event>/ci-dell.
# =============================================================================

"""


def replace_once(text, old, new):
    count = text.count(old)
    if count != 1:
        raise SystemExit(f"gen-ci-dell: expected exactly one {old!r} in {SOURCE.name}, found {count}")
    return text.replace(old, new)


def render(source_text):
    text = replace_once(source_text, "when:\n  - event: [manual, tag]\n", "when:\n")
    if text.count(NOT_CEZ) != 2:
        raise SystemExit(f"gen-ci-dell: expected {NOT_CEZ!r} in both pull request triggers of {SOURCE.name}")
    text = text.replace(NOT_CEZ, CEZ)
    text = replace_once(text, "\nlabels:\n  backend: docker\n",
                        f"\nlabels:\n  backend: docker\n  {DELL_LABEL}\n")
    return BANNER + text


def main(argv):
    wanted = render(SOURCE.read_text())
    if argv[1:] == ["--check"]:
        if not TARGET.exists() or TARGET.read_text() != wanted:
            print(f"{TARGET.relative_to(ROOT)} is stale; run: python3 ci/woodpecker/gen-ci-dell.py",
                  file=sys.stderr)
            return 1
        return 0
    if argv[1:]:
        print("usage: gen-ci-dell.py [--check]", file=sys.stderr)
        return 2
    TARGET.write_text(wanted)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
