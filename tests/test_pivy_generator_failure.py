"""Exercise the bundled Pivy header generator configure contract."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


GENERATOR = '''import json, sys
from pathlib import Path

Path(__file__).with_name("generator-args.json").write_text(json.dumps(sys.argv[1:]))
sys.exit(int(Path(__file__).with_name("generator-exit.txt").read_text()))
'''


def main():
    source, cmake = sys.argv[1:]
    content = Path(source).read_text(encoding="utf-8")
    _, section = content.split("# SWIGIFY HEADERS", 1)
    generator_block, _ = section.split("# copy the python module", 1)

    with tempfile.TemporaryDirectory(prefix="pivy-generator-") as temporary:
        project = Path(temporary) / "source with spaces"
        coin = Path(temporary) / "coin includes"
        project.mkdir()
        coin.mkdir()
        (project / "install_helpers.py").write_text(GENERATOR, encoding="utf-8")
        (project / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.18)\n"
            "project(pivy_generator_check NONE)\n" + generator_block,
            encoding="utf-8",
        )

        for name, generator_exit in (("success", 0), ("failure", 7)):
            (project / "generator-exit.txt").write_text(str(generator_exit), encoding="utf-8")
            args_file = project / "generator-args.json"
            args_file.unlink(missing_ok=True)
            result = subprocess.run(
                [cmake, "-S", str(project), "-B", str(Path(temporary) / name),
                 f"-DPython_EXECUTABLE:FILEPATH={sys.executable}",
                 f"-DCoin_INCLUDE_DIR:PATH={coin}"],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30,
            )
            if not args_file.exists():
                raise AssertionError(f"{name}: generator did not run\n{result.stdout}")
            args = [Path(arg).resolve() for arg in json.loads(args_file.read_text(encoding="utf-8"))]
            if args != [project.resolve(), coin.resolve()]:
                raise AssertionError(f"{name}: unexpected generator arguments {args}")
            if generator_exit == 0 and result.returncode != 0:
                raise AssertionError(f"successful generator aborted configure\n{result.stdout}")
            if generator_exit != 0 and (
                result.returncode == 0 or "install_helpers.py failed: 7" not in result.stdout
            ):
                raise AssertionError(f"failed generator did not abort configure\n{result.stdout}")
            print(f"{name}: Pivy generator configure result verified", flush=True)


if __name__ == "__main__":
    main()
