#!/usr/bin/env python3
"""Regression tests for tests/atomic_context.py."""

import glob
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "atomic_context.py")
sys.dont_write_bytecode = True
sys.path.insert(0, HERE)

import atomic_context  # noqa: E402


class AtomicContextTest(unittest.TestCase):
    def check_text(self, text):
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as handle:
            handle.write(text)
            name = handle.name
        try:
            return atomic_context.check(name)
        finally:
            os.unlink(name)

    def test_sleep_under_lock(self):
        findings = self.check_text(
            "void f(void)\n{\n"
            "\tspin_lock(&lock);\n"
            "\tcopy_from_user(dst, src, n);\n"
            "\tspin_unlock(&lock);\n"
            "}\n")
        self.assertEqual(len(findings), 1)
        self.assertIn("copy_from_user", findings[0])

    def test_same_line_acquire_before_sleep(self):
        findings = self.check_text(
            "void f(void) { spin_lock(&lock); copy_from_user(d, s, n); "
            "spin_unlock(&lock); }\n")
        self.assertEqual(len(findings), 1)
        self.assertIn("copy_from_user", findings[0])

    def test_semaphore_up_does_not_release_spinlock(self):
        findings = self.check_text(
            "void f(void)\n{\n"
            "\tspin_lock(&lock);\n"
            "\tup(&sem);\n"
            "\tcopy_from_user(dst, src, n);\n"
            "\tspin_unlock(&lock);\n"
            "}\n")
        self.assertEqual(len(findings), 1)
        self.assertIn("copy_from_user", findings[0])

    def test_sleep_after_unlock_is_clean(self):
        findings = self.check_text(
            "void f(void)\n{\n"
            "\tspin_lock(&lock);\n"
            "\tspin_unlock(&lock);\n"
            "\tcopy_from_user(dst, src, n);\n"
            "}\n")
        self.assertEqual(findings, [])

    def test_unlock_before_sleep_on_same_line_is_clean(self):
        findings = self.check_text(
            "void f(void) { spin_lock(&lock); spin_unlock(&lock); "
            "copy_from_user(d, s, n); }\n")
        self.assertEqual(findings, [])

    def test_no_files_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            proc = subprocess.run(
                [sys.executable, SCRIPT], cwd=tmp,
                capture_output=True, text=True, check=False)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("FAIL", proc.stdout)

    def test_repository_sources_pass(self):
        root = os.path.dirname(HERE)
        paths = sorted(glob.glob(os.path.join(root, "src", "*.c")))
        self.assertTrue(paths)
        for path in paths:
            self.assertEqual(atomic_context.check(path), [], path)


if __name__ == "__main__":
    unittest.main()
