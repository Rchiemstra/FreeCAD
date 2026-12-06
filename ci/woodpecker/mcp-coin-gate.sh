# SPDX-License-Identifier: LGPL-2.1-or-later
# Source only after copying MCP into its task-private run_root.
export FREECAD_CI_COIN_ERRORS="$run_root/.ci-coin-errors.log"
: > "$FREECAD_CI_COIN_ERRORS"
export PYTEST_PLUGINS="${PYTEST_PLUGINS:+$PYTEST_PLUGINS,}ci_coin_error_gate"
export PYTHONPATH="$CI_WORKSPACE/ci/woodpecker${PYTHONPATH:+:$PYTHONPATH}"

# Embedded Python ignores PYTHONPATH. Put the pytest plugin beside the private
# MCP tests and observe native children in that copy's GUI addon as well.
python3 - "$CI_WORKSPACE/ci/woodpecker" "$run_root" "$FREECAD_CI_COIN_ERRORS" <<'PY'
from pathlib import Path
import shutil
import sys

ci, run_root = map(Path, sys.argv[1:3])
for name in ("ci_coin_error_gate.py", "coin_errors.py", "coin_observer.py"):
    shutil.copyfile(ci / name, run_root / name)
with (run_root / "addon/FreeCADMCP/Init.py").open("a", encoding="utf-8") as init:
    init.write(
        f"\nimport sys as _ci_sys\n_ci_sys.path.insert(0, {str(ci)!r})\n"
        "from coin_observer import install as _ci_coin_install\n"
        f"_ci_coin_install({sys.argv[3]!r})\n"
    )
PY
