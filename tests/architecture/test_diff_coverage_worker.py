import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('diffcov_worker', ROOT / 'ci/woodpecker/check-diff-coverage.py')
gate = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = gate
spec.loader.exec_module(gate)


class WorkerSelectionTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.build = Path(self.tmp.name)
        (self.build / 'tests').mkdir()
        self.worker = 'tests/GeometryProcessTestWorker'
        self.text = '''build tests/GeometryProcessTestWorker: LINK worker.o
build tests/App_tests_run: LINK app.o | lib/libFreeCADApp.so || tests/GeometryProcessTestWorker
build tests/Second_Tests_run: LINK other.o || tests/GeometryProcessTestWorker
build cmake_object_order_depends_target_App_tests_run: phony || tests/GeometryProcessTestWorker
build tests/Phony_tests_run: phony || tests/GeometryProcessTestWorker
'''
        _, self.edges = gate.parse_ninja(self.text)

    def test_consumers_not_worker(self):
        for name in ('App_tests_run', 'Second_Tests_run', 'GeometryProcessTestWorker'):
            (self.build / 'tests' / name).touch()
        result = gate.relevant_test_binaries(self.build, self.edges, [self.worker], {'worker.o'})
        self.assertEqual({p.name for p in result}, {'App_tests_run', 'Second_Tests_run'})

    def test_explicit_and_implicit_consumers(self):
        (self.build / 'tests/App_tests_run').touch()
        for separator in ('', '|', '||'):
            with self.subTest(separator=separator):
                _, edges = gate.parse_ninja(
                    f'build tests/App_tests_run: LINK app.o {separator} {self.worker}\n')
                self.assertEqual(
                    gate.relevant_test_binaries(self.build, edges, [self.worker], set()),
                    [self.build / 'tests/App_tests_run'])

    def test_orphan_or_missing_consumer_fails(self):
        _, orphan = gate.parse_ninja('build tests/GeometryProcessTestWorker: LINK worker.o\n')
        for edges in (orphan, self.edges):
            with self.assertRaisesRegex(RuntimeError, 'runner|consumer'):
                gate.relevant_test_binaries(self.build, edges, [self.worker], {'worker.o'})

    def test_ordinary_runner_and_fallback(self):
        runner = self.build / 'tests/App_tests_run'
        runner.touch()
        self.assertEqual(gate.relevant_test_binaries(self.build, self.edges, ['tests/App_tests_run'], {'app.o'}), [runner])
        lib = self.build / 'lib'
        lib.mkdir()
        worker = lib / 'GeometryProcessTestWorker'
        worker.touch(mode=0o755)
        self.assertEqual(gate.binaries_to_run(self.build, lib, []), [])

    def test_macro_rewrite_uses_private_worker_path(self):
        args = ['c++', '-DGEOMETRY_PROCESS_TEST_WORKER_PATH="/original/tests/GeometryProcessTestWorker"']
        result = gate.rewrite_worker_macro(args, self.worker, self.build / 'tree')
        self.assertEqual(result[1], f'-DGEOMETRY_PROCESS_TEST_WORKER_PATH="{self.build / "tree" / self.worker}"')

    def test_mixed_runner_and_helper_are_run_once(self):
        for name in ('App_tests_run', 'Second_Tests_run'):
            (self.build / 'tests' / name).touch()
        selected = gate.relevant_test_binaries(
            self.build, self.edges, [self.worker, 'tests/App_tests_run'], {'worker.o', 'app.o'})
        self.assertCountEqual([p.name for p in selected], ['App_tests_run', 'Second_Tests_run'])

    def test_library_order_only_dependency_does_not_select_unrelated_runner(self):
        text = 'build tests/Other_tests_run: LINK x.o || lib/libFreeCADApp.so\n'
        _, edges = gate.parse_ninja(text)
        (self.build / 'tests/Other_tests_run').touch()
        self.assertEqual(gate.relevant_test_binaries(self.build, edges, ['lib/libFreeCADApp.so'], set()), [])

    def test_worker_rebuild_relinks_private_consumer(self):
        from unittest import mock
        import shlex
        root = self.build
        build = root / 'build'
        (build / 'tests').mkdir(parents=True)
        (build / 'tests/App_tests_run').touch()
        (build / self.worker).touch()
        src = root / 'tests/src/App'
        src.mkdir(parents=True)
        worker_source = src / 'GeometryProcessTestWorker.cpp'
        worker_source.write_text('int worker;\n')
        consumer_source = src / 'GeometryProcessBackend.cpp'
        consumer_source.write_text('GEOMETRY_PROCESS_TEST_WORKER_PATH\n')
        original = build / self.worker
        (build / 'build.ninja').write_text(
            'rule CXX\n  command = g++ $DEFINES -o $out -c $in\n'
            'rule LINK\n  command = g++ -o $TARGET_FILE $in\n'
            f'build worker.o: CXX {worker_source}\n'
            f'build consumer.o: CXX {consumer_source}\n'
            f'  DEFINES = -DGEOMETRY_PROCESS_TEST_WORKER_PATH=\\"{original}\\"\n'
            'build tests/GeometryProcessTestWorker: LINK worker.o\n'
            'build tests/App_tests_run: LINK consumer.o || tests/GeometryProcessTestWorker\n')
        private = root / 'private'
        private.mkdir()
        commands = []
        def fake_run(command, **kwargs):
            commands.append(command)
            if command[0] == 'sh':
                args = shlex.split(Path(command[1]).read_text())
                output = Path(args[args.index('-o') + 1])
                output.touch()
            else:
                Path(command[command.index('-o') + 1]).touch()
        def fake_native(binary, build_dir, env):
            self.assertEqual(binary, private / 'tree/tests/App_tests_run')
            self.assertTrue((private / 'tree' / self.worker).samefile(private / 'lib/GeometryProcessTestWorker'))
            (private / 'obj/worker.gcda').touch()
            return 1
        with mock.patch.object(gate.tempfile, 'mkdtemp', return_value=str(private)), \
             mock.patch.object(gate, '_run', side_effect=fake_run), \
             mock.patch.object(gate, 'build_library_redirect', return_value=private / 'shim.so'), \
             mock.patch.object(gate, 'run_native_test', side_effect=fake_native) as native, \
             mock.patch.object(gate, 'collect_gcov_coverage', return_value={}):
            gate.run_cpp_coverage(root, build, {'tests/src/App/GeometryProcessTestWorker.cpp'}, 1)
        compile_commands = [cmd for cmd in commands if cmd[0] != 'sh']
        expected = f'-DGEOMETRY_PROCESS_TEST_WORKER_PATH="{private / "tree" / self.worker}"'
        self.assertTrue(any(expected in cmd for cmd in compile_commands))
        self.assertEqual(len([cmd for cmd in commands if cmd[0] == 'sh']), 2)
        native.assert_called_once()
