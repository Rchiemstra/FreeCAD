# SPDX-License-Identifier: LGPL-2.1-or-later
"""Releasing the Mesh property's Python reference requires a live GIL guard."""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "src/Mod/Mesh/App/MeshProperties.cpp"


def test_mesh_property_guards_python_reference_release():
    source = SOURCE.read_text(encoding="utf-8")
    destructor = source.split("PropertyMeshKernel::~PropertyMeshKernel()", 1)[1]
    destructor = destructor.split("void PropertyMeshKernel::setValuePtr", 1)[0]
    code = re.sub(r"//[^\n]*|/\*.*?\*/", "", destructor, flags=re.DOTALL)
    assert re.search(
        r"\bBase::PyGILStateLocker\s+\w+\s*;[^{}]*"
        r"\bPy_DECREF\s*\(\s*meshPyObject\s*\)\s*;",
        code,
    ), "The wrapper reference must be released in the same scope as its GIL guard."
