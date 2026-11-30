"""Code sharing must preserve callback ABI, environments, and dependency order."""
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from generate import Generator, NATIVE, ROOT


class GeneratorTests(unittest.TestCase):
    def test_share_code_without_sharing_lazy_values(self):
        g = Generator()
        expression = ['Inc', 'x']
        first = g.lazy(expression, [{'x': 0}])
        self.assertEqual(first, g.lazy(expression, [{'x': 0}]))
        self.assertEqual(len(g.functions), 1)
        self.assertEqual(first, 'n_delay(c, pg6_f0, e)')
        # The same syntax at a different lexical depth or slot needs new code.
        self.assertNotEqual(first, g.lazy(expression, [{'x': 0}, {}]))
        self.assertNotEqual(first, g.lazy(expression, [{'x': 1}]))

    def test_callback_abis_are_distinct(self):
        g = Generator()
        body = ['return NI(0);']
        self.assertNotEqual(g.function(body), g.function(body, call=True))

    def test_reachable_builtins_have_native_dispatch(self):
        generated = Generator().generate()
        used = set(re.findall(r'n_builtin\(c, NB_(\w+)', generated))
        runtime = (ROOT / 'pkg/plan/src/plangrm_native.c').read_text()
        implemented = set(re.findall(r'case NB_(\w+):', runtime))
        self.assertFalse(used - implemented, sorted(used - implemented))

    def test_native_helpers_do_not_translate_reference_bodies(self):
        expected = Generator().generate()
        g = Generator()
        for name in NATIVE:
            g.defs[name][2:] = ['unreachable-native-body']
        self.assertEqual(g.generate(), expected)
        self.assertIn('PG6_NATIVE_GLOBALS(X)', expected)

    def test_native_helper_arity_must_match_reference(self):
        g = Generator()
        g.generate()
        name = next(name for name in g.globals if name in NATIVE)
        g = Generator()
        g.defs[name][1] = []
        with self.assertRaises(AssertionError):
            g.generate()

    def test_full_pipeline_is_deterministic_and_children_come_first(self):
        g = Generator()
        self.assertEqual(g.generate(), Generator().generate())
        defined = set()
        for function in g.functions:
            name, *references = re.findall(r'\bpg6_f\d+\b', function)
            self.assertTrue(set(references) <= defined, name)
            defined.add(name)

    def test_output_and_staleness_check(self):
        script = Path(__file__).with_name('generate.py').resolve()
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'generated/passes.inc'
            command = [sys.executable, str(script), '--output', str(output)]
            subprocess.run(command, cwd=directory, check=True)
            subprocess.run([*command, '--check'], cwd=directory, check=True)
            output.write_text('stale\n')
            result = subprocess.run([*command, '--check'], cwd=directory,
                                    capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('passes are stale', result.stderr)


if __name__ == '__main__':
    unittest.main()
